#include <httplib.h>
#include <lemon/backends/configured/backend_spec_utils.h>
#include <lemon/backends/configured/configured_backend_ops.h>
#include <lemon/backends/configured/configured_server.h>
#include <lemon/backends/sdcpp/sdcpp_server.h>
#include <lemon/backends/thenoise/thenoise_server.h>
#include <lemon/backends/vllm/vllm_server.h>
#include <lemon/models/registry_types.h>
#include <lemon/runtime_config.h>
#include <lemon/utils/json_utils.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace lemon::backends {
struct ConfiguredServerTestAccess {
    struct AliveProcess final : ServerProcess {
        AliveProcess() : ServerProcess({}) {}
        std::string start(const ServerCommand&) override { return "127.0.0.1"; }
        bool running() const override { return true; }
        void stop() override {}
    };
    static void attach(ConfiguredServer& server, int port, const std::string& recipe,
                       const json& options = json::object(), int64_t max_model_len = 0,
                       const std::string& model_name = "test") {
        server.port_ = port;
        server.process_ = std::make_unique<AliveProcess>();
        server.recipe_options_ = RecipeOptions(recipe, options);
        server.max_model_len_ = max_model_len;
        server.model_name_ = model_name;
        server.mapping_.values = {{"model", {{"name", model_name}, {"checkpoint", ""}}}};
        server.set_state(ModelState::READY);
    }
};
}

namespace {

using lemon::json;
int g_failures = 0;

void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

void test_vllm() {
    const auto* ops = lemon::backends::vllm::ops();
    const auto* spec = lemon::backends::vllm::spec();
    check("vllm resolves hf_hub protocol", ops && ops->resolves_download_protocol(lemon::models::download_protocols::hf_hub));
    check("vllm ignores unknown protocol", ops && !ops->resolves_download_protocol("gguf"));
    check("vllm capabilities mask is zero", lemon::backends::vllm::capabilities() == 0u);

    check("vllm publishes stable and nightly ROCm channels and bundles its runtime",
          lemon::backends::vllm::configured_entry()->descriptor.rocm_channels ==
              std::vector<std::string>{"stable", "nightly"} &&
          lemon::backends::vllm::configured_entry()->descriptor.rocm_bundles_runtime);

#ifdef __linux__
    const auto direct = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "rocm", "", "vllm-portable-rocm-device-all-0.1.0",
        lemon::backends::native_platform()));
    check("vllm direct_url install params use the stable host without a config",
          direct.repo.empty() && direct.filename == "vllm-portable-rocm-device-all-0.1.0.tar.gz" &&
          direct.url == "https://rocm.frameworks.amd.com/whl-multi-arch/vllm/tarball/vllm-portable-rocm-device-all-0.1.0.tar.gz");
    {
        lemon::RuntimeConfig nightly(json{{"rocm_channel", "nightly"}});
        lemon::RuntimeConfig::set_global(&nightly);
        const auto channel = spec->install_params_fn(lemon::backends::configured_install_context(
            *spec, "rocm", "", "vllm-portable-rocm-device-all-0.1.0",
            lemon::backends::native_platform()));
        lemon::RuntimeConfig::set_global(nullptr);
        check("vllm rocm follows rocm_channel=nightly to the nightly host",
              channel.url == "https://rocm.frameworks-nightlies.amd.com/whl-multi-arch-staging/vllm/tarball/vllm-portable-rocm-device-all-0.1.0.tar.gz");
    }
    bool bad_backend = false;
    try {
        (void)spec->install_params_fn(lemon::backends::configured_install_context(
            *spec, "vulkan", "", "vllm-portable-rocm-device-all-0.1.0",
            lemon::backends::native_platform()));
    }
    catch (const std::runtime_error& e) { bad_backend = std::string(e.what()).find("Supported: rocm") != std::string::npos; }
    check("vllm rejects unsupported backend", bad_backend);
#endif

    httplib::Server mock;
    std::mutex mu;
    json last_chat;
    json last_stream;
    std::atomic<int> tokenize_calls{0};
    mock.Get("/metrics", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(
            "vllm:kv_cache_usage_perc{engine=\"0\"} 0.42\n"
            "vllm:num_requests_waiting 3\n"
            "vllm:num_requests_running 1\n",
            "text/plain");
    });
    mock.Post("/tokenize", [&](const httplib::Request&, httplib::Response& res) {
        ++tokenize_calls;
        res.set_content(R"({"count":4000})", "application/json");
    });
    std::vector<std::string> forwarded_models;
    auto remember_model = [&](const json& body) {
        std::lock_guard<std::mutex> lock(mu);
        forwarded_models.push_back(body.value("model", std::string()));
    };
    mock.Post("/v1/completions", [&](const httplib::Request& req, httplib::Response& res) {
        remember_model(json::parse(req.body));
        res.set_content(R"({"id":"cmpl-2","choices":[]})", "application/json");
    });
    mock.Post("/v1/responses", [&](const httplib::Request& req, httplib::Response& res) {
        const json body = json::parse(req.body);
        remember_model(body);
        if (body.value("stream", false)) {
            res.set_content("data: {\"type\":\"response.completed\"}\n\n", "text/event-stream");
            return;
        }
        res.set_content(R"({"id":"resp-1","output":[]})", "application/json");
    });
    mock.Post("/v1/chat/completions", [&](const httplib::Request& req, httplib::Response& res) {
        const json body = json::parse(req.body);
        remember_model(body);
        if (body.value("stream", false)) {
            {
                std::lock_guard<std::mutex> lock(mu);
                last_stream = body;
            }
            res.set_content(
                "data: {\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
                "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":4,\"completion_tokens\":8}}\n\n"
                "data: [DONE]\n\n",
                "text/event-stream");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            last_chat = body;
        }
        res.set_content(R"({"id":"cmpl-1","choices":[]})", "application/json");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::backends::ConfiguredServer server(lemon::backends::vllm::configured_entry(), lemon::backends::BackendContext{"error"});
    lemon::backends::ConfiguredServerTestAccess::attach(server, port, "vllm", json::object(), 16384, "user.Qwen3-test");

    check("vllm telemetry url points to /metrics",
          server.get_additional_telemetry_url() == "http://127.0.0.1:" + std::to_string(port) + "/metrics");
    const auto metrics = server.get_additional_telemetry();
    check("vllm telemetry fetches and parses prometheus metrics",
          metrics.count("llm.vllm.gpu_cache_usage_factor") &&
          metrics.at("llm.vllm.num_requests_waiting").get<double>() == 3.0 &&
          metrics.at("llm.vllm.num_requests_running").get<double>() == 1.0);

    const auto resp = server.chat_completion({
        {"model", "Qwen3-test"},
        {"messages", json::array({{{"role", "user"}, {"content", "hello"}}})},
        {"max_completion_tokens", 20000}
    });
    check("vllm buffered chat_completion fits max_tokens via /tokenize",
          !resp.contains("error") && tokenize_calls.load() == 1 &&
          last_chat.value("max_completion_tokens", 0) == 12384 &&
          last_chat.value("max_tokens", 0) == 12384);
    check("vllm buffered chat_completion forwards the served model name",
          last_chat.value("model", "") == "user.Qwen3-test");
    forwarded_models.clear();
    (void)server.completion({{"model", "Qwen3-test"}, {"prompt", "hi"}, {"max_tokens", 8}});
    (void)server.responses({{"model", "Qwen3-test"}, {"input", "hi"}});
    check("vllm completion and responses forward the served model name",
          forwarded_models == std::vector<std::string>{"user.Qwen3-test", "user.Qwen3-test"});

    std::string sse_bytes;
    httplib::DataSink sink;
    sink.write = [&](const char* data, size_t len) { sse_bytes.append(data, len); return true; };
    sink.done = [] {};
    sink.is_writable = [] { return true; };
    lemon::StreamingProxy::TelemetryData reported;
    bool got_telemetry = false;
    server.forward_streaming_request(
        "/v1/chat/completions",
        json{{"model", "Qwen3-test"},
             {"stream", true},
             {"messages", json::array({{{"role", "user"}, {"content", "hello"}}})},
             {"max_tokens", 20000}}.dump(),
        sink, true, 10,
        [&](const lemon::StreamingProxy::TelemetryData& t) {
            got_telemetry = true;
            reported = t;
        });
    check("vllm streaming injects include_usage, fits max_tokens, and computes fallback tps",
          got_telemetry && reported.output_tokens == 8 && reported.tokens_per_second > 0.0 &&
          last_stream.contains("stream_options") &&
          last_stream["stream_options"].value("include_usage", false) &&
          last_stream.value("max_tokens", 0) == 12384 &&
          last_stream.value("model", "") == "user.Qwen3-test");

    forwarded_models.clear();
    std::string raw_bytes;
    httplib::DataSink raw_sink;
    raw_sink.write = [&](const char* data, size_t len) { raw_bytes.append(data, len); return true; };
    raw_sink.done = [] {};
    raw_sink.is_writable = [] { return true; };
    server.forward_streaming_request("/v1/responses",
        json{{"model", "Qwen3-test"}, {"stream", true}, {"input", "hi"}}.dump(), raw_sink, true, 10);
    server.forward_streaming_request("/v1/chat/completions",
        json{{"model", "Qwen3-test"}, {"messages", json::array({{{"role", "user"}, {"content", "hi"}}})}}.dump(),
        raw_sink, false, 10);
    check("vllm streaming responses and non-SSE requests forward the served model name",
          forwarded_models == std::vector<std::string>{"user.Qwen3-test", "user.Qwen3-test"});

    mock.stop();
    th.join();
}

void test_sdcpp() {
    const auto* spec = lemon::backends::sdcpp::spec();
    const auto& desc = lemon::backends::sdcpp::configured_entry()->descriptor;
    check("sd-cpp descriptor metadata matches",
          desc.recipe == "sd-cpp" && desc.config_section == "sdcpp" &&
          desc.rocm_channels == std::vector<std::string>{"stable"} &&
          lemon::backends::sdcpp::capabilities() == (lemon::CAP_IMAGE | lemon::CAP_UPSCALE));
    bool soft_cap_hidden = false;
    for (const auto& opt : desc.options) {
        if (opt.name == "soft_pixel_cap") soft_cap_hidden = !opt.user_configurable;
    }
    check("sd-cpp soft_pixel_cap is not user_configurable", soft_cap_hidden);

#ifdef __linux__
    const auto vk = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "vulkan", "", "master-672-1f9ee88",
        lemon::backends::native_platform()));
    check("sd-cpp install strips middle build digits",
          vk.repo == "lemonade-sdk/stable-diffusion.cpp" &&
          vk.filename == "sd-master-1f9ee88-bin-Linux-Ubuntu-24.04-x86_64-vulkan.zip");
#endif

    httplib::Server mock;
    std::mutex mu;
    json last_gen;
    std::string last_edit_prompt;
    mock.Post("/v1/images/generations", [&](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mu);
            last_gen = json::parse(req.body);
        }
        res.set_content(R"({"created":1,"data":[{"b64_json":"AAAA"}]})", "application/json");
    });
    mock.Post("/v1/images/edits", [&](const httplib::Request& req, httplib::Response& res) {
        if (req.form.has_field("prompt")) {
            std::lock_guard<std::mutex> lock(mu);
            last_edit_prompt = req.form.get_field("prompt");
        }
        res.set_content(R"({"created":1,"data":[{"b64_json":"BBBB"}]})", "application/json");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::backends::ConfiguredServer server(lemon::backends::sdcpp::configured_entry(), lemon::backends::BackendContext{"error"});
    lemon::backends::ConfiguredServerTestAccess::attach(
        server, port, "sd-cpp", {{"steps", 12}, {"cfg_scale", 5.5}, {"flow_shift", 3.0}});

    const auto gen = server.image_generations({{"prompt", "a sunset"}, {"size", "640x480"}});
    check("sd-cpp image_generations embeds extra_args and preserves size",
          !gen.contains("error") && last_gen.value("size", "") == "640x480" &&
          last_gen.value("prompt", "").find("<sd_cpp_extra_args>") != std::string::npos &&
          last_gen.value("prompt", "").find("\"sample_steps\":12") != std::string::npos &&
          last_gen.value("prompt", "").find("\"flow_shift\":3.0") != std::string::npos);

    const auto var = server.image_variations({{"image_bytes", "PNG"}, {"image_filename", "in.png"}});
    check("sd-cpp image_variations sends synthetic prompt without flow_shift",
          !var.contains("error") &&
          last_edit_prompt.rfind("variation <sd_cpp_extra_args>", 0) == 0 &&
          last_edit_prompt.find("flow_shift") == std::string::npos);

    const auto unsup = server.chat_completion({});
    check("sd-cpp unsupported chat omits code",
          unsup.contains("error") && !unsup["error"].contains("code") &&
          unsup["error"].value("message", "") == "Chat completion not supported by sd-cpp (image generation model)");

    mock.stop();
    th.join();
}

void test_thenoise() {
    const auto* spec = lemon::backends::thenoise::spec();
    const auto& desc = lemon::backends::thenoise::configured_entry()->descriptor;
    check("thenoise descriptor metadata matches",
          desc.recipe == "thenoise" &&
          spec->supports_split_archive &&
          desc.bin_variants == std::vector<std::string>{"rocm", "cuda"} &&
          lemon::backends::thenoise::capabilities() == (lemon::CAP_IMAGE | lemon::CAP_UPSCALE | lemon::CAP_MODEL_3D));
    bool bad_backend = false;
    try {
        (void)spec->install_params_fn(lemon::backends::configured_install_context(
            *spec, "vulkan", "", "v1.0", lemon::backends::native_platform()));
    }
    catch (const std::runtime_error& e) {
        bad_backend = std::string(e.what()) == "TheNoise backend 'vulkan' is not supported. Supported: rocm, cuda";
    }
    check("thenoise rejects unsupported backend", bad_backend);
    for (const char* os : {"linux", "windows"}) {
        auto platform = lemon::backends::native_platform();
        platform.os = os;
        platform.machine_arch = "x86_64";
        const auto cuda = spec->install_params_fn(lemon::backends::configured_install_context(
            *spec, "cuda", "", "test-tag", platform));
        check(std::string("thenoise cuda installs the shared release asset on ").append(os).c_str(),
              cuda.repo == "lemonade-sdk/thenoise" &&
              cuda.filename == (std::string(os) == "windows" ? "test-tag-cuda-win-x64.zip" : "test-tag-cuda-x64.tar.gz"));
    }
    {
        auto platform = lemon::backends::native_platform();
        platform.os = "macos";
        platform.machine_arch = "aarch64";
        bool refused = false;
        try {
            (void)spec->install_params_fn(lemon::backends::configured_install_context(
                *spec, "cuda", "", "test-tag", platform));
        } catch (const std::runtime_error& e) {
            refused = std::string(e.what()) == "TheNoise CUDA is supported on Linux and Windows x86_64 only";
        }
        check("thenoise cuda is refused outside Linux and Windows x86_64", refused);
    }

    httplib::Server mock;
    mock.Post("/jobs/text2image", [](const httplib::Request&, httplib::Response& res) {
        res.status = 202;
        res.set_content(R"({"id":"img_1","status":"queued"})", "application/json");
    });
    mock.Get("/jobs/img_1", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(R"({"status":"completed"})", "application/json");
    });
    const std::string png_bytes = std::string("\x89PNG\r\n\x1a\n", 8) + "IMGDATA";
    mock.Get("/jobs/img_1/content", [&](const httplib::Request&, httplib::Response& res) {
        res.set_content(png_bytes, "image/png");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::backends::ConfiguredServer server(lemon::backends::thenoise::configured_entry(), lemon::backends::BackendContext{"error"});
    lemon::backends::ConfiguredServerTestAccess::attach(server, port, "thenoise");

    const auto img = server.image_generations({{"prompt", "a mountain"}});
    check("thenoise image_generations runs /jobs/text2image and returns base64 image",
          !img.contains("error") && img.contains("data") && img["data"].size() == 1 &&
          img["data"][0].value("b64_json", "") == lemon::utils::JsonUtils::base64_encode(png_bytes));

    const auto var = server.image_variations({});
    check("thenoise image_variations returns unsupported without code",
          var.contains("error") && !var["error"].contains("code") &&
          var["error"].value("message", "") == "Image variations not supported by thenoise");

    mock.stop();
    th.join();
}

}

int main() {
    test_vllm();
    test_sdcpp();
    test_thenoise();
    return g_failures == 0 ? 0 : 1;
}
