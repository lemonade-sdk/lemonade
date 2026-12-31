#include "lemon/backends/configured/backend_catalog.h"
#include "lemon/backends/configured/backend_definition_store.h"
#include "lemon/backends/configured/configured_server.h"
#include "lemon/backends/configured/launch_planner.h"
#include "lemon/backends/configured/memory_report.h"
#include "lemon/config_file.h"
#include "lemon/model_manager.h"
#include "lemon/router.h"
#include "lemon/runtime_config.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <httplib.h>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

using json = nlohmann::json;

namespace lemon {

struct EngineTelemetryTestHook {
    static void add(Router& router, std::unique_ptr<WrappedServer> server) {
        std::lock_guard<std::mutex> lock(router.load_mutex_);
        router.loaded_servers_.push_back(std::move(server));
    }
};

} // namespace lemon

namespace {

int g_failures = 0;

void check(bool condition, const std::string& label) {
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << label << "\n";
    }
}

template <typename Fn>
void check_throws_invalid(Fn&& fn, const std::string& needle, const std::string& label) {
    try {
        (void)fn();
        ++g_failures;
        std::cerr << "FAIL (did not throw): " << label << "\n";
    } catch (const std::invalid_argument& e) {
        const std::string msg = e.what();
        if (!needle.empty() && msg.find(needle) == std::string::npos) {
            ++g_failures;
            std::cerr << "FAIL (message '" << msg << "' missing '" << needle << "'): " << label << "\n";
        }
    } catch (const std::exception& e) {
        ++g_failures;
        std::cerr << "FAIL (wrong exception '" << e.what() << "'): " << label << "\n";
    }
}

class TelemetryStubServer : public lemon::WrappedServer {
public:
    using TelemetryFn = std::function<std::map<std::string, json>()>;

    TelemetryStubServer(const std::string& model_name,
                        lemon::ModelState initial_state,
                        bool alive,
                        TelemetryFn fn)
        : WrappedServer("TelemetryStub", "error"),
          alive_(alive),
          fn_(std::move(fn)) {
        set_model_metadata(model_name, "stub-ckpt", lemon::ModelType::LLM, lemon::DEVICE_GPU, {});
        set_state(initial_state);
    }

    void load(const std::string&, const lemon::ModelInfo&, const lemon::RecipeOptions&, bool) override {}
    void unload() override {}
    bool is_backend_alive() const override { return alive_; }

    std::map<std::string, json> get_additional_telemetry() override {
        return fn_ ? fn_() : std::map<std::string, json>{};
    }

private:
    bool alive_;
    TelemetryFn fn_;
};

class LocalTelemetryHttpServer {
public:
    LocalTelemetryHttpServer() {
        server_.Get("/health", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
            res.set_content(R"({"status":"ok"})", "application/json");
        });
        server_.Get("/memory", [this](const httplib::Request&, httplib::Response& res) {
            std::lock_guard<std::mutex> lock(mutex_);
            res.status = memory_status_;
            res.set_content(memory_body_, "application/json");
        });
        server_.Get("/stats", [this](const httplib::Request&, httplib::Response& res) {
            std::lock_guard<std::mutex> lock(mutex_);
            res.status = stats_status_;
            res.set_content(stats_body_, "application/json");
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        while (!server_.is_running()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ~LocalTelemetryHttpServer() {
        server_.stop();
        if (thread_.joinable()) thread_.join();
    }

    int port() const { return port_; }

    void set_memory(int status, std::string body) {
        std::lock_guard<std::mutex> lock(mutex_);
        memory_status_ = status;
        memory_body_ = std::move(body);
    }

    void set_stats(int status, std::string body) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_status_ = status;
        stats_body_ = std::move(body);
    }

private:
    httplib::Server server_;
    std::thread thread_;
    int port_ = 0;
    std::mutex mutex_;
    int memory_status_ = 200;
    std::string memory_body_ = R"({"devices":[{"uuid":"GPU-a","bytes":1000,"evictable":true},{"uuid":"GPU-b","bytes":250}],"pinned_host":4000,"remote":16000,"disk":70000})";
    int stats_status_ = 200;
    std::string stats_body_ = R"({"kv_cache_used":0.42,"requests_running":1})";
};

class FakeLaunchServices final : public lemon::backends::LaunchServices {
public:
    explicit FakeLaunchServices(int port) : port_(port) {}

    bool exists(const std::string&) const override { return true; }
    std::vector<std::string> supported_backends(const std::string&) const override { return {"cpu"}; }
    void validate_backend(const std::string&, const std::string&) const override {}
    std::string external_binary(const lemon::backends::BackendSpec&, const std::string&) const override { return "telemetry-test"; }
    void install_backend(const std::string&, const std::string&) override {}
    std::string managed_binary(const lemon::backends::BackendSpec&, const std::string&) const override { return "telemetry-test"; }
    int allocate_port() override { return port_; }
    int find_free_port(int start) override { return start; }
    std::vector<std::pair<std::string, std::string>> environment(const std::string&, const std::string&, const std::string&, const std::string&) const override { return {}; }
    lemon::backends::PlatformInfo platform() const override { return lemon::backends::native_platform(); }
    long default_timeout_seconds() const override { return 10; }

private:
    int port_;
};

class FakeServerProcess final : public lemon::ServerProcess {
public:
    FakeServerProcess() : ServerProcess({}) {}
    std::string start(const lemon::ServerCommand&) override { running_ = true; return "127.0.0.1"; }
    bool running() const override { return running_; }
    void stop() override { running_ = false; }

private:
    bool running_ = false;
};

json minimal_v1_definition(const json& telemetry) {
    return {
        {"schema_version", 1},
        {"id", "telemetry-test-v1"},
        {"recipe", "telemetry-test-v1"},
        {"kind", "local"},
        {"metadata", {
            {"display_name", "Telemetry Test"},
            {"server_name", "TelemetryTest"},
            {"binary", "telemetry-test"},
            {"default_device", "cpu"},
            {"supported_modes", {"chat"}}
        }},
        {"install", {
            {"strategy", "external_only"}
        }},
        {"launch", {
            {"prepare_order", {"artifacts", "backend", "program", "ports"}},
            {"backend", {{"fixed", "cpu"}}},
            {"program", {{"source", "external_or_managed"}, {"install_policy", "always"}}},
            {"ports", {{{"name", "http"}, {"reject_zero", true}, {"error", "No HTTP port"}}}},
            {"argv", {{{"args", {"--port", {{"string", {{"ref", "/launch/ports/http"}}}}}}}}},
            {"environment", {{"preset", "inherit"}, {"set", json::array()}}},
            {"working_directory", "inherit"},
            {"output", {{"inherit_levels", {"debug"}}, {"filter", false}}},
            {"readiness", {{"port", "http"}, {"path", "/health"}, {"timeout", 5}}},
            {"watchdog", {{"policy", "none"}, {"port", "http"}, {"path", "/health"}}}
        }},
        {"operations", {{
            {"operation", "chat_completion"},
            {"delivery", "buffered"},
            {"model_modes", {"chat"}},
            {"transport", {
                {"kind", "http_json"},
                {"method", "POST"},
                {"path", "/v1/chat/completions"},
                {"port", "http"},
                {"timeout", 5},
                {"response_codec", "json.v1"}
            }},
            {"request", {{"base", "identity"}}}
        }}},
        {"telemetry", telemetry}
    };
}

void test_parse_memory_report() {
    using namespace lemon::backends;
    const json body = {
        {"devices", {
            {{"uuid", "GPU-a"}, {"bytes", 1000}, {"evictable", true}},
            {{"uuid", "GPU-b"}, {"bytes", 250}}
        }},
        {"pinned_host", 4000},
        {"remote", 16000000000LL},
        {"disk", 70000000000LL}
    };
    const auto r = parse_memory_report(body);
    check(r.devices.size() == 2, "devices count");
    check(r.devices[0].uuid == "GPU-a" && r.devices[0].bytes == 1000 && r.devices[0].evictable, "device 0");
    check(r.devices[1].uuid == "GPU-b" && r.devices[1].bytes == 250 && !r.devices[1].evictable, "device 1 default evictable");
    check(r.pinned_host == 4000 && r.remote == 16000000000ULL && r.disk == 70000000000ULL, "tiers");
    check(local_bytes(r) == 5250, "local_bytes excludes remote and disk");
    check(device_bytes(r, "GPU-b") == 250, "device_bytes exact");
    check(device_bytes(r, "gpu-A") == 1000, "device_bytes case-insensitive");
    check(device_bytes(r, "GPU-z") == 0, "device_bytes missing");

    const auto empty = parse_memory_report(json::object());
    check(empty.devices.empty() && empty.pinned_host == 0 && empty.remote == 0 && empty.disk == 0 && local_bytes(empty) == 0, "empty object defaults to zero");

    MemoryReport huge;
    huge.pinned_host = (std::numeric_limits<std::uint64_t>::max)() - 10;
    huge.devices.push_back({"GPU-a", 100, false});
    check(local_bytes(huge) == (std::numeric_limits<std::uint64_t>::max)(), "local_bytes saturates on overflow");

    check_throws_invalid([&] { return parse_memory_report(json::array()); }, "object", "non-object body");
    check_throws_invalid([&] { return parse_memory_report(json{{"pinned_host", -1}}); }, "pinned_host", "negative pinned_host");
    check_throws_invalid([&] { return parse_memory_report(json{{"pinned_host", true}}); }, "pinned_host", "bool pinned_host");
    check_throws_invalid([&] { return parse_memory_report(json{{"disk", 1.5}}); }, "disk", "float disk");
    check_throws_invalid([&] { return parse_memory_report(json{{"remote", "big"}}); }, "remote", "string remote");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", {{{"bytes", 5}}}}}); }, "uuid", "missing uuid");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", {{{"uuid", ""}, {"bytes", 5}}}}}); }, "uuid", "empty uuid");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", {{{"uuid", "GPU-a"}, {"bytes", -5}}}}}); }, "bytes", "negative device bytes");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", {{{"uuid", "GPU-a"}, {"bytes", 1}, {"evictable", "yes"}}}}}); }, "evictable", "non-bool evictable");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", {{{"uuid", "GPU-a"}, {"bytes", 1}}, {{"uuid", "gpu-a"}, {"bytes", 2}}}}}); }, "uuid", "duplicate uuid case-insensitive");
    check_throws_invalid([&] { return parse_memory_report(json{{"devices", "GPU-a"}}); }, "devices", "non-array devices");
}

void test_memory_telemetry_and_budget() {
    using namespace lemon::backends;
    const json answer = {
        {"devices", {
            {{"uuid", "GPU-a"}, {"bytes", 1000}, {"evictable", true}},
            {{"uuid", "GPU-b"}, {"bytes", 250}}
        }},
        {"pinned_host", 4000},
        {"remote", 16000},
        {"disk", 70000}
    };
    const json t = memory_telemetry(answer);
    check(t.is_object() && !t.contains("error"), "telemetry ok");
    check(t["local_bytes"] == 5250 && t["pinned_host"] == 4000 && t["remote"] == 16000 && t["disk"] == 70000, "telemetry values");
    check(t["devices"].size() == 2 && t["devices"][0]["evictable"] == true && t["devices"][1]["evictable"] == false, "telemetry devices");

    const json e = memory_telemetry(json::object());
    check(e == json{{"devices", json::array()}, {"pinned_host", 0}, {"remote", 0}, {"disk", 0}, {"local_bytes", 0}}, "empty telemetry");

    const json bad = memory_telemetry(json{{"pinned_host", -1}});
    check(bad.is_object() && bad.size() == 1 && bad.contains("error"), "bad telemetry returns error object");

    check(budget_request("GPU-a", 4096) == json{{"device", "GPU-a"}, {"mib", 4096}}, "budget_request valid");
    check(budget_request("GPU-a", 0) == json{{"device", "GPU-a"}, {"mib", 0}}, "budget_request zero");
    check_throws_invalid([&] { return budget_request("", 1024); }, "uuid", "budget_request empty uuid");
    check_throws_invalid([&] { return budget_request("GPU-a", -1); }, "mib", "budget_request negative mib");

    const auto ok_reply = parse_budget_reply({{"accepted", true}, {"now_bytes", 2048}});
    check(ok_reply.accepted && ok_reply.now_bytes == 2048 && ok_reply.reason.empty(), "budget reply accepted");
    const auto no_reply = parse_budget_reply({{"accepted", false}, {"reason", "busy"}});
    check(!no_reply.accepted && no_reply.now_bytes == 0 && no_reply.reason == "busy", "budget reply rejected");
    check_throws_invalid([&] { return parse_budget_reply({{"accepted", true}}); }, "now_bytes", "accepted missing now_bytes");
    check_throws_invalid([&] { return parse_budget_reply({{"accepted", true}, {"now_bytes", -1}}); }, "now_bytes", "accepted negative now_bytes");
    check_throws_invalid([&] { return parse_budget_reply({{"accepted", "yes"}}); }, "accepted", "non-bool accepted");
}

void test_schema_and_configured_server_telemetry() {
    using namespace lemon::backends;
    const auto valid_doc = minimal_v1_definition({
        {"memory_path", "/memory"},
        {"budget_path", "/budget"},
        {"json_path", "/stats"}
    });
    const auto validated = BackendDefinitionStore().validate({"", valid_doc.dump(), DefinitionOrigin::External});
    check(validated.definition != nullptr && validated.diagnostics.empty(), "v1 schema accepts memory_path/budget_path/json_path");

    const auto invalid_doc = minimal_v1_definition({{"memory_path", "no-leading-slash"}});
    const auto invalid = BackendDefinitionStore().validate({"", invalid_doc.dump(), DefinitionOrigin::External});
    check(invalid.definition == nullptr && !invalid.diagnostics.empty(), "v1 schema rejects memory_path without leading slash");

    if (!validated.definition) return;

    LocalTelemetryHttpServer upstream;
    auto entry = ConfiguredBackendEntry::make(validated.definition);
    ConfiguredServerServices services;
    services.launch = std::make_shared<FakeLaunchServices>(upstream.port());
    services.make_process = [](lemon::ProcessOutput, const std::string&) {
        return std::make_unique<FakeServerProcess>();
    };
    ConfiguredServer server(entry, BackendContext{}, std::move(services));
    lemon::ModelInfo model;
    model.model_name = "telemetry-model";
    model.recipe = "telemetry-test-v1";
    server.load(model.model_name, model, lemon::RecipeOptions{}, true);

    const auto ok_telemetry = server.get_additional_telemetry();
    check(ok_telemetry.count("memory") == 1 && !ok_telemetry.at("memory").contains("error") &&
          ok_telemetry.at("memory")["local_bytes"] == 5250, "ConfiguredServer parses memory_path");
    check(ok_telemetry.count("stats") == 1 && ok_telemetry.at("stats")["requests_running"] == 1, "ConfiguredServer reads json_path");

    upstream.set_memory(200, R"({"pinned_host":-1})");
    upstream.set_stats(500, "boom");
    const auto err_telemetry = server.get_additional_telemetry();
    check(err_telemetry.count("memory") == 1 && err_telemetry.at("memory").contains("error"), "ConfiguredServer surfaces invalid memory report as error");
    check(err_telemetry.count("stats") == 1 && err_telemetry.at("stats").contains("error"), "ConfiguredServer surfaces non-200 json_path as error");

    server.unload();
}

void test_router_collect_engine_telemetry() {
    auto configuration = lemon::ConfigFile::base_defaults();
    configuration.update(json{
        {"offline", true},
        {"no_fetch_executables", true},
        {"auto_evict", false},
        {"auto_check_model_updates", false},
        {"disable_model_filtering", true},
        {"inhibit_suspend", false},
        {"log_level", "error"}
    });
    lemon::RuntimeConfig runtime_config(configuration);
    struct GlobalConfig {
        lemon::RuntimeConfig* previous = lemon::RuntimeConfig::global();
        explicit GlobalConfig(lemon::RuntimeConfig& current) { lemon::RuntimeConfig::set_global(&current); }
        ~GlobalConfig() { lemon::RuntimeConfig::set_global(previous); }
    } global_config(runtime_config);
    lemon::ModelManager models;
    lemon::Router router(&runtime_config, &models, nullptr);

    std::mutex slow_mutex;
    std::condition_variable slow_cv;
    bool release_slow = false;
    std::atomic<bool> slow_entered{false};

    auto fast = std::make_unique<TelemetryStubServer>("fast-model", lemon::ModelState::READY, true, [] {
        return std::map<std::string, json>{
            {"memory", lemon::backends::memory_telemetry({{"pinned_host", 512}})}
        };
    });
    auto empty = std::make_unique<TelemetryStubServer>("empty-model", lemon::ModelState::READY, true, [] {
        return std::map<std::string, json>{};
    });
    auto loading = std::make_unique<TelemetryStubServer>("loading-model", lemon::ModelState::LOADING, true, [] {
        return std::map<std::string, json>{{"should_not_run", true}};
    });
    auto downsized = std::make_unique<TelemetryStubServer>("downsized-model", lemon::ModelState::DOWNSIZED, true, [] {
        return std::map<std::string, json>{{"should_not_run", true}};
    });
    auto dead = std::make_unique<TelemetryStubServer>("dead-model", lemon::ModelState::READY, false, [] {
        return std::map<std::string, json>{{"should_not_run", true}};
    });
    auto throwing = std::make_unique<TelemetryStubServer>("throw-model", lemon::ModelState::READY, true, []() -> std::map<std::string, json> {
        throw std::runtime_error("engine exploded");
    });
    auto slow = std::make_unique<TelemetryStubServer>("slow-model", lemon::ModelState::READY, true, [&] {
        slow_entered.store(true, std::memory_order_release);
        std::unique_lock<std::mutex> lock(slow_mutex);
        slow_cv.wait_for(lock, std::chrono::seconds(5), [&] { return release_slow; });
        return std::map<std::string, json>{{"late", true}};
    });
    auto* slow_ptr = slow.get();

    lemon::EngineTelemetryTestHook::add(router, std::move(fast));
    lemon::EngineTelemetryTestHook::add(router, std::move(empty));
    lemon::EngineTelemetryTestHook::add(router, std::move(loading));
    lemon::EngineTelemetryTestHook::add(router, std::move(downsized));
    lemon::EngineTelemetryTestHook::add(router, std::move(dead));
    lemon::EngineTelemetryTestHook::add(router, std::move(throwing));
    lemon::EngineTelemetryTestHook::add(router, std::move(slow));

    const json collected = router.collect_engine_telemetry(std::chrono::milliseconds(150));
    check(collected.contains("fast-model") && collected["fast-model"]["memory"]["local_bytes"] == 512, "ready model telemetry collected");
    check(!collected.contains("empty-model"), "empty telemetry model omitted");
    check(!collected.contains("loading-model"), "loading model skipped");
    check(!collected.contains("downsized-model"), "downsized model skipped");
    check(!collected.contains("dead-model"), "dead model skipped");
    check(collected.contains("throw-model") && collected["throw-model"]["error"] == "engine exploded", "throwing model captured as error");
    check(collected.contains("slow-model") && collected["slow-model"]["error"] == "telemetry timed out", "hung model timed out");

    {
        std::lock_guard<std::mutex> lock(slow_mutex);
        release_slow = true;
    }
    slow_cv.notify_all();
    check(slow_ptr->wait_until_not_busy(5), "timed-out worker cleanly releases pin on completion");
}

} // namespace

int main() {
    try {
        test_parse_memory_report();
        test_memory_telemetry_and_budget();
        test_schema_and_configured_server_telemetry();
        test_router_collect_engine_telemetry();
        if (g_failures > 0) {
            std::cerr << g_failures << " failure(s)\n";
            return 1;
        }
        std::cout << "MemoryReportTest passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Uncaught exception: " << e.what() << "\n";
        return 2;
    }
}
