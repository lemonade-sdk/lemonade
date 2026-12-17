#include "configured_fixture.h"
#include "lemon/backends/acestep/acestep_server.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/configured/backend_transport.h"
#include "lemon/backends/configured/configured_server.h"
#include "lemon/backends/openmoss/openmoss_server.h"
#include "lemon/backends/whispercpp/whispercpp_server.h"
#include "lemon/models/artifact_ref.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace lemon;
using namespace lemon::backends;
using namespace thinksound_oracle;

namespace {

struct SinkCapture {
    std::string bytes;
    int done_calls = 0;
    httplib::DataSink sink;
    SinkCapture() {
        sink.write = [this](const char* data, size_t len) {
            bytes.append(data, len);
            return true;
        };
        sink.done = [this]() { ++done_calls; };
        sink.is_writable = []() { return true; };
    }
};

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& name) {
        path = std::filesystem::current_path() / ".ctest-tmp" / name;
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct AceStepMockServer {
    httplib::Server server;
    std::thread thread;
    int port = 0;
    std::mutex mu;
    std::vector<std::string> stages;
    json last_lm_body;
    json last_synth_body;
    std::string synth_status = "done";
    bool omit_audio_part = false;

    AceStepMockServer() {
        server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
            res.set_content("{\"status\":\"ok\"}", "application/json");
        });
        server.Post("/lm", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lk(mu);
            stages.push_back("lm");
            last_lm_body = json::parse(req.body);
            res.set_content("{\"id\":\"lm-1\"}", "application/json");
        });
        server.Post("/synth", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lk(mu);
            stages.push_back("synth");
            last_synth_body = json::parse(req.body);
            res.set_content("{\"id\":\"synth-1\"}", "application/json");
        });
        server.Get("/job", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lk(mu);
            const std::string id = req.get_param_value("id");
            if (req.has_param("result")) {
                if (id == "lm-1") {
                    res.set_content("{\"caption\":\"from-lm\",\"lyrics\":\"la la\"}", "application/json");
                } else if (omit_audio_part) {
                    res.set_content("--ace-batch-boundary\r\nContent-Type: application/octet-stream\r\n\r\nlatent\r\n--ace-batch-boundary--", "multipart/mixed");
                } else {
                    res.set_content("--ace-batch-boundary\r\nContent-Type: audio/wav\r\n\r\nRIFFWAVBYTES\r\n--ace-batch-boundary--", "multipart/mixed");
                }
                return;
            }
            const std::string status = (id == "synth-1") ? synth_status : "done";
            res.set_content(json{{"status", status}}.dump(), "application/json");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~AceStepMockServer() {
        server.stop();
        if (thread.joinable()) thread.join();
    }
};

struct OpenMossMockServer {
    httplib::Server server;
    std::thread thread;
    int port = 0;
    std::mutex mu;
    std::vector<std::pair<std::string, json>> requests;

    OpenMossMockServer() {
        server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
            res.set_content("{\"status\":\"ok\"}", "application/json");
        });
        server.Post("/v1/audio/speech", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lk(mu);
            const auto body = json::parse(req.body);
            requests.emplace_back("/v1/audio/speech", body);
            if (body.value("voice", "") == "warm narrator") {
                res.set_content("REFWAV", "audio/wav");
            } else {
                res.set_content("SPEECHBYTES", "audio/wav");
            }
        });
        server.Post("/sfx", [this](const httplib::Request& req, httplib::Response& res) {
            std::lock_guard<std::mutex> lk(mu);
            requests.emplace_back("/sfx", json::parse(req.body));
            res.set_content("SFXBYTES", "audio/wav");
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
    }
    ~OpenMossMockServer() {
        server.stop();
        if (thread.joinable()) thread.join();
    }
};

void check_acestep() {
    descriptor(acestep::configured_entry()->descriptor, registered_descriptor("acestep"));
    const auto* spec = acestep::spec();
    for (const auto& [os, backend, expected] : std::vector<std::tuple<std::string, std::string, std::string>>{
             {"windows", "vulkan", "acestep-vulkan-windows-x64.zip"},
             {"windows", "rocm-stable", "acestep-rocm-windows-x64.zip"},
             {"linux", "cuda", "acestep-cuda-linux-x64.tar.gz"},
             {"linux", "rocm-nightly", "acestep-rocm-linux-x64.tar.gz"}}) {
        PlatformInfo platform{os, "x86_64", ""};
        const InstallContext ctx{*spec, spec->definition, "acestep", spec->pin_recipe, backend, "", "v1", "v1", platform, InstallPhase::Asset};
        const auto params = spec->install_params_fn(ctx);
        check(params.repo == "pwilkin/acestep.cpp" && params.filename == expected, "acestep install params " + os + "/" + backend);
    }

    AceStepMockServer mock;
    EffectsFixture fixture(mock.port);
    auto server = std::make_unique<ConfiguredServer>(acestep::configured_entry(), BackendContext{"error"},
        ConfiguredServerServices{std::make_shared<FixtureLaunchServices>(fixture), fixture.effects().make_process});
    server->set_model_metadata("acestep-fixture", "fixture/repo", ModelType::AUDIO_GENERATION, DEVICE_GPU,
                               RecipeOptions("acestep", {{"acestep_backend", "vulkan"}}));
    server->load("acestep-fixture", model(), RecipeOptions("acestep", {{"acestep_backend", "vulkan"}}), false);
    check(fixture.command.program == "/bin dir/ts-server" &&
          fixture.command.args == std::vector<std::string>{"--models", u8"/model dir/雪\"trailing\\", "--host", "127.0.0.1", "--port", std::to_string(mock.port), "--keep-loaded"},
          "acestep launch argv");

    {
        SinkCapture cap;
        server->audio_generations({{"prompt", "chill beat"}, {"duration", 10}, {"steps", 8}, {"seed", 42}}, cap.sink);
        check(cap.bytes == "RIFFWAVBYTES", "acestep instrumental extracts audio part");
        check(mock.stages == std::vector<std::string>{"synth"}, "acestep instrumental skips /lm");
        check(mock.last_synth_body.value("caption", "") == "chill beat" &&
              mock.last_synth_body.value("lyrics", "") == "[Instrumental]" &&
              mock.last_synth_body.value("inference_steps", 0) == 8 &&
              mock.last_synth_body.value("output_format", "") == "wav24",
              "acestep instrumental request mapping");
    }
    {
        mock.stages.clear();
        SinkCapture cap;
        server->audio_generations({{"prompt", "rock song"}, {"lyrics", "hello world"}, {"vocal_language", "pl"}}, cap.sink);
        check(cap.bytes == "RIFFWAVBYTES", "acestep vocal extracts audio part");
        check(mock.stages == std::vector<std::string>{"lm", "synth"}, "acestep vocal runs /lm then /synth");
        check(mock.last_lm_body.value("lm_mode", "") == "generate" &&
              mock.last_lm_body.value("lyrics", "") == "hello world" &&
              mock.last_lm_body.value("vocal_language", "") == "pl",
              "acestep vocal /lm request mapping");
        check(mock.last_synth_body.value("caption", "") == "from-lm", "acestep feeds /lm output into /synth");
    }
    {
        mock.stages.clear();
        mock.synth_status = "failed";
        SinkCapture cap;
        server->audio_generations({{"prompt", "fail"}}, cap.sink);
        const auto err = json::parse(cap.bytes);
        check(err.at("error").at("type") == "backend_error" &&
              err.at("error").at("message").get<std::string>().find("failed") != std::string::npos,
              "acestep failed job writes error envelope");
        mock.synth_status = "done";
    }
    {
        mock.omit_audio_part = true;
        SinkCapture cap;
        server->audio_generations({{"prompt", "no audio"}}, cap.sink);
        const auto err = json::parse(cap.bytes);
        check(err.at("error").at("message") == "no audio part in synth result", "acestep missing multipart audio error");
        mock.omit_audio_part = false;
    }
    server->unload();
}

void check_openmoss() {
    descriptor(openmoss::configured_entry()->descriptor, registered_descriptor("openmoss"));
    const auto& programs = openmoss::configured_entry()->definition->operations;
    check(programs.size() == 3 && std::all_of(programs.begin(), programs.end(), [](const OperationProgram& program) {
              return program.timeout_seconds == 0 && transport_timeout(program.description.operation, program.timeout_seconds) == utils::HttpClient::kNoTimeout;
          }), "openmoss speech and sound generation have no total time limit");
    const auto& desc = openmoss::configured_entry()->descriptor;
    bool sample_rate_non_user = false;
    bool channels_non_user = false;
    for (const auto& opt : desc.options) {
        if (opt.name == "pcm_sample_rate") sample_rate_non_user = !opt.user_configurable;
        if (opt.name == "pcm_channels") channels_non_user = !opt.user_configurable;
    }
    check(sample_rate_non_user && channels_non_user, "openmoss pcm options preserve user_configurable=false");

    OpenMossMockServer mock;
    EffectsFixture fixture(mock.port);
    std::vector<std::vector<std::string>> spawned_args;
    std::vector<bool> alive_during_swap;
    ConfiguredServer* server_ptr = nullptr;
    auto make_proc = [&](ProcessOutput out, const std::string& cwd) -> std::unique_ptr<ServerProcess> {
        class SpyProcess : public ServerProcess {
        public:
            SpyProcess(ProcessOutput output, std::vector<std::vector<std::string>>& args_log, std::vector<bool>& alive_log, ConfiguredServer** srv)
                : ServerProcess(output), args_log_(args_log), alive_log_(alive_log), srv_(srv) {}
            std::string start(const ServerCommand& cmd) override {
                args_log_.push_back(cmd.args);
                if (*srv_ && args_log_.size() == 2) alive_log_.push_back((*srv_)->is_backend_alive());
                running_ = true;
                return "127.0.0.1";
            }
            void stop() override { running_ = false; }
            bool running() const override { return running_; }
        private:
            std::vector<std::vector<std::string>>& args_log_;
            std::vector<bool>& alive_log_;
            ConfiguredServer** srv_;
            bool running_ = false;
        };
        (void)cwd;
        return std::make_unique<SpyProcess>(out, spawned_args, alive_during_swap, &server_ptr);
    };
    class ProbeLaunchServices : public FixtureLaunchServices {
    public:
        ProbeLaunchServices(EffectsFixture& f, int p) : FixtureLaunchServices(f), probe_port_(p) {}
        int find_free_port(int) override { return probe_port_; }
    private:
        int probe_port_;
    };
    auto server = std::make_unique<ConfiguredServer>(openmoss::configured_entry(), BackendContext{"error"},
        ConfiguredServerServices{std::make_shared<ProbeLaunchServices>(fixture, mock.port), make_proc});
    server_ptr = server.get();

    RecipeOptions opts("openmoss", {{"openmoss_backend", "vulkan"}, {"pcm_sample_rate", 24000}, {"pcm_channels", 1}});
    server->set_model_metadata("openmoss-tts", "fixture/tts", ModelType::TTS, DEVICE_GPU, opts);
    const auto pcm = server->audio_format_metadata("pcm");
    check(pcm.content_type == "audio/pcm" &&
          pcm.headers == std::map<std::string, std::string>{{"X-MOSS-Sample-Rate", "24000"}, {"X-MOSS-Channels", "1"}},
          "openmoss emits positive pcm option headers");

    ModelInfo m = model();
    m.resolved_paths["voicegen"] = "/model dir/voicegen";
    server->load("openmoss-tts", m, opts, false);
    check(spawned_args.size() == 1 &&
          spawned_args[0] == std::vector<std::string>{"--model", u8"/model dir/雪\"trailing\\", "--host", "127.0.0.1", "--port", std::to_string(mock.port), "--no-webui"},
          "openmoss launch argv");

    {
        SinkCapture cap;
        server->audio_speech({{"input", "hello"}, {"voice_design_description", "warm narrator"}, {"stream_format", "audio"}}, cap.sink);
        check(cap.bytes == "SPEECHBYTES", "openmoss companion swap forwards speech");
        check(spawned_args.size() == 3 && spawned_args[1][1] == "/model dir/voicegen" && spawned_args[2][1] == u8"/model dir/雪\"trailing\\",
              "openmoss swaps to voicegen and restarts main process");
        check(alive_during_swap == std::vector<bool>{true}, "openmoss stays alive during companion swap");
        check(mock.requests.size() == 2 &&
              mock.requests[0].second.value("voice", "") == "warm narrator" &&
              mock.requests[1].second.value("reference_wav_b64", "") == utils::JsonUtils::base64_encode("REFWAV") &&
              !mock.requests[1].second.contains("voice_design_description") &&
              mock.requests[1].second.value("stream", false),
              "openmoss injects base64 reference wav, strips voice_design_description, and sets stream=true");
    }
    {
        SinkCapture cap;
        server->audio_speech({{"input", "second"}, {"voice_design_description", "warm narrator"}}, cap.sink);
        check(spawned_args.size() == 3, "openmoss caches companion swap result");
        check(mock.requests.size() == 3 &&
              mock.requests[2].second.value("reference_wav_b64", "") == utils::JsonUtils::base64_encode("REFWAV"),
              "openmoss reuses cached base64 reference wav");
    }
    {
        SinkCapture cap;
        server->audio_generations({{"prompt", "rain"}, {"duration", 5}, {"cfg", 3.5}}, cap.sink);
        check(cap.bytes == "SFXBYTES" && mock.requests.back().first == "/sfx" &&
              mock.requests.back().second.value("prompt", "") == "rain" &&
              mock.requests.back().second.value("seconds", 0) == 5 &&
              mock.requests.back().second.value("cfg_scale", 0.0) == 3.5,
              "openmoss /sfx aliases duration->seconds and cfg->cfg_scale");
    }
    server->unload();
}

void check_whispercpp() {
    descriptor(whispercpp::configured_entry()->descriptor, registered_descriptor("whispercpp"));
    const auto* spec = whispercpp::spec();
    for (const auto& [os, backend, rocm_arch, expected] : std::vector<std::tuple<std::string, std::string, std::string, std::string>>{
             {"windows", "npu", "", "whisper-v1-windows-npu-x64.zip"},
             {"windows", "cpu", "", "whisper-v1-windows-cpu-x64.zip"},
             {"linux", "cpu", "", "whisper-v1-linux-cpu-x86_64.tar.gz"},
             {"linux", "vulkan", "", "whisper-v1-linux-vulkan-x86_64.tar.gz"},
             {"macos", "metal", "", "whisper-v1-darwin-metal-arm64.tar.gz"},
             {"linux", "rocm", "gfx1151", "whisper-v1-linux-rocm-gfx1151.tar.gz"},
             {"windows", "rocm", "gfx1100", "whisper-v1-windows-rocm-gfx110X.zip"}}) {
        PlatformInfo platform{os, "x86_64", rocm_arch};
        const InstallContext ctx{*spec, spec->definition, "whispercpp", spec->pin_recipe, backend, "", "v1", "v1", platform, InstallPhase::Asset};
        const auto params = spec->install_params_fn(ctx);
        check(params.repo == "lemonade-sdk/whisper.cpp-rocm" && params.filename == expected,
              "whispercpp install params " + os + "/" + backend + "/" + rocm_arch);
    }
    {
        bool rejected = false;
        try {
            PlatformInfo platform{"linux", "x86_64", ""};
            const InstallContext ctx{*spec, spec->definition, "whispercpp", spec->pin_recipe, "npu", "", "v1", "v1", platform, InstallPhase::Asset};
            (void)spec->install_params_fn(ctx);
        } catch (const std::runtime_error& e) {
            rejected = std::string(e.what()) == "NPU whisper.cpp only supported on Windows";
        }
        check(rejected, "whispercpp npu linux error message matches exactly");
    }

    const auto* ops = whispercpp::ops();
    check(ops->acquires_lazily("npu_cache") && !ops->acquires_lazily("main"), "whispercpp npu_cache acquires lazily");
    models::CheckpointRef npu_ref;
    npu_ref.checkpoint_type = "npu_cache";
    models::CheckpointRef main_ref;
    main_ref.checkpoint_type = "main";
    check(ops->checkpoint_layout(npu_ref) != nullptr && ops->checkpoint_layout(main_ref) == nullptr,
          "whispercpp npu_cache uses sibling layout");

    {
        TempDir dir("whisper-bin");
        { std::ofstream(dir.path / "b-model.bin") << "b"; }
        { std::ofstream(dir.path / "a-model.bin") << "a"; }
        CheckpointResolveContext ctx;
        ctx.model_cache_path = dir.path.string();
        ctx.type = "main";
        const auto resolved = ops->resolve_checkpoint_path(model(), ctx);
        check(std::filesystem::path(resolved).filename() == "a-model.bin", "whispercpp resolves sorted first .bin");
        const auto imported = ops->find_imported_checkpoint(dir.path.string());
        check(imported.find(".bin") != std::string::npos, "whispercpp finds imported .bin");
    }

    HttpFixture http;
    for (const auto& [backend, expected_device] : std::vector<std::pair<std::string, DeviceType>>{
             {"npu", DEVICE_NPU}, {"vulkan", DEVICE_GPU}, {"metal", DEVICE_GPU}, {"cpu", DEVICE_CPU}, {"rocm", DEVICE_GPU}}) {
        EffectsFixture fixture(http.port);
        auto effects = fixture.effects();
        effects.inherited_posix_loader = [&fixture] { return fixture.inherited; };
        auto server = std::make_unique<ConfiguredServer>(whispercpp::configured_entry(), BackendContext{"error"},
            ConfiguredServerServices{std::make_shared<EffectLaunchServices>(effects), effects.make_process});
        server->load("whisper-fixture", model(), RecipeOptions("whispercpp", {{"whispercpp_backend", backend}, {"whispercpp_args", "--convert"}}), false);
        check(server->get_device_type() == expected_device, "whispercpp device_by_backend " + backend);
        check(fixture.command.args == std::vector<std::string>{"-m", u8"/model dir/雪\"trailing\\", "--port", std::to_string(http.port), "--convert"},
              "whispercpp launch argv with custom args");
#ifndef _WIN32
        if (backend == "rocm") {
            check(fixture.command.env == std::vector<std::pair<std::string, std::string>>{{"LD_LIBRARY_PATH", "/runtime/core:/runtime/libs:/bin dir:old"}},
                  "whispercpp rocm posix_rocm_loader_path prepends TheRock before exe dir");
        } else {
            check(fixture.command.env == std::vector<std::pair<std::string, std::string>>{{"LD_LIBRARY_PATH", "/bin dir:old"}},
                  "whispercpp non-rocm posix_rocm_loader_path uses exe dir and inherited");
        }
#endif
        server->unload();
    }
    for (const auto& [backend, args, expected_device] : std::vector<std::tuple<std::string, std::string, DeviceType>>{
             {"vulkan", "-ng", DEVICE_CPU}, {"rocm", "--no-gpu", DEVICE_CPU}, {"metal", "--convert -ng", DEVICE_CPU},
             {"rocm", "--no-gpu-offload", DEVICE_GPU}, {"rocm", "\"-ng x\"", DEVICE_GPU}, {"npu", "--no-gpu", DEVICE_NPU}, {"cpu", "-ng", DEVICE_CPU}}) {
        EffectsFixture fixture(http.port);
        auto effects = fixture.effects();
        effects.inherited_posix_loader = [&fixture] { return fixture.inherited; };
        auto server = std::make_unique<ConfiguredServer>(whispercpp::configured_entry(), BackendContext{"error"},
            ConfiguredServerServices{std::make_shared<EffectLaunchServices>(effects), effects.make_process});
        server->load("whisper-fixture", model(), RecipeOptions("whispercpp", {{"whispercpp_backend", backend}, {"whispercpp_args", args}}), false);
        check(server->get_device_type() == expected_device, "whispercpp no-GPU custom arguments select the device: " + backend + " " + args);
        server->unload();
    }
}

void check_companion_checkpoints() {
    TempDir root("companions");
    const auto main_dir = root.path / "main" / "snapshots" / "a";
    const auto other_dir = root.path / "other" / "snapshots" / "b";
    std::filesystem::create_directories(main_dir);
    std::filesystem::create_directories(other_dir);
    std::ofstream(other_dir / "extra.gguf").put('x');
    for (const std::string recipe : {"acestep", "thinksound", "openmoss", "whispercpp"}) {
        const std::string role = descriptor_for(recipe)->optional_checkpoints.front();
        ModelInfo info;
        info.recipe = recipe;
        info.model_name = "user.audio";
        info.checkpoints = {{"main", "org/main:main.gguf"}, {role, "org/main:extra.gguf"}};
        info.resolved_paths = {{"main", utils::path_to_utf8(main_dir)}, {role, utils::path_to_utf8(other_dir / "extra.gguf")}};
        const bool scans = recipe == "acestep" || recipe == "thinksound";
        const std::string expected = scans ? "model 'user.audio' checkpoint '" + role + "' must be in the model directory scanned by " + recipe +
            " (" + utils::path_to_utf8(main_dir) + "). Select a colocated companion." : "";
        check(ops_for(recipe)->validate_load(info) == expected, recipe + (scans ? ": refuses a companion outside the scanned directory" : ": companions are not placement-checked"));
    }
}

}  // namespace

int main() {
    try {
        check_acestep();
        check_openmoss();
        check_whispercpp();
        check_companion_checkpoints();
    } catch (const DefinitionValidationError& e) {
        for (const auto& d : e.diagnostics) {
            std::printf("  DIAG %s %s: %s\n", d.code.c_str(), d.pointer.c_str(), d.message.c_str());
        }
        check(false, std::string("unexpected DefinitionValidationError: ") + e.what());
    } catch (const std::exception& e) {
        check(false, std::string("unexpected exception: ") + e.what());
    }
    std::printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
