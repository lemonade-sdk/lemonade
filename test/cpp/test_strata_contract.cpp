#include "configured_fixture.h"
#include "configured_vllm_sdcpp_thenoise_runtime_internal.h"
#include "lemon/backend_manager.h"
#include "lemon/backends/configured/backend_spec_utils.h"
#include "lemon/backends/strata/strata_runtime.h"
#include "lemon/backends/strata/strata_server.h"
#include "lemon/error_types.h"
#include "lemon/models/store_builder.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using thinksound_oracle::check;
using thinksound_oracle::checks;
using thinksound_oracle::failures;

namespace {

void set_strata_api_key(const char* value) {
#ifdef _WIN32
    _putenv_s("STRATA_API_KEY", value ? value : "");
#else
    if (value) setenv("STRATA_API_KEY", value, 1);
    else unsetenv("STRATA_API_KEY");
#endif
}

template <class Call>
std::string invalid_argument(Call call) {
    try {
        call();
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return "";
}

}  // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    namespace backends = lemon::backends;
    namespace strata = lemon::backends::strata;
    using lemon::json;
    if (argc == 5 && std::string(argv[1]) == "--strata-path-probe") {
        return fs::path(argv[2]).is_absolute() && fs::path(argv[3]).is_absolute() &&
                       fs::path(argv[4]).is_absolute()
                   ? 0
                   : 1;
    }

    const auto entry = strata::configured_entry();
    thinksound_oracle::descriptor(entry->descriptor, thinksound_oracle::registered_descriptor("strata"));
    const auto& options = entry->definition->records.at("metadata").at("options");
    check(options.at(1).at("name") == "strata_parallel" && options.at(1).at("minimum") == 1 &&
              options.at(1).at("maximum") == 8,
          "strata_parallel declares the 1-8 slot range");
    check(entry->definition->records.at("launch").at("profile") == "strata",
          "The definition selects the compiled Strata launch profile");
    check(strata::ops() == entry->ops.get() && strata::spec() == &entry->spec &&
              backends::ops_for("strata") == strata::ops() && backends::spec_for("strata") == strata::spec(),
          "The registry serves the configured entry's spec and ops");
    check(strata::spec()->recipe == "strata" && strata::spec()->binary == "strata" &&
              strata::spec()->effective_pin_recipe() == "strata",
          "Strata installs and pins under its own recipe");
    check(static_cast<bool>(strata::spec()->install_params_fn) &&
              static_cast<bool>(strata::spec()->additional_assets_fn) &&
              static_cast<bool>(strata::spec()->asset_hash_fn),
          "The install spec carries the engine asset, control bundle and release hash functions");

    const fs::path temp_install = fs::temp_directory_path() /
        ("lemonade-strata-contract-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
#ifdef _WIN32
    const fs::path binary_name = "strata.exe";
#else
    const fs::path binary_name = "strata";
#endif
    const fs::path engine_binary = temp_install / binary_name;
    const fs::path control_binary = temp_install / "control" / "bin" / binary_name;
    fs::create_directories(control_binary.parent_path());
    std::ofstream(engine_binary).put('\n');
    std::ofstream(control_binary).put('\n');
    const auto selected_binary = strata::launch_paths(temp_install, control_binary, temp_install).executable;
    check(selected_binary == fs::absolute(engine_binary),
          "The Strata engine binary takes precedence over the control CLI");
    fs::remove_all(temp_install);

    const fs::path cwd = fs::current_path();
    const auto paths = strata::launch_paths(
        fs::path(".") / "bin" / "strata" / "rocm",
        fs::relative(fs::absolute(fs::path(argv[0])), cwd), ".");
    const int probe = lemon::utils::ProcessManager::run_process_with_output(
        lemon::utils::path_to_utf8(paths.executable),
        {"--strata-path-probe", lemon::utils::path_to_utf8(paths.control),
         lemon::utils::path_to_utf8(paths.python), lemon::utils::path_to_utf8(paths.cache)},
        [](const std::string&) { return true; },
        lemon::utils::path_to_utf8(fs::temp_directory_path()), 10);
    check(probe == 0 &&
              paths.control.lexically_normal() == (cwd / "bin" / "strata" / "rocm" / "control") &&
              fs::equivalent(paths.cache, cwd),
          "Relative Strata paths remain valid when the child changes directory");

    const fs::path config = cwd / "runtime" / "config.json";
    const std::vector<std::string> expected_args = {
        "-E", "-s", lemon::utils::path_to_utf8(paths.control / "serve" / "server.py"),
        "--engine", "strata", "--config", lemon::utils::path_to_utf8(config),
        "--host", "127.0.0.1", "--port", "8123", "--api-key", "none", "--offline"};
    set_strata_api_key(nullptr);
    const auto keyless = strata::server_command(paths, config, 8123);
    check(keyless.program == lemon::utils::path_to_utf8(paths.python) && keyless.port == 8123 &&
              keyless.args == expected_args && keyless.env.empty() && keyless.ready_endpoint == "/health",
          "The bundled server runs keyless on loopback with the generated config");
    set_strata_api_key("secret");
    check(strata::server_command(paths, config, 8123).env.empty(),
          "A non-empty STRATA_API_KEY loses to --api-key none without a child override");
    set_strata_api_key(" \t ");
    const auto blank = strata::server_command(paths, config, 8123);
    check(blank.env == std::vector<std::pair<std::string, std::string>>{{"STRATA_API_KEY", "none"}} &&
              blank.args == expected_args,
          "A whitespace-only STRATA_API_KEY is replaced for the child only");
    set_strata_api_key(nullptr);

#if defined(_WIN32) || (defined(__linux__) && defined(__aarch64__))
    const std::string unsupported_backend = "sycl";
#elif defined(__APPLE__)
    const std::string unsupported_backend = "cuda";
#else
    const std::string unsupported_backend = "metal";
#endif
    const auto install = strata::ops()->check_install(unsupported_backend, true);
    const auto state = strata::ops()->classify_unavailable(unsupported_backend, install.error, "install");
    check(!install.installed && state && state->state == "unsupported" && !state->message.empty(),
          "Unsupported Strata platforms remain unavailable even with a binary on disk");
    const std::string unsupported_error = "Strata " + unsupported_backend + " is not supported on this platform";
    check(invalid_argument([&] {
              backends::configured_install_params_for_version(*strata::spec(), unsupported_backend, "v0.2.13");
          }) == unsupported_error,
          "Installing an unsupported Strata backend fails before any release metadata fetch");
    const json release_assets = {
        {"strata-engine-9.8.7-windows-x86_64-hip-rx9070.tar.gz", "sha256:" + std::string(64, 'a')}};
    check(strata::engine_asset("windows-x86_64", "rocm",
                               strata::ops()->device_family("gfx120X", "AMD Radeon RX 9070 XT"),
                               release_assets) ==
              "strata-engine-9.8.7-windows-x86_64-hip-rx9070.tar.gz",
          "Windows name detection selects the qualified RDNA4 archive");
    check(strata::ops()->device_family("gfx110X", "AMD Radeon RX 7600") == "gfx1102" &&
              strata::ops()->device_family("gfx110X", "AMD Radeon RX 7900 XTX") == "gfx1100" &&
              strata::ops()->device_family("gfx110X", "AMD Radeon RX 7800 XT") == "gfx1101" &&
              strata::ops()->device_family("gfx120X", "AMD Radeon RX 9060 XT") == "gfx1200" &&
              strata::ops()->device_family("gfx1151", "AMD Radeon 8060S") == "gfx1151",
          "Strata resolves RDNA3 and RDNA4 family names to exact architectures");
    const json rdna2_assets = {
        {"strata-engine-9.8.7-linux-x86_64-hip-rx6000.tar.gz", "sha256:" + std::string(64, 'a')},
        {"strata-engine-9.8.7-windows-x86_64-hip-rdna2.tar.gz", "sha256:" + std::string(64, 'a')}};
    for (const std::string arch : {"gfx1030", "gfx1031"}) {
        check(lemon::SystemInfo::backend_supports_arch("strata", "rocm", arch),
              "Strata advertises supported RDNA2 architectures");
        check(strata::engine_asset("linux-x86_64", "rocm", arch, rdna2_assets) ==
                  "strata-engine-9.8.7-linux-x86_64-hip-rx6000.tar.gz",
              "Linux RDNA2 architectures select the RX 6000 archive");
        check(strata::engine_asset("windows-x86_64", "rocm", arch, rdna2_assets) ==
                  "strata-engine-9.8.7-windows-x86_64-hip-rdna2.tar.gz",
              "Windows RDNA2 architectures select the RDNA2 archive");
    }
    json cuda_assets = json::object();
    for (const std::string filename : {
            "strata-engine-9.8.7-windows-x86_64-cuda-cuda12.tar.gz",
            "strata-engine-9.8.7-windows-x86_64-cuda-cuda13.tar.gz",
            "strata-engine-9.8.7-linux-x86_64-cuda-cuda12.tar.gz",
            "strata-engine-9.8.7-linux-x86_64-cuda-cuda13.tar.gz",
            "strata-engine-9.8.7-linux-aarch64-cuda-cuda13.tar.gz"}) {
        cuda_assets[filename] = "sha256:" + std::string(64, 'a');
    }
    for (const std::string target : {"windows-x86_64", "linux-x86_64"}) {
        for (const std::string arch : {"sm_75", "sm_86", "sm_89"}) {
            check(strata::engine_asset(target, "cuda", arch, cuda_assets) ==
                      "strata-engine-9.8.7-" + target + "-cuda-cuda12.tar.gz",
                  "RTX 20/30/40 select CUDA 12 on x86-64");
        }
        check(strata::engine_asset(target, "cuda", "sm_120", cuda_assets) ==
                  "strata-engine-9.8.7-" + target + "-cuda-cuda13.tar.gz",
              "Blackwell retains CUDA 13 on x86-64");
    }
    check(strata::engine_asset("linux-aarch64", "cuda", "sm_121", cuda_assets) ==
              "strata-engine-9.8.7-linux-aarch64-cuda-cuda13.tar.gz",
          "ARM64 GB10 retains its CUDA 13 bundle");
#if (defined(_WIN32) && defined(_M_X64)) || \
    (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))) || \
    (defined(__APPLE__) && defined(__aarch64__))
    {
#if defined(__APPLE__)
        const std::string supported_backend = "metal";
#else
        const std::string supported_backend = "cuda";
#endif
        const auto params = strata::install_params(supported_backend, "nonexistent-offline-tag");
        check(params.repo == "Niko1221/Strata" &&
              params.filename.rfind("strata-engine-*-", 0) == 0 &&
              params.filename.size() > 7 &&
              params.filename.compare(params.filename.size() - 7, 7, ".tar.gz") == 0,
              "Strata install_params resolves locally without fetching release manifests");

        lemon::BackendManager manager;
        const auto enrichment = manager.get_backend_enrichment("strata", supported_backend);
        check(enrichment.download_filename.empty() &&
              manager.get_download_filename("strata", supported_backend).empty() &&
              !enrichment.version.empty() &&
              enrichment.release_url.rfind("https://github.com/Niko1221/Strata/releases/tag/", 0) == 0,
              "Strata backend enrichment omits wildcard download_filename while keeping release_url and version");

        auto* previous_config = lemon::RuntimeConfig::global();
        lemon::RuntimeConfig offline_config({{"offline", true}, {"no_fetch_executables", false}});
        lemon::RuntimeConfig::set_global(&offline_config);
        bool offline_rejected = false;
        try {
            strata::spec()->resolve_asset_fn(supported_backend, "nonexistent-offline-tag", params.filename);
        } catch (const lemon::NetworkException&) {
            offline_rejected = true;
        }
        lemon::RuntimeConfig::set_global(previous_config);
        check(offline_rejected, "Strata resolve_asset_fn rejects metadata fetch in offline mode");
    }
#endif
    check(!invalid_argument([&] { strata::engine_asset("windows-x86_64", "cuda", "", release_assets); }).empty(),
          "Missing Strata release assets fail explicitly");
    auto ambiguous_assets = release_assets;
    ambiguous_assets["strata-engine-9.8.8-windows-x86_64-hip-rx9070.tar.gz"] = "sha256:" + std::string(64, 'b');
    check(!invalid_argument([&] {
              strata::engine_asset("windows-x86_64", "rocm", "gfx1201", ambiguous_assets);
          }).empty(),
          "Ambiguous Strata release assets fail explicitly");
    const std::string flash_checkpoint =
        "ISTA-DASLab/Qwen3.8-Flash-Next-GSQ-RCO-GGUF:Q2_0/"
        "Qwen3.8-Flash-Next-GSQ-RCO-Q2_0-00001-of-00002.gguf";
    check(strata::checkpoint_selection(flash_checkpoint).at("family") == "qwen",
          "Flash-Next uses the Qwen engine catalog");
    check(!strata::ops()->validate_registration_checkpoint(flash_checkpoint).empty(),
          "Sharded registrations require the complete catalog entry");
    check(strata::ops()->validate_registration_checkpoint("someone/unknown-GGUF:Q4_0") ==
              "Strata requires a GGUF or ready-made pack from its supported model catalog",
          "Registrations outside the Strata catalog are refused");
    lemon::ModelInfo flash;
    flash.checkpoints["main"] = flash_checkpoint;
    const json discrete_gpu = {
        {"available", true}, {"integrated", false}, {"vram_gb", 24.0}, {"virtual_mem_gb", 96.0}};
    const json apu = {
        {"available", true}, {"integrated", true}, {"vram_gb", 8.0}, {"virtual_mem_gb", 120.0}};
    const json discrete_devices = {{"amd_gpu", json::array({discrete_gpu})}};
    const double discrete_pool = strata::streaming_memory_pool_gb(discrete_devices, {"rocm"}, 128.0, false);
    check(discrete_pool == 24.0 &&
              lemon::models::streaming_model_exceeds_pool(
                  lemon::models::streaming_working_set_gb(0.0, 118.0), discrete_pool),
          "A 24 GB discrete GPU cannot fit a 118 GB resident model using host RAM");
    check(strata::streaming_memory_pool_gb(discrete_devices, {"rocm"}, 128.0, true) == 120.0,
          "Discrete GPUs preserve the caller's GTT opt-in pool");
    const double apu_pool = strata::streaming_memory_pool_gb(
        {{"amd_gpu", json::array({apu})}}, {"rocm"}, 128.0, false);
    check(apu_pool == 128.0 && !lemon::models::streaming_model_exceeds_pool(118.0, apu_pool),
          "Integrated GPUs retain system RAM without architecture identifiers");
    check(strata::streaming_memory_pool_gb(
              {{"amd_gpu", json::array({apu, discrete_gpu})}}, {"rocm"}, 128.0, false) == 24.0 &&
              strata::streaming_memory_pool_gb(
                  {{"amd_gpu", json::array({discrete_gpu, apu})}}, {"rocm"}, 128.0, false) == 24.0,
          "Hybrid hosts prefer discrete GPUs regardless of detection order");
    check(strata::streaming_memory_pool_gb(
              {{"amd_gpu", json::array({{{"available", false}, {"integrated", true}}})}},
              {"rocm"}, 128.0, false) == 0.0 &&
              strata::streaming_memory_pool_gb(
                  {{"amd_gpu", json::array({{{"available", true}, {"vram_gb", 24.0}}})}},
                  {"rocm"}, 128.0, false) == 24.0,
          "Unavailable or unidentified integrated GPUs do not expose host RAM");
    const json hybrid_devices = {
        {"amd_gpu", json::array({apu})},
        {"nvidia_gpu", json::array({discrete_gpu})}};
    check(strata::streaming_memory_pool_gb(hybrid_devices, {"cuda"}, 128.0, false) == 24.0,
          "CUDA-only models use NVIDIA VRAM rather than an incompatible AMD APU pool");
    check(strata::streaming_memory_pool_gb(hybrid_devices, {"cuda", "rocm"}, 128.0, false) == 24.0,
          "Compatible discrete GPUs take precedence over integrated GPUs");
    check(strata::streaming_memory_pool_gb(
              {{"amd_gpu", json::array({apu})}}, {"cuda"}, 128.0, false) == 0.0,
          "Excluded ROCm backends cannot expose APU system RAM");
    check(strata::streaming_memory_pool_gb(
              {{"metal", {{"available", true}}}}, {"metal"}, 128.0, false) == 128.0,
          "Apple Silicon retains its unified system RAM pool");
    check(strata::ops()->checkpoint_revision(flash, "main").size() == 40 &&
              strata::ops()->checkpoint_revision(flash, "shard_2") ==
                  strata::ops()->checkpoint_revision(flash, "main"),
          "Strata downloads retain the upstream model revision");
    try {
        strata::validate_options(8192, "--mtp=0 --chunk 512 --no-graph", 4, true);
        check(true, "GGUF options accept disabled MTP and parallel slots");
    } catch (const std::invalid_argument&) {
        check(false, "GGUF options accept disabled MTP and parallel slots");
    }
    try {
        strata::validate_options(262144, "--mtp custom-pack", 1, false);
        check(true, "Ready-pack options accept a custom MTP pack");
    } catch (const std::invalid_argument&) {
        check(false, "Ready-pack options accept a custom MTP pack");
    }
    check(invalid_argument([] { strata::validate_options(8192, "", 9, true); }) ==
              "Strata parallel slots must be between 1 and 8",
          "More than eight parallel slots are refused");
    check(!invalid_argument([] { strata::validate_options(8192, "--slots 2", 1, true); }).empty(),
          "Lemonade-managed serving flags are refused in strata_args");

    lemon::ModelInfo unknown;
    unknown.model_name = "unknown";
    unknown.checkpoints["main"] = "someone/unknown-GGUF:Q4_0";
    lemon::RecipeOptions recipe_options;
    const std::string log_level = "info";
    backends::runtime::ProfileLaunchRequest request{
        *entry->definition, entry->spec, *entry->ops, unknown.model_name, unknown, recipe_options, log_level,
        nullptr, nullptr, nullptr, [] { return 8123; }, [](lemon::DeviceType) {}};
    check(invalid_argument([&] { strata::prepare_launch(request, 1); }) ==
              "Unsupported Strata checkpoint: someone/unknown-GGUF:Q4_0",
          "A load outside the Strata catalog fails before installation");

    std::map<std::string, json> answers;
    std::vector<std::string> requested;
    const auto get = [&](const std::string& path) {
        requested.push_back(path);
        return answers.at(path);
    };
    answers["/slots"] = {{"error", {{"message", "down"}}}};
    check(strata::slots("/slots", get) == answers["/slots"] && requested == std::vector<std::string>{"/slots"},
          "A /slots error is returned without reading /metrics");
    answers["/slots"] = json::object();
    check(strata::slots("/slots", get).at("error").at("message").get<std::string>().find("Invalid /slots response") !=
              std::string::npos,
          "A /slots answer that is not an array is an error");
    answers["/slots"] = json::array();
    requested.clear();
    check(strata::slots("/slots", get) == json::array() && requested == std::vector<std::string>{"/slots"},
          "No slots need no telemetry");
    answers["/slots"] = json::array({{{"id", 0}}});
    answers["/metrics"] = {{"uptime", 1}};
    check(strata::slots("/slots", get).at("error").at("message").get<std::string>().find(
              "Invalid /metrics live telemetry") != std::string::npos,
          "Metrics without live telemetry are an error");
    answers["/metrics"] = {{"live", {{"state", "reading"}, {"generated", 3}, {"prefill_tok_s_mean", 512.5}}}};
    const auto single = strata::slots("/slots", get);
    check(single.is_array() && single.size() == 1 && single[0].at("state") == "reading" &&
              single[0].at("is_processing") == true && single[0].at("n_decoded") == 3 &&
              single[0].at("timings").at("prompt_per_second") == 512.5,
          "A single slot reads the live telemetry directly");
    answers["/slots"] = json::array({{{"id", 0}}, {{"id", 1}}});
    answers["/metrics"] = {{"live", {{"slots", json::array({
        {{"slot", 1}, {"state", "generating"}, {"generated", 7}, {"prefill_tok_s_mean", 99.0}},
        {{"slot", 0}, {"state", "idle"}, {"generated", 2}}})}}}};
    const auto parallel = strata::slots("/slots", get);
    check(parallel.is_array() && parallel.size() == 2 && parallel[0].at("state") == "idle" &&
              parallel[0].at("is_processing") == false && !parallel[0].contains("n_decoded") &&
              parallel[1].at("state") == "generating" && parallel[1].at("n_decoded") == 7 &&
              !parallel[1].contains("timings"),
          "Parallel slots join their own rows; prefill rate is reported only while reading");
    answers["/metrics"] = {{"live", {{"slots", json::array({{{"slot", 0}, {"state", "idle"}}})}}}};
    check(strata::slots("/slots", get).at("error").at("message").get<std::string>().find(
              "Missing /metrics slot telemetry") != std::string::npos,
          "A slot without telemetry is an error");

    std::printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
