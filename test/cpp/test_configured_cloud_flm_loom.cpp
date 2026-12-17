#include <httplib.h>
#include <lemon/backends/cloud/cloud_server.h>
#include <lemon/backends/configured/backend_spec_utils.h>
#include <lemon/backends/configured/configured_backend_ops.h>
#include <lemon/backends/configured/configured_server.h>
#include <lemon/backends/fastflowlm/fastflowlm_server.h>
#include <lemon/backends/loom/loom_server.h>
#include <lemon/cloud_provider_registry.h>
#include <lemon/models/registry_types.h>
#include <lemon/runtime_config.h>
#include <lemon/utils/json_utils.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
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
                       const ModelInfo& model_info, const json& options = json::object(),
                       const std::string& loom_served_id = "") {
        server.port_ = port;
        server.process_ = std::make_unique<AliveProcess>();
        server.model_name_ = model_info.model_name;
        server.checkpoint_ = model_info.checkpoint();
        server.model_type_ = model_info.type;
        server.recipe_options_ = RecipeOptions(recipe, options);
        server.loom_served_model_id_ = loom_served_id;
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

void test_cloud() {
    const auto entry = lemon::backends::cloud::configured_entry();
    const auto& desc = entry->descriptor;
    const auto* spec = lemon::backends::cloud::spec();
    const auto* ops = lemon::backends::cloud::ops();
    check("cloud descriptor flags",
          desc.recipe == "cloud" && desc.default_device == lemon::DEVICE_NONE &&
          desc.slot_policy == lemon::SlotPolicy::Unmetered && desc.dynamic_models);
    check("cloud spec has no install_params_fn",
          spec && spec->definition == entry->definition && !spec->install_params_fn &&
          lemon::backends::configured_external_only(*spec));
    check("cloud capabilities mask is zero", lemon::backends::cloud::capabilities() == 0u);

    lemon::ModelInfo info;
    info.model_name = "mockprov.gpt-test";
    info.recipe = "cloud";
    info.cloud_provider = "mockprov";
    info.checkpoints["main"] = "gpt-test";
    info.type = lemon::ModelType::LLM;

    check("cloud plan_download is None", ops->plan_download(info, {}) == lemon::backends::DownloadPolicy::None);
    check("cloud is_downloaded always true", ops->is_downloaded(info, {}));

    httplib::Server mock;
    std::mutex mu;
    json last_chat;
    json last_stream;
    std::string last_auth;
    mock.Post("/v1/chat/completions", [&](const httplib::Request& req, httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(mu);
            last_auth = req.get_header_value("Authorization");
            if (body.value("stream", false)) last_stream = body;
            else last_chat = body;
        }
        if (body.value("stream", false)) {
            res.set_content(
                "data: {\"id\":\"c1\",\"choices\":[{\"delta\":{\"content\":\"hi\"}}]}\n\n"
                "data: {\"id\":\"c1\",\"choices\":[],\"usage\":{\"prompt_tokens\":3,\"completion_tokens\":5}}\n\n"
                "data: [DONE]\n\n",
                "text/event-stream");
            return;
        }
        res.set_content(R"({"id":"c1","choices":[{"message":{"content":"ok"}}],"usage":{"prompt_tokens":2,"completion_tokens":4}})",
                        "application/json");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::CloudProviderRegistry registry;
    lemon::CloudProviderRegistry::InstallOptions opts;
    opts.allow_insecure_http = true;
    registry.install("mockprov", "http://127.0.0.1:" + std::to_string(port) + "/v1", opts);
    registry.set_runtime_key("mockprov", "sk-test-key");

    lemon::backends::BackendContext ctx;
    ctx.log_level = "error";
    ctx.cloud_registry = &registry;
    auto server = lemon::backends::cloud::create(ctx);

    check("cloud not alive before load", !server->is_backend_alive() && server->get_backend_health_state() == "stopped");
    server->load(info.model_name, info, lemon::RecipeOptions("cloud", json::object()));
    check("cloud alive after load", server->is_backend_alive() && server->get_backend_health_state() == "ready");

    const json chat = server->chat_completion({{"model", info.model_name}, {"messages", json::array()}, {"max_completion_tokens", 16}});
    {
        std::lock_guard<std::mutex> lock(mu);
        check("cloud rewrites model and aliases max_tokens",
              last_auth == "Bearer sk-test-key" && last_chat.value("model", "") == "gpt-test" &&
              last_chat.value("max_tokens", 0) == 16 && last_chat.value("max_completion_tokens", 0) == 16 &&
              chat["choices"][0]["message"]["content"] == "ok");
    }

    std::string streamed;
    httplib::DataSink sink;
    sink.write = [&](const char* data, size_t len) { streamed.append(data, len); return true; };
    sink.done = [] {};
    sink.is_writable = [] { return true; };
    lemon::StreamingProxy::TelemetryData telem;
    server->forward_streaming_request("/v1/chat/completions",
                                      json({{"model", info.model_name}, {"messages", json::array()}, {"stream", true}}).dump(),
                                      sink, true, 0,
                                      [&](const lemon::StreamingProxy::TelemetryData& t) { telem = t; });
    {
        std::lock_guard<std::mutex> lock(mu);
        check("cloud streaming injects include_usage, captures usage, suppresses empty usage chunk",
              last_stream.value("model", "") == "gpt-test" &&
              last_stream.contains("stream_options") &&
              last_stream["stream_options"].value("include_usage", false) &&
              telem.input_tokens == 3 && telem.output_tokens == 5 &&
              streamed.find("\"content\":\"hi\"") != std::string::npos &&
              streamed.find("\"choices\":[]") == std::string::npos &&
              streamed.find("[DONE]") != std::string::npos);
    }

    const json resp = server->responses({{"model", info.model_name}});
    check("cloud responses returns unsupported error",
          resp.contains("error") && resp["error"].value("type", "") == "unsupported_operation");

    registry.clear_runtime_key("mockprov");
    const json missing_key = server->chat_completion({{"model", info.model_name}, {"messages", json::array()}});
    check("cloud missing api key returns auth error",
          missing_key.contains("error") && missing_key["error"].value("type", "") == "backend_error");

    registry.set_runtime_key("mockprov", "sk-test-key");
    registry.set_allow_insecure_http("mockprov", false);
    const json insecure = server->chat_completion({{"model", info.model_name}, {"messages", json::array()}});
    check("cloud blocks insecure http without opt-in",
          insecure.contains("error") &&
          insecure["error"].contains("details") &&
          insecure["error"]["details"].value("code", "") == "insecure_http_requires_opt_in");

    server->unload();
    check("cloud unloaded cleanly", !server->is_backend_alive() && server->get_backend_health_state() == "stopped");

    mock.stop();
    th.join();
}

void test_flm() {
    const auto entry = lemon::backends::fastflowlm::configured_entry();
    const auto& desc = entry->descriptor;
    const auto* spec = lemon::backends::fastflowlm::spec();
    const auto* ops = lemon::backends::fastflowlm::ops();
    check("flm descriptor metadata",
          desc.recipe == "flm" &&
          desc.mode_capability_requirements.size() == 1 &&
          desc.mode_capability_requirements[0].first == "classification" &&
          desc.mode_capability_requirements[0].second == std::vector<std::string>{"systemone"} &&
          desc.config_extra.value("prefer_system", true) == false);
    check("flm capabilities mask",
          lemon::backends::fastflowlm::capabilities() ==
          (lemon::CAP_EMBEDDINGS | lemon::CAP_TRANSCRIPTION | lemon::CAP_CLASSIFICATION));

    const auto sys_params = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "system", "", "v1.0.0", lemon::backends::native_platform()));
    check("flm system install params are empty", sys_params.repo.empty() && sys_params.filename.empty());

    lemon::backends::PlatformInfo win_platform;
    win_platform.os = "windows";
    win_platform.machine_arch = "x86_64";
    const auto win_params = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "npu", "", "v0.9.50", win_platform));
    check("flm npu windows install strips leading v",
          win_params.repo == "ROCm/FastFlowLM" && win_params.filename == "fastflowlm_0.9.50_windows_amd64.zip");
    {
        auto* previous = lemon::RuntimeConfig::global();
        lemon::RuntimeConfig config({{"flm", {{"runtime", "hrx"}}}});
        lemon::RuntimeConfig::set_global(&config);
        const auto hrx_params = spec->install_params_fn(lemon::backends::configured_install_context(
            *spec, "npu", "", "v0.9.50", win_platform));
        lemon::RuntimeConfig::set_global(previous);
        check("flm hrx runtime selects the HRX_ asset of the same release",
              hrx_params.repo == "ROCm/FastFlowLM" && hrx_params.filename == "HRX_fastflowlm_0.9.50_windows_amd64.zip");
    }
    check("flm spec checks the installed build and defaults to the xrt runtime",
          static_cast<bool>(spec->build_matches) && desc.config_extra.value("runtime", "") == "xrt");

    lemon::ModelInfo chat_info;
    chat_info.model_name = "Qwen3-4B-FLM";
    chat_info.recipe = "flm";
    chat_info.checkpoints["main"] = "qwen3:4b";
    chat_info.type = lemon::ModelType::LLM;
    lemon::backends::CheckpointResolveContext resolve_ctx;
    resolve_ctx.checkpoint = "qwen3:4b";
    check("flm resolve_checkpoint_path returns raw checkpoint",
          ops->resolve_checkpoint_path(chat_info, resolve_ctx) == "qwen3:4b" &&
          ops->invalidates_cache_after_download());

    httplib::Server mock;
    std::mutex mu;
    json last_chat;
    json last_embed;
    json last_systemone;
    json last_stream;
    mock.Post("/v1/chat/completions", [&](const httplib::Request& req, httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (body.value("stream", false)) last_stream = body;
            else last_chat = body;
        }
        if (body.value("stream", false)) {
            res.set_content("data: {\"choices\":[{\"delta\":{\"content\":\"flm\"}}]}\n\ndata: [DONE]\n\n",
                            "text/event-stream");
            return;
        }
        res.set_content(R"({"id":"flm-1","choices":[]})", "application/json");
    });
    mock.Post("/v1/embeddings", [&](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mu);
            last_embed = json::parse(req.body);
        }
        res.set_content(R"({"data":[]})", "application/json");
    });
    mock.Post("/v1/systemone", [&](const httplib::Request& req, httplib::Response& res) {
        {
            std::lock_guard<std::mutex> lock(mu);
            last_systemone = json::parse(req.body);
        }
        res.set_content(R"({"answers":{"label":{"type":"choice","value":"pos","probabilities":{"pos":0.9,"neg":0.1}}}})",
                        "application/json");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::backends::ConfiguredServer server(entry, lemon::backends::BackendContext{"error"});
    lemon::backends::ConfiguredServerTestAccess::attach(server, port, "flm", chat_info);

    (void)server.chat_completion({{"model", chat_info.model_name}, {"messages", json::array()}});
    (void)server.embeddings({{"model", chat_info.model_name}, {"input", "hello"}});
    {
        std::lock_guard<std::mutex> lock(mu);
        check("flm chat and embeddings rewrite model to checkpoint",
              last_chat.value("model", "") == "qwen3:4b" && last_embed.value("model", "") == "qwen3:4b");
    }

    const json srt = server.audio_transcriptions({{"response_format", "srt"}});
    check("flm rejects srt transcription format", srt.contains("error"));

    const json rejected_classify = server.classify({{"model", chat_info.model_name}});
    const auto rejected_systemone = server.systemone(nlohmann::ordered_json{{"model", chat_info.model_name}});
    check("flm rejects classify and systemone on non-classification model",
          rejected_classify.contains("error") && rejected_systemone.contains("error"));

    std::string streamed;
    httplib::DataSink sink;
    sink.write = [&](const char* data, size_t len) { streamed.append(data, len); return true; };
    sink.done = [] {};
    sink.is_writable = [] { return true; };
    server.forward_streaming_request("/v1/chat/completions",
                                     json({{"model", chat_info.model_name}, {"messages", json::array()}, {"stream", true}}).dump(),
                                     sink);
    {
        std::lock_guard<std::mutex> lock(mu);
        check("flm streaming rewrites model to checkpoint",
              last_stream.value("model", "") == "qwen3:4b" &&
              streamed.find("\"content\":\"flm\"") != std::string::npos);
    }

    lemon::ModelInfo cls_info = chat_info;
    cls_info.type = lemon::ModelType::CLASSIFICATION;
    cls_info.checkpoints["main"] = "systemone:1b";
    lemon::backends::ConfiguredServerTestAccess::attach(server, port, "flm", cls_info);

    const json cls = server.classify({{"model", cls_info.model_name}, {"input", "great"}, {"labels", json::array({"pos", "neg"})}});
    const auto sys1 = server.systemone(nlohmann::ordered_json{{"state", "hello"}, {"questions", nlohmann::ordered_json::object()}});
    {
        std::lock_guard<std::mutex> lock(mu);
        check("flm classify and systemone work on classification model",
              !cls.contains("error") && sys1.contains("answers") && !last_systemone.is_null());
    }

    mock.stop();
    th.join();
}

void test_loom() {
    const auto entry = lemon::backends::loom::configured_entry();
    const auto& desc = entry->descriptor;
    const auto* spec = lemon::backends::loom::spec();
    const auto* ops = lemon::backends::loom::ops();
    check("loom descriptor metadata",
          desc.recipe == "loom" && desc.self_manages_downloads && desc.selectable_backend &&
          desc.bin_variants == std::vector<std::string>{"hrx"} &&
          desc.config_extra.value("prefer_system", false) &&
          desc.support.size() == 2 &&
          desc.support[0].backend == "system" && desc.support[0].supported_os == std::set<std::string>{"linux", "macos"} &&
          desc.support[1].backend == "hrx" &&
          desc.support[1].supported_os == std::set<std::string>{"windows", "linux", "macos"} &&
          desc.support[1].arch_gates.empty());
    const auto parallel = std::find_if(desc.options.begin(), desc.options.end(),
                                       [](const auto& option) { return option.name == "parallel_requests"; });
    check("loom declares loom_backend and parallel_requests options",
          std::any_of(desc.options.begin(), desc.options.end(),
                      [](const auto& option) { return option.name == "loom_backend" && option.type_name == "BACKEND"; }) &&
          parallel != desc.options.end() && parallel->default_value == 0);
    check("loom capabilities mask is zero", lemon::backends::loom::capabilities() == 0u);

    lemon::backends::PlatformInfo linux_platform;
    linux_platform.os = "linux";
    linux_platform.machine_arch = "x86_64";
    const auto params = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "hrx", "", "v0.1.0", linux_platform));
    check("loom install params strip leading v and set archive_subdir",
          params.repo == "ROCm/hrx-system" &&
          params.filename == "hrx_loom-0.1.0-py3-none-manylinux_2_39_x86_64.whl" &&
          params.archive_subdir == "hrx_loom-0.1.0.data/scripts");
    const auto system_params = spec->install_params_fn(lemon::backends::configured_install_context(
        *spec, "system", "", "", linux_platform));
    check("loom system install params are empty", system_params.repo.empty() && system_params.filename.empty());

    check("loom validate_registration_checkpoint enforces plain org/repo",
          !ops->validate_registration_checkpoint("amd/model:q4").empty() &&
          ops->validate_registration_checkpoint("amd/model-loom").empty());

    httplib::Server mock;
    std::mutex mu;
    json last_chat;
    json last_stream;
    mock.Post("/v1/chat/completions", [&](const httplib::Request& req, httplib::Response& res) {
        const json body = json::parse(req.body);
        {
            std::lock_guard<std::mutex> lock(mu);
            if (body.value("stream", false)) last_stream = body;
            else last_chat = body;
        }
        if (body.value("stream", false)) {
            res.set_content(
                "data: {\"id\":\"l1\",\"model\":\"served-loom\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"hello\"}}]}\n\n"
                "data: [DONE]\n\n",
                "text/event-stream");
            return;
        }
        res.set_content(
            R"({"id":"l1","model":"served-loom","choices":[{"index":0,"message":{"role":"assistant","content":"hi"}}],"usage":{"prompt_tokens":5,"completion_tokens":7,"total_tokens":12}})",
            "application/json");
    });
    const int port = mock.bind_to_any_port("127.0.0.1");
    std::thread th([&] { mock.listen_after_bind(); });
    mock.wait_until_ready();

    lemon::ModelInfo info;
    info.model_name = "Loom-Test-Model";
    info.recipe = "loom";
    info.checkpoints["main"] = "amd/test-loom";
    info.type = lemon::ModelType::LLM;

    lemon::backends::ConfiguredServer server(entry, lemon::backends::BackendContext{"error"});
    lemon::backends::ConfiguredServerTestAccess::attach(server, port, "loom", info, json::object(), "served-loom");

    const json chat = server.chat_completion({
        {"model", info.model_name},
        {"messages", json::array({{{"role", "user"}, {"content", "/no_think\nhi"}}})},
        {"chat_template_kwargs", {{"enable_thinking", false}}},
        {"reasoning_effort", "none"}
    });
    {
        std::lock_guard<std::mutex> lock(mu);
        check("loom buffered chat normalizes request and response",
              last_chat.value("model", "") == "served-loom" &&
              !last_chat.contains("reasoning_effort") &&
              last_chat["messages"][0]["content"] == "hi" &&
              chat.value("model", "") == info.model_name &&
              chat["choices"][0]["message"]["content"] == "hi");
    }

    std::string streamed;
    httplib::DataSink sink;
    sink.write = [&](const char* data, size_t len) { streamed.append(data, len); return true; };
    sink.done = [] {};
    sink.is_writable = [] { return true; };
    server.forward_streaming_request("/v1/chat/completions",
                                     json({{"model", info.model_name},
                                           {"messages", json::array({{{"role", "user"}, {"content", "/no_think\nhi"}}})},
                                           {"chat_template_kwargs", {{"enable_thinking", false}}},
                                           {"stream", true}}).dump(),
                                     sink);
    {
        std::lock_guard<std::mutex> lock(mu);
        check("loom streaming normalizes request and forwards stream",
              last_stream.value("model", "") == "served-loom" &&
              last_stream["messages"][0]["content"] == "hi" &&
              streamed.find("\"content\":\"hello\"") != std::string::npos &&
              streamed.find("[DONE]") != std::string::npos);
    }

    mock.stop();
    th.join();
}

}

int main() {
    test_cloud();
    test_flm();
    test_loom();
    return g_failures == 0 ? 0 : 1;
}
