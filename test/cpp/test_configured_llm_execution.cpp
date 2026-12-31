#include "lemon/backends/ryzenai/ryzenai_server.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "llm_configured_fixture.h"

using namespace llm_oracle;

namespace lemon {
struct RoutingHelperTestHook {
    static void add(Router& router, std::unique_ptr<WrappedServer> server) {
        std::lock_guard<std::mutex> lock(router.load_mutex_); router.loaded_servers_.push_back(std::move(server));
    }
    static ModelTelemetryIdentity identity(Router& router, WrappedServer* server) { return router.get_telemetry_identity(server); }
};
}
namespace {
std::string recipe() { return "ryzenai-llm"; }
void set_env(const char* key, const char* value) {
#ifdef _WIN32
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}
std::unique_ptr<WrappedServer> arm(Fixture& fixture) {
    fixture.executable = "/bundle/ryzenai-server";
    return std::make_unique<ConfiguredServer>(ryzenai::configured_entry(), BackendContext{"error"},
        ConfiguredServerServices{std::make_shared<Services>(fixture), fixture.effects().make_process});
}
void load(WrappedServer& server) {
    const RecipeOptions options(recipe(), json::object());
    server.set_model_metadata("user.fixture", "fixture/repo", ModelType::LLM, DEVICE_NPU, options);
    server.load("user.fixture", fixture_model(), options, false); server.set_state(ModelState::READY);
}
class MetadataHttp {
public:
    httplib::Server http;
    int port = 0;
    std::thread thread;
    std::mutex mutex;
    json props, slots, models;
    std::map<std::string, int> calls;
    MetadataHttp() {
        http.Get("/health", [](const auto&, auto& response) { response.set_content("healthy", "text/plain"); });
        for (const std::string path : {"/props", "/slots", "/v1/models"}) http.Get(path, [this, path](const auto&, auto& response) {
            std::lock_guard<std::mutex> lock(mutex);
            ++calls[path];
            const json& body = path == "/props" ? props : path == "/slots" ? slots : models;
            if (body.is_null()) response.status = 404;
            else response.set_content(body.dump(), "application/json");
        });
        port = http.bind_to_any_port("127.0.0.1");
        if (port <= 0) throw std::runtime_error("Fake metadata bind failed");
        thread = std::thread([this] { http.listen_after_bind(); }); http.wait_until_ready();
    }
    ~MetadataHttp() { http.stop(); thread.join(); }
    void serve(json p, json s, json m) {
        std::lock_guard<std::mutex> lock(mutex);
        props = std::move(p); slots = std::move(s); models = std::move(m); calls.clear();
    }
    int count(const std::string& path) { std::lock_guard<std::mutex> lock(mutex); return calls[path]; }
};
std::unique_ptr<WrappedServer> metadata_server(Fixture& fixture, const json& record) {
    auto doc = json::parse(k_ryzenai_definition);
    doc["launch"]["loaded_metadata"] = record;
    fixture.executable = "/bundle/ryzenai-server";
    return std::make_unique<ConfiguredServer>(definition_entry(doc.dump()), BackendContext{"error"},
        ConfiguredServerServices{std::make_shared<Services>(fixture), fixture.effects().make_process});
}
std::string load_with(WrappedServer& server, ModelType type, std::vector<std::string> labels = {}, json parallel = nullptr) {
    RecipeOptions options(recipe(), json::object());
    options.set_option("ctx_size", 4096);
    if (!parallel.is_null()) options.set_option("parallel_requests", parallel);
    auto model = fixture_model();
    model.type = type;
    model.labels = std::move(labels);
    server.set_model_metadata("user.fixture", "fixture/repo", type, DEVICE_NPU, options);
    try {
        server.load("user.fixture", model, options, false);
    } catch (const ConfigurationException& error) {
        return std::string("configuration: ") + error.what();
    } catch (const std::exception& error) {
        return std::string("runtime: ") + error.what();
    }
    return "";
}
void loaded_metadata() {
    MetadataHttp http;
    const json llama = {
        {"context", {{"source", "llamacpp_props"}, {"model_types", {"llm", "classification"}}, {"exclude_labels", {"systemone"}}}},
        {"parallel", {{"source", "llamacpp_slots"}, {"verify", true}, {"model_types", {"llm", "classification"}}, {"exclude_labels", {"systemone"}}}},
        {"reasoning", {{"source", "llamacpp_props"}, {"model_types", {"llm"}}}}};
    const json props = {{"default_generation_settings", {{"n_ctx", 8192}}}, {"chat_template_caps", {{"reasoning_effort_levels", {"low", "high"}}}}};
    const json two_slots = json::array({{{"id", 0}, {"n_ctx", 4096}}, {{"id", 1}, {"n_ctx", 4096}}});
    {
        Fixture fixture(http.port); auto server = metadata_server(fixture, llama);
        http.serve(props, two_slots, nullptr);
        check(load_with(*server, ModelType::LLM, {}, 2).empty(), "LoadedMetadata llama.cpp probes after readiness");
        check(server->chat_context_capacity() == 8192 && server->get_reasoning_effort_levels() == std::vector<std::string>{"none", "low", "high"} &&
            server->parallel_report() == json{{"requests", 2}, {"context_tokens", 4096}, {"kv", "shared"}, {"on_overflow", "error"}, {"verified", true}} &&
            http.count("/props") == 2 && http.count("/slots") == 1 && http.count("/v1/models") == 0, "LoadedMetadata llama.cpp capacity, slots report and effort levels");
        server->unload();
        http.serve(props, two_slots, nullptr);
        check(load_with(*server, ModelType::EMBEDDING).empty() && server->chat_context_capacity() == 0 &&
            server->parallel_report() == json::object() && server->get_reasoning_effort_levels().empty() &&
            http.count("/props") == 0 && http.count("/slots") == 0, "LoadedMetadata resets at load and skips undeclared model types");
        server->unload();
        http.serve(props, two_slots, nullptr);
        check(load_with(*server, ModelType::LLM, {"systemone"}).empty() && server->chat_context_capacity() == 0 &&
            server->parallel_report() == json::object() && server->get_reasoning_effort_levels().size() == 3 &&
            http.count("/props") == 1 && http.count("/slots") == 0, "LoadedMetadata excluded labels skip only their records");
        server->unload();
    }
    for (const bool wrong_count : {true, false}) {
        Fixture fixture(http.port); auto server = metadata_server(fixture, llama);
        http.serve(props, wrong_count ? json::array({{{"n_ctx", 4096}}}) : json::array({{{"n_ctx", 1024}}, {{"n_ctx", 1024}}}), nullptr);
        const auto error = load_with(*server, ModelType::LLM, {}, 2);
        check(error == (wrong_count
            ? "configuration: llama.cpp did not start 2 parallel requests of 4096 tokens each: llama-server started 1 slots, not 2. Check the llama.cpp backend version, llamacpp_args and memory."
            : "runtime: llama.cpp did not start 2 parallel requests of 4096 tokens each: a llama-server slot holds 1024 tokens, not 4096. Check the llama.cpp backend version, llamacpp_args and memory.") &&
            fixture.stops == 1 && server->get_process_id() == 0, wrong_count ? "LoadedMetadata wrong slot count is a configuration error" : "LoadedMetadata short slots fail the load");
    }
    {
        Fixture fixture(http.port); auto server = metadata_server(fixture, llama);
        http.serve(props, json::array({{{"n_ctx", 4096}}}), nullptr);
        check(load_with(*server, ModelType::LLM).empty() && fixture.stops == 0 &&
            server->parallel_report() == json{{"requests", 1}, {"context_tokens", 4096}, {"kv", "per_request"}, {"verified", true}}, "LoadedMetadata verifies only an explicit request count");
        server->unload();
    }
    const json gufo = {{"context", {{"source", "models_context_length"}}}, {"parallel", {{"source", "gufo_props"}, {"verify", true}}}, {"reasoning", {{"source", "models"}}}};
    const json models = {{"data", json::array({{{"id", "other"}, {"context_length", 1}}, {{"id", "user.fixture"}, {"context_length", 32768}, {"max_model_len", 16384}, {"supported_reasoning_levels", {"minimal", "high", "high", "bad level"}}}})}};
    {
        Fixture fixture(http.port); auto server = metadata_server(fixture, gufo);
        http.serve({{"total_slots", 2}}, nullptr, models);
        check(load_with(*server, ModelType::LLM, {}, 2).empty() && server->chat_context_capacity() == 32768 &&
            server->parallel_report() == json{{"requests", 2}, {"context_tokens", 32768}, {"kv", "per_request"}, {"verified", true}} &&
            server->get_reasoning_effort_levels() == std::vector<std::string>{"minimal", "high"}, "LoadedMetadata gufo models context, props sessions and model levels");
        server->unload();
        http.serve({{"total_slots", 1}}, nullptr, models);
        check(load_with(*server, ModelType::LLM, {}, 2) == "configuration: gufo did not start 2 parallel requests: gufo started 1 sessions, not 2" &&
            fixture.stops == 2, "LoadedMetadata gufo session mismatch is a configuration error");
    }
    {
        Fixture fixture(http.port); auto server = metadata_server(fixture, {{"context", {{"source", "models_max_model_len"}}}, {"parallel", {{"source", "vllm"}, {"model_types", {"llm"}}}}});
        http.serve(nullptr, nullptr, models);
        check(load_with(*server, ModelType::LLM, {}, 3).empty() && server->chat_context_capacity() == 16384 &&
            server->parallel_report() == json{{"context_tokens", 16384}, {"kv", "paged"}, {"on_overflow", "queue"}, {"verified", false}} &&
            server->get_reasoning_effort_levels().empty(), "LoadedMetadata vLLM max_model_len and paged report");
        server->unload();
        http.serve(nullptr, nullptr, nullptr);
        check(load_with(*server, ModelType::LLM).empty() && server->chat_context_capacity() == 0 &&
            server->parallel_report() == json{{"kv", "paged"}, {"on_overflow", "queue"}, {"verified", false}}, "LoadedMetadata missing metadata never fails a load");
        server->unload();
    }
}
}
int main() {
    set_env("LEMONADE_BACKEND_WATCHDOG_POLL_SECONDS", "1");
    set_env("LEMONADE_BACKEND_WATCHDOG_GRACE_SECONDS", "10");
    loaded_metadata();
    Http http;
    {
        Fixture fixture(http.port); auto server = arm(fixture);
        check(server->chat_completion(json::object()) == json::parse(R"({"error":{"message":"No model loaded: RyzenAI-Server","type":"model_not_loaded"}})"), "literal no loaded model envelope");
        load(*server);
        for (const auto& [operation, endpoint] : std::vector<std::pair<BackendOperation, std::string>>{{BackendOperation::ChatCompletion, "/v1/chat/completions"}, {BackendOperation::Completion, "/v1/completions"}, {BackendOperation::Responses, "/v1/responses"}}) {
            const auto response = server->dispatch_completion_operation(operation, {{"z", 0}, {"model", "user.fixture"}, {"a", nullptr}});
            check(response == json::parse(R"({"choices":[],"usage":{"prompt_tokens":3,"completion_tokens":2}})") && http.body == R"({"a":null,"model":"user.fixture","z":0})" && http.path == endpoint, "buffered identity wire and JSON response literals");
            for (const std::string body : {std::string("{ \"stream\" : true, \"z\":0, \"a\":null }"), std::string("malformed")}) {
                Capture capture; int callbacks = 0;
                server->forward_streaming_request(endpoint, body, capture.sink, true, 5, [&](const auto& telemetry) { ++callbacks; check(telemetry.output_tokens == 2 && telemetry.prompt_tokens == 3, "callback usage frame literals"); });
                check(http.body == body && http.path == endpoint && capture.bytes == http.stream && callbacks == 1, "original identity bytes including malformed input and split SSE frames/DONE");
            }
            Capture bytes; int callbacks = 0;
            server->forward_streaming_request(endpoint, "malformed", bytes.sink, false, 5, [&](const auto&) { ++callbacks; });
            check(bytes.bytes == http.stream && callbacks == 0 && bytes.done == 1, "explicit non-SSE forwarding preserves raw byte mode");
        }
        http.status = 400; http.reply = "bad request";
        check(server->completion(json::object()) == json::parse(R"({"error":{"message":"bad request","type":"invalid_request_error","status_code":400,"details":{"backend":"RyzenAI-Server","response":"bad request"}}})"), "literal buffered backend error status/details/identity");
        Capture backend_error;
        server->forward_streaming_request("/v1/completions", "{}", backend_error.sink);
        check(backend_error.bytes == "data: {\"error\":{\"message\":\"bad request\",\"status_code\":400,\"type\":\"backend_error\"}}\n\n", "literal streaming backend error frame without DONE");
        http.reply = R"({"error":{"message":"context window exceeded","type":"invalid_request_error","code":"context_length_exceeded"}})";
        const auto context_error = server->responses(json::object());
        check(context_error["error"]["code"] == "context_length_exceeded" && context_error["error"]["type"] == "invalid_request_error" && context_error["error"]["details"]["backend"] == ("RyzenAI-Server"), "backend type/code context-window preservation");
        http.status = 200; http.reply = R"({"choices":[],"usage":{"prompt_tokens":3,"completion_tokens":2}})";
        {
            std::atomic<bool> cancel{true}; WrappedServer::RequestCancelScope scope(utils::RequestCancelToken{&cancel});
            check(server->chat_completion(json::object())["error"]["message"] == "Request cancelled by client", "pre-forward cancellation literal");
        }
        {
            http.delay(); std::atomic<bool> cancel{false}; std::promise<json> result; auto finished = result.get_future();
            std::thread worker([&] { WrappedServer::RequestCancelScope scope(utils::RequestCancelToken{&cancel}); result.set_value(server->chat_completion(json::object())); });
            check(http.wait() && server->get_backend_health_state() == "busy", "active buffered request accounting");
            const auto began = std::chrono::steady_clock::now(); cancel = true;
            const bool prompt = finished.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
            http.unblock(); worker.join();
            check(prompt && finished.get()["error"]["message"] == "Request cancelled by client" && std::chrono::steady_clock::now() - began < std::chrono::seconds(4), "slow transfer cancelled upstream before fake response released");
            check(server->get_backend_health_state() == "ready" && !server->was_watchdog_triggered() && fixture.stops == 0, "cancellation releases accounting without reload");
        }
        {
            http.delay(); Capture capture;
            std::thread worker([&] { server->forward_streaming_request("/v1/completions", "malformed", capture.sink); });
            check(http.wait() && server->get_backend_health_state() == "busy", "active streaming accounting before first output");
            http.unblock(); worker.join(); check(server->get_backend_health_state() == "ready", "streaming accounting released");
        }
        {
            http.delay(); Capture capture; std::promise<void> result; auto finished = result.get_future();
            std::thread worker([&] { server->forward_streaming_request("/v1/completions", "malformed", capture.sink, false, 1); result.set_value(); });
            check(http.wait(), "explicit forwarding timeout fixture entered");
            const bool timed_out = finished.wait_for(std::chrono::seconds(8)) == std::future_status::ready;
            http.unblock(); worker.join();
            check(timed_out && capture.bytes.find("streaming_error") != std::string::npos && capture.done == 1 && !server->was_watchdog_triggered(), "incoming one-second timeout preserved independent of global timeout");
        }
        Capture rejected; rejected.sink.write = [](const char*, size_t) { return false; };
        server->forward_streaming_request("/v1/responses", "malformed", rejected.sink);
        check(!server->was_watchdog_triggered() && fixture.stops == 0 && server->get_backend_health_state() == "ready", "sink rejection no reset and released scope");
        server->unload();
        check(fixture.stops == 1 && server->get_process_id() == 0 && server->get_backend_port() == 0 && server->get_launch_command().empty(), "unload clears command/process/port");
        for (int scenario = 0; scenario < 3; ++scenario) {
            Fixture failure(http.port); auto failed = arm(failure); std::atomic<bool> cancel{scenario == 1};
            failed->set_load_cancel_flag(&cancel); if (scenario == 0) failure.child_running = false;
            std::string message;
            try {
                if (scenario < 2) load(*failed);
                else { ServerCommand command; command.program = "fake"; command.port = http.port; command.ready_endpoint = "/unavailable"; Access::start(*failed, failure.effects().make_process({}, ""), command, 1); }
            } catch (const std::runtime_error& error) { message = error.what(); }
            check(message == ("RyzenAI-Server failed to start") && failure.stops == 1 && failed->get_process_id() == 0, "literal child-exit/cancel/timeout readiness cleanup");
        }
        {
            Fixture crash(http.port); auto idle = arm(crash); load(*idle);
            const int before = http.health_calls.load();
            http.delay();
            std::thread worker([&] { idle->completion(json::object()); });
            check(http.wait(), "watchdog fixture active buffered work");
            std::this_thread::sleep_for(std::chrono::milliseconds(11200));
            check((http.health_calls > before && http.model_calls == 0), "watchdog keeps promoted models endpoint during active silence");
            http.unblock(); worker.join();
            crash.child_running = false;
            std::unique_lock<std::mutex> lock(crash.stop_mutex);
            check(crash.stopped.wait_for(lock, std::chrono::seconds(3), [&] { return crash.stops == 1; }) && idle->was_watchdog_triggered(), "idle crash watchdog cleanup");
        }
        for (int progress : {0, 1}) {
            Fixture crash(http.port); auto failed = arm(crash); load(*failed);
            http.disconnect = progress; http.on_disconnect = [&] { crash.child_running = false; };
            Capture capture; bool retry = false;
            try { failed->forward_streaming_request("/v1/completions", "malformed", capture.sink); } catch (const BackendStreamRetryableReset&) { retry = true; }
            check(retry == (progress == 0) && crash.stops == 1 && failed->was_watchdog_triggered(), "retry before output only; no replay after output");
            if (progress == 0) check(capture.bytes.empty(), "retry emitted no bytes");
            else check(capture.bytes.find("data: {\"partial\":true}") == 0 && capture.bytes.find("\"backend\":\"RyzenAI-Server\"") != std::string::npos && capture.bytes.find("backend_watchdog_reset") != std::string::npos, "partial SSE plus backend reset identity");
            http.disconnect = -1; http.on_disconnect = {};
        }
        { Fixture cleanup(http.port); { auto child = arm(cleanup); load(*child); } check(cleanup.stops == 1, "destructor stops fake child"); }
    }
    const auto root = std::filesystem::temp_directory_path() / ("configured-llm-public-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root); utils::set_cache_dir(root.string()); utils::set_config_dir(root.string());
    const std::string previous = std::getenv("PATH") ? std::getenv("PATH") : ""; set_env("PATH", root.string().c_str()); set_env("LEMONADE_FLM_NPU_BIN", "");
    {
        auto configuration = ConfigFile::base_defaults();
        configuration.update(json{{"offline", true}, {"disable_model_filtering", true}, {"no_fetch_executables", true}, {"auto_evict", false}, {"auto_check_model_updates", false}, {"inhibit_suspend", false}, {"log_level", "error"}});
        auto config = std::make_shared<RuntimeConfig>(configuration); RuntimeConfig::set_global(config.get());
        {
            Server frontend(config, root.string(), root.string());
            auto& router = MediaResponseTestHook::router(frontend);
            auto& models = MediaResponseTestHook::models(frontend);
            models.register_user_model("user.fixture", {{"recipe", recipe()}, {"checkpoint", "fixture/repo"}}, "", false);
            Fixture fixture(http.port); auto server = arm(fixture); load(*server); auto* resident = server.get();
            RoutingHelperTestHook::add(router, std::move(server));
            const auto identity = RoutingHelperTestHook::identity(router, resident);
            check(identity.model_name == "user.fixture" && identity.checkpoint == "fixture/repo" && identity.recipe == recipe() && identity.device == ("npu"), "real router telemetry public recipe/model/checkpoint/device");
            http.delay(); json response;
            std::thread worker([&] { response = router.chat_completion({{"model", "user.fixture"}, {"messages", json::array()}}); });
            check(http.wait() && resident->is_busy(), "real router admission held during buffered fake work");
            http.unblock(); worker.join();
            check(response.contains("choices") && !resident->is_busy(), "real router response and acquisition release");
            http.status = 400; http.reply = "bad request";
            httplib::Request request; request.is_connection_closed = [] { return false; }; request.body = R"({"model":"user.fixture","messages":[]})"; httplib::Response result; result.status = 200;
            MediaResponseTestHook::chat(frontend, request, result);
            check(result.status == 400 && result.body == (R"({"error":{"details":{"backend":"RyzenAI-Server","response":"bad request"},"message":"bad request","status_code":400,"type":"invalid_request_error"}})") && !resident->is_busy(), "real public handler literal error status/body and release");
            http.status = 200; http.reply = R"({"choices":[],"usage":{"prompt_tokens":3,"completion_tokens":2}})";
        }
        RuntimeConfig::set_global(nullptr);
    }
    set_env("PATH", previous.c_str()); std::filesystem::remove_all(root);
    std::printf("%d/%d checks passed\n", checks - failures, checks); return failures ? 1 : 0;
}
