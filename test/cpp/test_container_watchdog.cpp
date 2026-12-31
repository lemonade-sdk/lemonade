// Checks how WrappedServer's watchdog and request paths treat a backend whose
// process handle is not the server, as a container's `run` client is not: the
// client can stay alive after its container is gone, so the watchdog probes such
// a backend while idle, and a failed request asks whether the container is still
// there before it decides that only the request failed. A backend whose PID is
// the server keeps the old behaviour.

#include "lemon/wrapped_server.h"

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

// What the fake container tool reports; shared with the probe, which outlives
// the test's handle on the process once the server owns it.
struct FakeContainer {
    std::mutex mutex;
    lemon::ServerPresence presence{lemon::ServerPresence::State::Present, "container is running"};
    std::atomic<int> probes{0};
    std::function<void(int)> on_probe;

    void set(lemon::ServerPresence::State state, const std::string& detail) {
        std::lock_guard<std::mutex> lock(mutex);
        presence = {state, detail};
    }
    lemon::ServerPresence get() {
        const int count = ++probes;
        if (on_probe) on_probe(count);
        std::lock_guard<std::mutex> lock(mutex);
        return presence;
    }
};

bool wait_for(const std::function<bool()>& condition, int seconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return condition();
}

}  // namespace

namespace lemon {

// A process that stays "running" like a `run` client whose container may be
// gone. With a FakeContainer it has a presence probe, as ContainerProcess does;
// without one it stands for a native server.
class FakeProcess : public ServerProcess {
public:
    explicit FakeProcess(std::shared_ptr<FakeContainer> container)
        : ServerProcess(ProcessOutput{}), container_(std::move(container)) {}
    ~FakeProcess() override { handle_ = {nullptr, 0}; }

    std::string start(const ServerCommand& command) override {
        command_line_ = {command.program};
        handle_.pid = 4242;
        return "127.0.0.1";
    }
    void stop() override { handle_ = {nullptr, 0}; }
    bool running() const override { return handle_.pid != 0; }

    std::function<ServerPresence()> presence_probe() const override {
        if (!container_) return {};
        return [container = container_]() { return container->get(); };
    }

private:
    std::shared_ptr<FakeContainer> container_;
};

class StubWrappedServer : public WrappedServer {
public:
    StubWrappedServer() : WrappedServer("stub", "error", nullptr, nullptr) {}

    void load(const std::string&, const ModelInfo&, const RecipeOptions&, bool) override {}

    using WrappedServer::forward_request;
    using WrappedServer::start_server;
    using WrappedServer::stop_server;
};

}  // namespace lemon

int main() {
    // Fast enough for a test: poll and probe every second, reset after two
    // failed idle probes.
    setenv("LEMONADE_BACKEND_WATCHDOG_POLL_SECONDS", "1", 1);
    setenv("LEMONADE_BACKEND_WATCHDOG_IDLE_PROBE_SECONDS", "1", 1);
    setenv("LEMONADE_BACKEND_WATCHDOG_MAX_FAILURES", "2", 1);
    setenv("LEMONADE_BACKEND_WATCHDOG", "1", 1);

    std::atomic<bool> healthy{true};
    httplib::Server backend;
    backend.Get("/health", [&healthy](const httplib::Request&, httplib::Response& res) {
        res.status = healthy ? 200 : 503;
        res.set_content("{}", "application/json");
    });
    // Answers after the request's timeout, so the client sees "Timeout was
    // reached", which the connection-failure text match does not cover.
    backend.Post("/slow", [](const httplib::Request&, httplib::Response& res) {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        res.set_content("{}", "application/json");
    });
    const int port = backend.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        std::printf("FAIL could not bind the fake backend\n");
        return 1;
    }
    std::thread backend_thread([&backend]() { backend.listen_after_bind(); });
    backend.wait_until_ready();

    lemon::ServerCommand command;
    command.program = "server";
    command.port = port;

    using State = lemon::ServerPresence::State;

    // 1. Idle, the container is gone, the client lives on: reset, and the
    //    reason says what became of the container.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        healthy = true;
        check("a healthy idle container backend is left alone",
              !wait_for([&]() { return server.was_watchdog_triggered(); }, 3));

        healthy = false;
        container->set(State::Gone, "container lemonade-x no longer exists");
        check("an idle container backend whose container is gone is reset",
              wait_for([&]() { return server.was_watchdog_triggered(); }, 10));
        check("the reset reason names what became of the container",
              wait_for([&]() {
                  return server.get_watchdog_reset_reason().find("no longer exists") != std::string::npos;
              }, 5));
        check("the reset backend no longer counts as alive", !server.is_backend_alive());
        server.stop_server();
    }

    // 2. Idle, the container runs but stopped answering: reset after the
    //    configured number of failed probes, not on the first.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        healthy = true;
        // A request makes progress during inspect at the failure threshold.
        container->on_probe = [&](int count) {
            if (count == 2) server.note_backend_activity();
        };
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        healthy = false;
        check("an idle container that stopped answering is reset",
              wait_for([&]() { return server.was_watchdog_triggered(); }, 10));
        check("activity during inspect requires two fresh failures", container->probes.load() >= 4);
        server.stop_server();
    }

    // 3. A backend whose PID is the server is not probed while idle.
    {
        lemon::StubWrappedServer server;
        healthy = true;
        server.start_server(std::make_unique<lemon::FakeProcess>(nullptr), command, 5);
        healthy = false;
        check("an idle native backend is not reset by a failing health endpoint",
              !wait_for([&]() { return server.was_watchdog_triggered(); }, 5));
        server.stop_server();
    }

    // 4. The router holds the backend, so it is not idle even though no
    //    request has reached it yet: a failing probe is not charged to it.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        healthy = true;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        server.set_state(lemon::ModelState::READY);
        const bool acquired = server.acquire_for_inference();
        healthy = false;
        check("a container backend the router holds is not reset while idle probes fail",
              acquired && !wait_for([&]() { return server.was_watchdog_triggered(); }, 4));
        server.release_inference();
        check("once released, the unanswering backend is reset",
              wait_for([&]() { return server.was_watchdog_triggered(); }, 10));
        server.stop_server();
    }

    healthy = true;
    setenv("LEMONADE_BACKEND_WATCHDOG_IDLE_PROBE_SECONDS", "0", 1);

    // 5. A request times out while the container still runs: only that request
    //    failed, as before.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        const nlohmann::json response = server.forward_request("/slow", nlohmann::json::object(), 1);
        check("a timeout against a running container is returned as an error",
              response.contains("error"));
        check("a timeout against a running container does not reset it",
              !server.was_watchdog_triggered());
        server.stop_server();
    }

    // 6. The same timeout after the container is gone resets the backend, so
    //    the router reloads it and retries instead of failing the chat.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        container->set(State::Gone, "container lemonade-x is exited");
        const nlohmann::json response = server.forward_request("/slow", nlohmann::json::object(), 1);
        check("a timeout against a gone container resets the backend",
              server.was_watchdog_triggered());
        const nlohmann::json details = response.contains("error")
            ? response["error"].value("details", nlohmann::json::object())
            : nlohmann::json::object();
        const std::string code = details.value("code", std::string());
        check("the response is the retryable watchdog reset", code == "backend_watchdog_reset");
        server.stop_server();
    }

    // 7. The tool cannot answer and the server does not either: reset.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        container->set(State::Unknown, "the container tool cannot report on lemonade-x");
        healthy = false;
        server.forward_request("/slow", nlohmann::json::object(), 1);
        check("a timeout with an unknown container and no health answer resets the backend",
              server.was_watchdog_triggered());
        server.stop_server();
        healthy = true;
    }

    // 8. The tool cannot answer but the server still does: only the request failed.
    {
        auto container = std::make_shared<FakeContainer>();
        lemon::StubWrappedServer server;
        server.start_server(std::make_unique<lemon::FakeProcess>(container), command, 5);
        container->set(State::Unknown, "the container tool cannot report on lemonade-x");
        server.forward_request("/slow", nlohmann::json::object(), 1);
        check("a timeout with an unknown container that still answers does not reset it",
              !server.was_watchdog_triggered());
        server.stop_server();
    }

    backend.stop();
    backend_thread.join();

    if (failures == 0) {
        std::printf("\nAll container watchdog checks passed.\n");
        return 0;
    }
    std::printf("\n%d container watchdog check(s) failed.\n", failures);
    return 1;
}
