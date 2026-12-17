#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <httplib.h>
#include <lemon/backends/configured/configured_server.h>
#include <lemon/backends/thenoise/thenoise_server.h>
#include <lemon/utils/json_utils.h>
#include <lemon/utils/http_client.h>
#include <lemon/utils/path_utils.h>
#include <lemon/server/image_responses.h>

namespace lemon::backends {
struct ConfiguredServerTestAccess {
    static void attach(ConfiguredServer& server, int port, std::unique_ptr<ServerProcess> proc) {
        server.port_ = port;
        server.process_ = std::move(proc);
        server.model_type_ = ModelType::MESH;
        server.recipe_options_ = RecipeOptions("thenoise", json::object());
        server.set_state(ModelState::READY);
    }
    static void set_process(ConfiguredServer& server, std::unique_ptr<ServerProcess> proc) {
        server.process_ = std::move(proc);
    }
    static void set_type(ConfiguredServer& server, ModelType type) { server.model_type_ = type; }
    static void set_options(ConfiguredServer& server, const json& values) {
        server.recipe_options_ = RecipeOptions("thenoise", values);
    }
    static bool start_watchdog(ConfiguredServer& server) {
        server.start_backend_watchdog("/health");
        return server.backend_watchdog_running();
    }
    static bool watchdog_running(const ConfiguredServer& server) { return server.backend_watchdog_running(); }
    static void stop(ConfiguredServer& server) { server.stop_server(); }
    static json run_job(ConfiguredServer& server, const std::string& kind, const json& body,
                        const utils::RequestCancelToken& cancel, json& status,
                        utils::HttpResponse& content, long content_timeout,
                        std::chrono::milliseconds render_timeout,
                        std::chrono::milliseconds poll_interval) {
        return server.run_thenoise_job(kind, body, cancel, status, content, content_timeout,
                                                render_timeout, poll_interval);
    }
};
}

namespace {
using lemon::json;
int failures = 0;
void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
}

// Track the actual stop_server() call without launching a GPU process.
class FakeMeshProcess : public lemon::ServerProcess {
public:
    explicit FakeMeshProcess(int& stops, std::atomic<bool>* entered = nullptr,
                             std::atomic<bool>* release = nullptr)
        : ServerProcess({}), stops_(stops), entered_(entered), release_(release) {}
    std::string start(const lemon::ServerCommand&) override { return "127.0.0.1"; }
    bool running() const override { return true; }
    void stop() override {
        if (entered_) entered_->store(true);
        if (release_) while (!release_->load()) std::this_thread::yield();
        ++stops_;
    }
private:
    int& stops_;
    std::atomic<bool>* entered_;
    std::atomic<bool>* release_;
};

class FakeMeshModel {
public:
    FakeMeshModel(int port, int& stops)
        : server_(lemon::backends::thenoise::configured_entry(), lemon::backends::BackendContext{"error"}) {
        lemon::backends::ConfiguredServerTestAccess::attach(server_, port, std::make_unique<FakeMeshProcess>(stops));
    }
    void model_3d_generations(const json& request, httplib::DataSink& sink) {
        server_.model_3d_generations(request, sink);
    }
    json image_generations(const json& request) { return server_.image_generations(request); }
    json image_edits(const json& request) { return server_.image_edits(request); }
    bool is_backend_alive() const { return server_.is_backend_alive(); }
    void request_backend_reset_from_watchdog(const std::string& reason) {
        server_.request_backend_reset_from_watchdog(reason);
    }
    json short_job(const std::string& kind,
                   std::chrono::milliseconds render_timeout = std::chrono::milliseconds(100),
                   std::chrono::milliseconds poll_interval = std::chrono::milliseconds(10)) {
        json job_status;
        lemon::utils::HttpResponse content;
        return lemon::backends::ConfiguredServerTestAccess::run_job(
            server_, kind, {{"image", "aW1hZ2U="}}, {}, job_status, content, 120,
            render_timeout, poll_interval);
    }
    bool start_watchdog() { return lemon::backends::ConfiguredServerTestAccess::start_watchdog(server_); }
    bool watchdog_running() const { return lemon::backends::ConfiguredServerTestAccess::watchdog_running(server_); }
    void block_process_stop(int& stops, std::atomic<bool>& entered, std::atomic<bool>& release) {
        lemon::backends::ConfiguredServerTestAccess::set_process(
            server_, std::make_unique<FakeMeshProcess>(stops, &entered, &release));
    }
    void stop() { lemon::backends::ConfiguredServerTestAccess::stop(server_); }
    void type(lemon::ModelType type) { lemon::backends::ConfiguredServerTestAccess::set_type(server_, type); }
    void options(const json& values) { lemon::backends::ConfiguredServerTestAccess::set_options(server_, values); }

private:
    lemon::backends::ConfiguredServer server_;
};

std::string generate(FakeMeshModel& model, json request = json::object()) {
    request["image"] = "aW1hZ2U=";
    std::string result;
    httplib::DataSink sink;
    sink.write = [&](const char* data, size_t len) { result.append(data, len); return true; };
    sink.done = []() {};
    sink.is_writable = []() { return true; };
    model.model_3d_generations(request, sink);
    return result;
}

int status(const std::string& result) {
    const auto parsed = json::parse(result, nullptr, false);
    return parsed.is_object() && parsed.contains("error")
        ? parsed["error"].value("status_code", 0) : 0;
}

// Small GLB 2.0 with a padded JSON chunk.
const std::string glb = std::string("glTF\x02\0\0\0\x30\0\0\0\x1c\0\0\0JSON", 20)
    + R"({"asset":{"version":"2.0"}} )";
const std::string stl = std::string(80, '\0') + std::string("\x01\0\0\0", 4) + std::string(50, '\0');
const std::string obj = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
const std::string png = "\x89PNG\r\n\x1a\n" "test";
const std::string webp = "RIFF!2#4" "WEBPVP8 ";
} // namespace

int main() {
    // This test must exercise the watchdog even if the caller disabled it.
    // Set the environment before launching any test threads.
    lemon::utils::set_environment_variable_utf8("LEMONADE_BACKEND_WATCHDOG", "1");
    lemon::utils::set_environment_variable_utf8("LEMONADE_BACKEND_WATCHDOG_POLL_SECONDS", "1");
    httplib::Server backend;
    std::atomic<int> calls{0}, polls{0}, cancels{0}, downloads{0}, after_cancel{0};
    std::atomic<int> mode{0}, refusals{0}, slow_initial_calls{0}, slow_retry_calls{0};
    std::atomic<bool> cancel{false}, release_slow_submits{false};
    std::mutex body_mutex;
    json last_body;
    std::string last_path;
    const auto body = [&] {
        std::lock_guard<std::mutex> lock(body_mutex);
        return last_body;
    };
    const auto path = [&] {
        std::lock_guard<std::mutex> lock(body_mutex);
        return last_path;
    };
    backend.Post(R"(/jobs/(mesh|text2image|edit))", [&](const httplib::Request& req, httplib::Response& res) {
        if (mode == 15) {
            // Exercise the initial and retry transport timeouts independently
            // and concurrently. Release stalled handlers as soon as both finish.
            const bool editing = req.path == "/jobs/edit";
            auto& count = editing ? slow_retry_calls : slow_initial_calls;
            if (++count > 1 || !editing) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                while (!release_slow_submits && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            res.status = 429;
            res.set_content(R"({"error":"job queue is full"})", "application/json");
            return;
        }
        ++calls;
        polls = 0;
        cancels = 0;
        after_cancel = 0;
        const auto payload = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(body_mutex);
            last_body = payload;
            last_path = req.path;
        }
        if (mode == 1) {
            res.status = 400;
            res.set_content("invalid mesh input", "text/plain");
        } else if (mode == 9) {
            res.status = 500;
            res.set_content(R"({"error":"image job failed: cannot identify image file"})",
                            "application/json");
        } else if ((mode == 11 && refusals++ < 2) ||
                   (mode == 12 && refusals++ < 24) || mode == 13) {
            if (mode == 13) cancel = true;
            res.status = 429;
            res.set_content(R"({"error":"job queue is full"})", "application/json");
        } else if (mode == 17 || mode == 18) {
            if (mode == 18) cancel = true;
            res.status = 503;
            res.set_content(R"({"error":"can't start new thread"})", "application/json");
        } else if (mode == 3) {
            // The submission may have succeeded but its ID was lost.
            res.status = 202;
            res.set_header("Connection", "close");
            res.set_content_provider(128, "application/json",
                [](size_t, size_t, httplib::DataSink&) { return false; });
        } else {
            if (mode == 7) cancel = true;
            res.status = 202;
            res.set_content(R"({"id":"job_123","status":"queued"})", "application/json");
        }
    });
    backend.Get("/jobs/job_123", [&](const httplib::Request&, httplib::Response& res) {
        ++polls;
        if (mode == 19 || mode == 20) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        if (mode == 23 && polls <= 3) {
            res.status = 503;
            res.set_content(R"({"error":"temporarily unavailable"})", "application/json");
        } else if (mode == 6 || mode == 7) {
            cancel = true;
            // Acknowledging the cancel must not release the inference slot.
            if (cancels == 0 || polls < 3) {
                res.set_content(R"({"status":"running"})", "application/json");
            } else {
                res.set_content(R"({"status":"canceled"})", "application/json");
            }
        } else if (mode == 10) {
            // Fail the test instead of hanging if the render deadline regresses.
            if (polls >= 24) {
                res.set_content(R"({"status":"failed","error":"test deadline exceeded"})", "application/json");
            } else if (cancels == 0 || ++after_cancel < 3) {
                res.set_content(R"({"status":"running"})", "application/json");
            } else {
                res.set_content(R"({"status":"canceled"})", "application/json");
            }
        } else if (mode == 24 && polls <= 8) {
            res.set_content(R"({"status":"running"})", "application/json");
        } else if (mode == 14 || mode == 20) {
            res.status = 404;
            res.set_content(R"({"error":"unknown job"})", "application/json");
        } else if (mode == 8) {
            res.set_content(R"({"status":"failed","error":"inference failed"})", "application/json");
        } else {
            res.set_content(R"({"status":"completed"})", "application/json");
        }
    });
    backend.Post("/jobs/job_123/cancel", [&](const httplib::Request&, httplib::Response& res) {
        ++cancels;
        res.set_content(R"({"status":"canceling"})", "application/json");
    });
    backend.Get("/jobs/job_123/content", [&](const httplib::Request&, httplib::Response& res) {
        ++downloads;
        if (mode == 21) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        const auto payload = body();
        if (mode == 2) {
            res.set_content("not a GLB", "model/gltf-binary");
        } else if (mode == 5) {
            // Unlike a lost submit, a lost terminal artifact is harmless to the GPU.
            res.set_header("Connection", "close");
            res.set_content_provider(128, "model/gltf-binary",
                [](size_t, size_t, httplib::DataSink&) { return false; });
        } else if (path() != "/jobs/mesh") {
            if (mode == 25) {
                res.set_content(webp, "image/webp");
            } else {
                res.set_content(png, mode == 22 ? "image/x-png" : "image/png");
            }
        } else if (mode == 4) {
            res.set_content(stl.substr(0, stl.size() - 1), "model/stl");
        } else if (payload.value("output_format", "") == "stl") {
            res.set_content(stl, "model/stl");
        } else if (payload.value("output_format", "") == "obj") {
            res.set_content(obj, "model/obj");
        } else {
            res.set_content(glb, "model/gltf-binary");
        }
    });
    const int port = backend.bind_to_any_port("127.0.0.1");
    if (port <= 0) return 1;
    std::thread thread([&] { backend.listen_after_bind(); });
    backend.wait_until_ready();

    int stops = 0;
    FakeMeshModel model(port, stops);
    check("successful mesh keeps backend warm", generate(model) == glb && model.is_backend_alive() && stops == 0);
    mode = 1;
    check("complete HTTP error keeps backend warm", status(generate(model)) == 400 && model.is_backend_alive() && stops == 0);
    mode = 2;
    check("complete invalid GLB keeps backend warm", status(generate(model)) == 502 && model.is_backend_alive() && stops == 0);
    {
        std::atomic<bool> cancel{true};
        lemon::WrappedServer::RequestCancelScope scope(lemon::utils::RequestCancelToken{&cancel});
        check("pre-cancel does not submit or stop backend", status(generate(model)) == 499 && calls == 3 && stops == 0);
    }
    mode = 0;
    model.options({{"triangles", 0.2}, {"octree_resolution", 192}, {"steps", 12},
                   {"cfg_scale", 5.0}, {"sampler", "euler"}});
    check("stored mesh settings and GLB default", generate(model) == glb && body() == json({
        {"image", "aW1hZ2U="}, {"output_format", "glb"}, {"triangles", 0.2},
        {"octree_resolution", 192}, {"steps", 12}, {"guidance_scale", 5.0}, {"sampler", "euler"}}));
    const json request = {{"model", "alias"}, {"ctx_size", 2048}, {"resolution", 512},
        {"uv", "box"}, {"bg_removal", "threshold"}, {"response_format", "stl"},
        {"triangles", 0.5}, {"octree_resolution", 96}, {"steps", 4}, {"smooth", 0.3},
        {"floaters", 0.1}, {"latents", 2048}, {"cfg_scale", 2.0}, {"sampler", "heun"}};
    check("native STL bytes and request precedence", generate(model, request) == stl && body() == json({
        {"image", "aW1hZ2U="}, {"output_format", "stl"}, {"triangles", 0.5},
        {"octree_resolution", 96}, {"steps", 4}, {"smooth", 0.3}, {"floaters", 0.1},
        {"latents", 2048}, {"guidance_scale", 2.0}, {"sampler", "heun"}}));
    check("native OBJ bytes", generate(model, {{"response_format", "obj"}}) == obj);
    mode = 4;
    check("truncated STL keeps backend warm", status(generate(model, {{"response_format", "stl"}})) == 502 &&
          model.is_backend_alive() && stops == 0);
    mode = 5;
    check("incomplete terminal content keeps backend warm", status(generate(model)) == 502 &&
          model.is_backend_alive() && stops == 0);
    mode = 8;
    const int before_failed_job = downloads.load();
    check("terminal failure keeps backend warm", status(generate(model)) == 502 &&
          downloads == before_failed_job && model.is_backend_alive() && stops == 0);

    {
        int transient_stops = 0;
        FakeMeshModel transient_model(port, transient_stops);
        mode = 23;
        const int before_submit = calls.load();
        const int before_download = downloads.load();
        check("mesh survives three consecutive poll failures", generate(transient_model) == glb &&
              calls == before_submit + 1 && polls == 4 && cancels == 0 &&
              downloads == before_download + 1 && transient_model.is_backend_alive() &&
              transient_stops == 0);
    }

    mode = 6;
    {
        const int before = downloads.load();
        lemon::WrappedServer::RequestCancelScope scope(lemon::utils::RequestCancelToken{&cancel});
        check("mesh cancel waits for terminal state", status(generate(model)) == 499 &&
              cancels == 1 && polls == 3 && downloads == before &&
              model.is_backend_alive() && stops == 0);
    }
    cancel = false;
    mode = 0;
    check("next mesh succeeds on same backend", generate(model) == glb && stops == 0);

    mode = 10;
    const int before_timeout = downloads.load();
    const auto timed_out = model.short_job("mesh");
    check("mesh render deadline cancels and waits for settlement",
          timed_out.contains("error") && timed_out["error"].value("status_code", 0) == 504 &&
          cancels == 1 && after_cancel == 3 && downloads == before_timeout &&
          model.is_backend_alive() && stops == 0);
    mode = 0;
    check("mesh succeeds after settled timeout", generate(model) == glb && stops == 0);

    model.type(lemon::ModelType::IMAGE);
    model.options(json::object());
    const int before_images = calls.load();
    const auto images = model.image_generations({{"prompt", "test"}, {"out", "json"}, {"n", 2}});
    const auto data = images.value("data", json::array());
    check("image jobs preserve n and b64_json", data.size() == 2 &&
          lemon::utils::JsonUtils::base64_decode(data[0].value("b64_json", "")) == png &&
          lemon::utils::JsonUtils::base64_decode(data[1].value("b64_json", "")) == png &&
          calls == before_images + 2 && path() == "/jobs/text2image" &&
          body().value("out", "") == "json" && !body().contains("upscale"));
    const json edit = {{"prompt", "edit"}, {"image_files", json::array({
        {{"data", "first"}}, {{"data", "second"}}})}};
    mode = 9;
    const int before_rejection = downloads.load();
    const auto rejected = model.image_edits(edit);
    check("native edit rejection keeps backend warm",
          rejected.contains("error") && rejected["error"].value("status_code", 0) == 500 &&
          polls == 0 && downloads == before_rejection && model.is_backend_alive() && stops == 0);
    mode = 22;
    const auto edited = model.image_edits(edit);
    const auto edit_data = edited.value("data", json::array());
    check("edit job preserves reference images and accepts image/x-png", edit_data.size() == 1 &&
          lemon::utils::JsonUtils::base64_decode(edit_data[0].value("b64_json", "")) == png &&
          path() == "/jobs/edit" && body().at("image") == json::array({"first", "second"}) &&
          !body().contains("image_files") && !body().contains("upscale"));

    model.image_edits({{"prompt", "edit"}, {"image", "aW1hZ2U="}});
    check("a native image string reaches the backend", body().value("image", "") == "aW1hZ2U=");
    model.image_edits({{"prompt", "edit"}, {"image", json::array({"one", "two"})}});
    check("a native image array reaches the backend",
          body()["image"] == json::array({"one", "two"}));

    mode = 25;
    const auto wide = model.image_generations({{"prompt", "test"}, {"output_format", "webp"}});
    const auto wide_data = wide.value("data", json::array());
    check("an explicit output_format is delivered verbatim", wide_data.size() == 1 &&
          !wide.contains("error") && body().value("output_format", "") == "webp" &&
          lemon::utils::JsonUtils::base64_decode(wide_data[0].value("b64_json", "")) == webp);

    mode = 0;
    model.image_generations({{"prompt", "test"}, {"upscale", true}});
    check("explicit upscale is forwarded", body().value("upscale", false) == true);
    model.image_generations({{"prompt", "test"}, {"refine_steps", 2}});
    check("a refine knob leaves the upscale answer to the backend",
          body().contains("refine_steps") && !body().contains("upscale"));
    model.image_generations({{"prompt", "test"}, {"upscale", nullptr}});
    check("an explicit null asks the model", !body().contains("upscale"));

    for (const bool editing : {false, true}) {
        mode = editing ? 7 : 6;
        cancel = false;
        const int before = downloads.load();
        const int submitted = calls.load();
        // Cover both an explicit job flag and a connection-liveness predicate.
        lemon::WrappedServer::RequestCancelScope scope(editing
            ? lemon::utils::RequestCancelToken{nullptr, [&] { return cancel.load(); }}
            : lemon::utils::RequestCancelToken{&cancel});
        const auto result = editing ? model.image_edits(edit)
                                    : model.image_generations({{"prompt", "test"}, {"n", 2}});
        check(editing ? "edit cancel during submit settles" : "image cancel during polling settles",
              result.contains("error") && result["error"].value("status_code", 0) == 499 &&
              result["error"]["details"].value("backend_job_settled", false) &&
              cancels == 1 && polls == 3 && calls == submitted + 1 &&
              downloads == before && model.is_backend_alive() && stops == 0);
    }
    cancel = false;
    mode = 0;
    check("next image succeeds on same backend", model.image_generations({{"prompt", "test"}}).contains("data") &&
          stops == 0);
    mode = 11;
    refusals = 0;
    const int before_retry = calls.load();
    check("image retries only explicit queue-full refusal",
          model.image_generations({{"prompt", "test"}}).contains("data") &&
          calls == before_retry + 3 && stops == 0);

    const auto old_idle = lemon::utils::HttpClient::inference_io_idle_timeout_seconds();
    lemon::utils::HttpClient::set_inference_io_idle_timeout_seconds(1);
    mode = 24;
    check("healthy image job outlives the inference inactivity setting",
          model.image_generations({{"prompt", "test"}}).contains("data") &&
          polls == 9 && cancels == 0 && model.is_backend_alive() && stops == 0);
    lemon::utils::HttpClient::set_inference_io_idle_timeout_seconds(old_idle);

    mode = 12;
    refusals = 0;
    const auto overload = model.short_job("edit");
    httplib::Response http_response;
    lemon::write_image_backend_response(overload, http_response);
    check("queue-full deadline returns retryable HTTP 429",
          overload.contains("error") && http_response.status == 429 &&
          polls == 0 && cancels == 0 && model.is_backend_alive() && stops == 0);
    json generic_error = {{"error", {{"backend", "sd-cpp"}, {"status_code", 429}}}};
    lemon::write_image_backend_response(generic_error, http_response);
    check("HTTP 429 is independent of backend", http_response.status == 429 &&
          http_response.body == generic_error.dump());
    generic_error["error"].erase("backend");
    lemon::write_image_backend_response(generic_error, http_response);
    check("HTTP 429 does not require a backend name", http_response.status == 429 &&
          http_response.body == generic_error.dump());
    generic_error["error"]["status_code"] = 400;
    lemon::write_image_backend_response(generic_error, http_response);
    check("other image errors keep HTTP 500 fallback", http_response.status == 500 &&
          http_response.body == generic_error.dump());
    mode = 13;
    cancel = false;
    {
        lemon::WrappedServer::RequestCancelScope scope(lemon::utils::RequestCancelToken{&cancel});
        const auto rejected_cancel = model.image_edits(edit);
        check("cancel during queue admission needs no job cancel",
              rejected_cancel.contains("error") &&
              rejected_cancel["error"].value("status_code", 0) == 499 &&
              polls == 0 && cancels == 0 && stops == 0);
    }
    cancel = false;
    mode = 10;
    const auto image_timeout = model.short_job("text2image");
    check("image render timeout cancels and settles",
          image_timeout.contains("error") && image_timeout["error"].value("status_code", 0) == 504 &&
          cancels == 1 && after_cancel == 3 && model.is_backend_alive() && stops == 0);
    mode = 14;
    const auto pruned = model.image_generations({{"prompt", "test"}});
    check("pruned terminal job does not stop backend",
          pruned.contains("error") && polls == 1 && model.is_backend_alive() && stops == 0);
    for (const int late_mode : {19, 20}) {
        mode = late_mode;
        const int before = downloads.load();
        const auto late = model.short_job("text2image");
        check(late_mode == 19 ? "late completion returns timeout" : "late pruning returns timeout",
              late.contains("error") && late["error"].value("status_code", 0) == 504 &&
              polls == 1 && cancels <= 1 && downloads == before &&
              model.is_backend_alive() && stops == 0);
    }
    mode = 21;
    const auto late_content = model.short_job("text2image");
    check("late image content returns timeout without recovery",
          late_content.contains("error") && late_content["error"].value("status_code", 0) == 504 &&
          model.is_backend_alive() && stops == 0);
    mode = 0;
    check("next image succeeds after pruned job", model.image_generations({{"prompt", "test"}}).contains("data") &&
          stops == 0);
    model.type(lemon::ModelType::MESH);

    mode = 3;
    const int before_transport_failure = calls.load();
    check("lost submit stops backend", status(generate(model)) == 502 && !model.is_backend_alive() && stops == 1);
    check("stopped instance cannot submit another mesh", status(generate(model)) == 502 && calls == before_transport_failure + 1 && stops == 1);

    for (const bool cancel_during_submit : {false, true}) {
        int ambiguous_stops = 0;
        FakeMeshModel ambiguous_model(port, ambiguous_stops);
        ambiguous_model.type(lemon::ModelType::IMAGE);
        cancel = false;
        mode = cancel_during_submit ? 18 : 17;
        const int before = calls.load();
        lemon::WrappedServer::RequestCancelScope scope(lemon::utils::RequestCancelToken{&cancel});
        const auto result = ambiguous_model.image_edits(edit);
        check(cancel_during_submit ? "ambiguous 503 cancellation is not settled"
                                  : "ambiguous 503 stops backend without retry",
              result.contains("error") &&
              (!cancel_during_submit ||
               (result["error"].value("status_code", 0) == 499 &&
                !result["error"].value("details", json::object()).value("backend_job_settled", false))) &&
              calls == before + 1 && polls == 0 &&
              !ambiguous_model.is_backend_alive() && ambiguous_stops == 1);
    }
    cancel = false;

    mode = 15;
    int initial_stops = 0, retry_stops = 0;
    FakeMeshModel initial_model(port, initial_stops), retry_model(port, retry_stops);
    initial_model.type(lemon::ModelType::IMAGE);
    retry_model.type(lemon::ModelType::IMAGE);
    json initial_result, retry_result;
    const int before_slow_polls = polls.load();
    std::thread initial([&] {
        initial_result = initial_model.short_job("text2image", std::chrono::seconds(1),
                                                 std::chrono::milliseconds(250));
    });
    std::thread retry([&] {
        retry_result = retry_model.short_job("edit", std::chrono::seconds(1),
                                             std::chrono::milliseconds(250));
    });
    initial.join();
    retry.join();
    release_slow_submits = true;
    check("initial image submit honors deadline",
          initial_result.contains("error") && initial_result["error"].value("status_code", 0) != 429 &&
          slow_initial_calls == 1 && polls == before_slow_polls &&
          !initial_model.is_backend_alive() && initial_stops == 1);
    // Expiry before retry is a known refusal; expiry in flight is ambiguous.
    check("queue-full retry honors deadline",
          retry_result.contains("error") && polls == before_slow_polls &&
          ((slow_retry_calls == 1 && retry_result["error"].value("status_code", 0) == 429 &&
            retry_model.is_backend_alive() && retry_stops == 0) ||
           (slow_retry_calls == 2 && retry_result["error"].value("status_code", 0) != 429 &&
            !retry_model.is_backend_alive() && retry_stops == 1)));

    int concurrent_stops = 0;
    FakeMeshModel concurrent_model(port, concurrent_stops);
    check("watchdog started for concurrent stop test", concurrent_model.start_watchdog());
    std::atomic<bool> go{false};
    const auto stop = [&] {
        while (!go.load()) std::this_thread::yield();
        concurrent_model.stop();
    };
    std::thread first(stop), second(stop);
    go = true;
    first.join();
    second.join();
    check("concurrent shutdown joins and stops once", concurrent_stops == 1 && !concurrent_model.is_backend_alive());

    int reset_stops = 0;
    std::atomic<bool> entered{false}, release{false}, reset_returned{false}, stop_returned{false};
    FakeMeshModel resetting_model(port, reset_stops);
    resetting_model.block_process_stop(reset_stops, entered, release);
    const bool watchdog_started = resetting_model.start_watchdog();
    std::thread reset([&] {
        resetting_model.request_backend_reset_from_watchdog("test reset");
        reset_returned = true;
    });
    const auto enter_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!entered && !reset_returned && std::chrono::steady_clock::now() < enter_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!entered) {
        release = true;
        reset.join();
        check("request-thread reset reaches process stop", false);
    } else {
        std::thread stop_during_reset([&] {
            resetting_model.stop();
            stop_returned = true;
        });
        // The watchdog has to exit before stop_server can wait for process termination.
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (resetting_model.watchdog_running() && std::chrono::steady_clock::now() < wait_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool reached_shutdown = watchdog_started && !resetting_model.watchdog_running();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const bool waited = !stop_returned.load();
        release = true;
        reset.join();
        stop_during_reset.join();
        check("stop waits for request-thread reset to finish",
              reached_shutdown && waited && reset_stops == 1 && stop_returned);
    }

    backend.stop();
    thread.join();
    return failures ? 1 : 0;
}
