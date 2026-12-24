// Checks that WrappedServer::get_process_info(), which /health reports, takes the
// PID and launch command from the same ServerProcess: a start publishes both, a
// restart replaces the previous command, and a stop or failed start clears both.
// An integration test against /health cannot reach these states: a restart only
// happens on a watchdog reset, and Router::get_all_loaded_models() drops dead
// backends before it builds the response.

#include "lemon/wrapped_server.h"

#include "lemon/utils/aixlog.hpp"

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(const std::string& what, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++failures;
}

}  // namespace

namespace lemon {

// A server that reports itself running under `pid` without spawning anything,
// so the test controls liveness and never signals a real process.
class FakeProcess : public ServerProcess {
public:
    explicit FakeProcess(int pid) : ServerProcess(ProcessOutput{}), pid_(pid) {}
    ~FakeProcess() override { handle_ = {nullptr, 0}; }

    std::string start(const ServerCommand& command) override {
        command_line_ = {command.program};
        command_line_.insert(command_line_.end(), command.args.begin(), command.args.end());
        handle_.pid = pid_;
        return "127.0.0.1";
    }

    void stop() override { handle_ = {nullptr, 0}; }

    bool running() const override { return handle_.pid != 0; }

private:
    int pid_;
};

// Minimal WrappedServer that runs whatever ServerProcess the test hands it.
// start_server() and stop_server() are protected, so the stub republishes them.
class StubWrappedServer : public WrappedServer {
public:
    StubWrappedServer() : WrappedServer("stub", "error", nullptr, nullptr) {}

    void load(const std::string&, const ModelInfo&, const RecipeOptions&, bool) override {}

    using WrappedServer::start_server;
    using WrappedServer::stop_server;
};

}  // namespace lemon

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv) {
#ifdef _WIN32
    if (argc == 2 && std::string_view(argv[1]) == "--failing-backend") {
        const std::string prefix(4090, 'x');
        std::fwrite(prefix.data(), 1, prefix.size(), stderr);
        std::fputs("error loading model: private-model-path", stderr);
        return 73;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--ready-backend") {
        std::fputs("llama_model_load: error loading model: private-model-path\n", stderr);
        std::fflush(stderr);
        httplib::Client parent("127.0.0.1", std::stoi(argv[2]));
        if (!parent.Post("/child-started")) return 74;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            const auto response = parent.Get("/child-may-write");
            if (response && response->status == 200) {
                const std::string burst(1024 * 1024, 'x');
                if (std::fwrite(burst.data(), 1, burst.size(), stderr) != burst.size()) return 75;
                if (std::fflush(stderr) || !parent.Post("/child-wrote")) return 76;
                std::this_thread::sleep_for(std::chrono::seconds(10));
                return 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return 0;
    }
#endif

    httplib::Server health;
#ifdef _WIN32
    std::atomic<bool> child_ready{false};
    std::atomic<bool> child_may_write{false};
    std::atomic<bool> child_wrote{false};
    health.Get("/child-may-write", [&](const httplib::Request&, httplib::Response& res) {
        res.status = child_may_write.load() ? 200 : 503;
    });
    health.Post("/child-wrote", [&](const httplib::Request&, httplib::Response&) {
        child_wrote.store(true);
    });
    health.Post("/child-started", [&child_ready](const httplib::Request&, httplib::Response&) {
        child_ready.store(true);
    });
    health.Get("/child-health", [&child_ready](const httplib::Request&, httplib::Response& res) {
        res.status = child_ready.load() ? 200 : 503;
    });
#endif
    health.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("{}", "application/json");
    });
    const int port = health.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        std::printf("FAIL could not bind the ready endpoint\n");
        return 1;
    }
    std::thread health_thread([&health]() { health.listen_after_bind(); });
    health.wait_until_ready();

    lemon::ServerCommand command;
    command.program = "llama-server.exe";
    command.port = port;

    {
        lemon::StubWrappedServer server;

        check("a server that never started reports no command",
              server.get_process_info().launch_command.empty());

        command.args = {"-m", "model.gguf", "--ctx-size", "8192"};
        server.start_server(std::make_unique<lemon::FakeProcess>(101), command, 5);
        const lemon::WrappedServer::ProcessInfo first = server.get_process_info();
        check("executable lands at index 0",
              !first.launch_command.empty() && first.launch_command[0] == "llama-server.exe");
        check("arguments follow the executable in order",
              first.launch_command == std::vector<std::string>({"llama-server.exe", "-m",
                                                                "model.gguf", "--ctx-size",
                                                                "8192"}));
        check("the PID is the started process's", first.pid == 101);
        check("the standalone accessors agree with the snapshot",
              server.get_launch_command() == first.launch_command &&
                  server.get_process_id() == first.pid && server.get_backend_port() == port);

        // What a watchdog reset does: same object, second process.
        server.stop_server();
        command.args = {"-m", "model.gguf", "--port", "8082"};
        server.start_server(std::make_unique<lemon::FakeProcess>(202), command, 5);
        const lemon::WrappedServer::ProcessInfo second = server.get_process_info();
        check("a restart replaces the previous command instead of appending",
              second.launch_command == std::vector<std::string>({"llama-server.exe", "-m",
                                                                 "model.gguf", "--port",
                                                                 "8082"}));
        check("a restart reports the new PID", second.pid == 202);

        server.stop_server();
        const lemon::WrappedServer::ProcessInfo stopped = server.get_process_info();
        check("stopping erases pid and command in the same snapshot",
              stopped.pid == 0 && stopped.launch_command.empty());

        bool threw = false;
        try {
            server.start_server(std::make_unique<lemon::FakeProcess>(0), command, 5);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        const lemon::WrappedServer::ProcessInfo failed = server.get_process_info();
        check("a server that exits before it is ready fails the start", threw);
        check("a failed start leaves no pid or command behind",
              failed.pid == 0 && failed.launch_command.empty());
    }

#ifdef _WIN32
    {
        std::mutex log_mutex;
        std::string logs;
        bool cause_logged_at_error = false;
        auto sink = std::make_shared<AixLog::SinkCallback>(
            AixLog::Filter(),
            [&](const AixLog::Metadata& metadata, const std::string& message) {
                std::lock_guard<std::mutex> lock(log_mutex);
                logs += message;
                if (metadata.severity == AixLog::Severity::error &&
                    message.find("error loading model") != std::string::npos) {
                    cause_logged_at_error = true;
                }
            });
        AixLog::Log::init({sink});
        lemon::StubWrappedServer server;
        const lemon::ProcessOutput quiet{false, true, {}, true};
        command.program = std::filesystem::absolute(argv[0]).string();
        command.args = {"--ready-backend", std::to_string(port)};
        command.ready_endpoint = "/child-health";
        try {
            server.start_server(std::make_unique<lemon::NativeProcess>(quiet), command, 5);
            check("quiet native backend reaches readiness", true);
            child_may_write.store(true);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!child_wrote.load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            check("quiet native backend drains stderr after readiness", child_wrote.load());
        } catch (const std::runtime_error& e) {
            check(std::string("quiet native backend reaches readiness: ") + e.what(), false);
        }
        server.stop_server();
        {
            std::lock_guard<std::mutex> lock(log_mutex);
            check("quiet successful startup does not log the stderr diagnostic",
                  logs.find("error loading model") == std::string::npos &&
                      logs.find("private-model-path") == std::string::npos);
            logs.clear();
        }
        command.args = {"--failing-backend"};
        command.ready_endpoint = "/not-ready";
        std::string error;
        try {
            server.start_server(std::make_unique<lemon::NativeProcess>(quiet), command, 5);
        } catch (const std::runtime_error& e) {
            error = e.what();
        }
        server.stop_server();
        AixLog::Log::init();
        std::lock_guard<std::mutex> lock(log_mutex);
        check("early exit keeps the public error generic", error == "stub failed to start");
        check("quiet native failure logs the child exit code", logs.find("code 73") != std::string::npos);
        check("quiet native failure preserves the stderr cause", cause_logged_at_error);
        check("quiet native failure does not log raw stderr", logs.find("private-model-path") == std::string::npos);
    }
#endif

    health.stop();
    health_thread.join();

    if (failures == 0) {
        std::printf("\nAll launch command checks passed.\n");
        return 0;
    }
    std::printf("\n%d launch command check(s) failed.\n", failures);
    return 1;
}
