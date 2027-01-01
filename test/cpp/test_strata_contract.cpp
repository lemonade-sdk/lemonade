#include "lemon/backend_manager.h"
#include "lemon/backends/strata/strata_server.h"
#include "lemon/error_types.h"
#include "lemon/models/store_builder.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace {
int failures = 0;

void check(const char* message, bool ok) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", message);
    if (!ok) ++failures;
}

}  // namespace

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc == 5 && std::string(argv[1]) == "--strata-path-probe") {
        return fs::path(argv[2]).is_absolute() && fs::path(argv[3]).is_absolute() &&
                       fs::path(argv[4]).is_absolute()
                   ? 0
                   : 1;
    }
    namespace strata = lemon::backends::strata;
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
    check("The Strata engine binary takes precedence over the control CLI",
          selected_binary == fs::absolute(engine_binary));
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
    check("Relative Strata paths remain valid when the child changes directory",
          probe == 0 &&
          paths.control.lexically_normal() == (cwd / "bin" / "strata" / "rocm" / "control") &&
          fs::equivalent(paths.cache, cwd));
#if defined(_WIN32) || (defined(__linux__) && defined(__aarch64__))
    const std::string unsupported_backend = "sycl";
#elif defined(__APPLE__)
    const std::string unsupported_backend = "cuda";
#else
    const std::string unsupported_backend = "metal";
#endif
    const auto install = strata::ops()->check_install(unsupported_backend, true);
    const auto state = strata::ops()->classify_unavailable(unsupported_backend, install.error, "install");
    check("Unsupported Strata platforms remain unavailable even with a binary on disk",
          !install.installed && state && state->state == "unsupported" && !state->message.empty());
    const lemon::json release_assets = {
        {"strata-engine-9.8.7-windows-x86_64-hip-rx9070.tar.gz", "sha256:" + std::string(64, 'a')}};
    check("Windows name detection selects the qualified RDNA4 archive",
          strata::engine_asset("windows-x86_64", "rocm",
                              strata::ops()->device_family("gfx120X", "AMD Radeon RX 9070 XT"),
                              release_assets) ==
              "strata-engine-9.8.7-windows-x86_64-hip-rx9070.tar.gz");
    const lemon::json rdna2_assets = {
        {"strata-engine-9.8.7-linux-x86_64-hip-rx6000.tar.gz", "sha256:" + std::string(64, 'a')},
        {"strata-engine-9.8.7-windows-x86_64-hip-rdna2.tar.gz", "sha256:" + std::string(64, 'a')}};
    const bool rocm_supported = lemon::get_current_os() == "linux" ||
                                lemon::get_current_os() == "windows";
    for (const std::string arch : {"gfx1030", "gfx1031"}) {
        check("Strata advertises supported RDNA2 architectures on Linux and Windows",
              lemon::SystemInfo::backend_supports_arch("strata", "rocm", arch) == rocm_supported);
        check("Linux RDNA2 architectures select the RX 6000 archive",
              strata::engine_asset("linux-x86_64", "rocm", arch, rdna2_assets) ==
                  "strata-engine-9.8.7-linux-x86_64-hip-rx6000.tar.gz");
        check("Windows RDNA2 architectures select the RDNA2 archive",
              strata::engine_asset("windows-x86_64", "rocm", arch, rdna2_assets) ==
                  "strata-engine-9.8.7-windows-x86_64-hip-rdna2.tar.gz");
    }
    lemon::json cuda_assets = lemon::json::object();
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
            check("RTX 20/30/40 select CUDA 12 on x86-64",
                  strata::engine_asset(target, "cuda", arch, cuda_assets) ==
                      "strata-engine-9.8.7-" + target + "-cuda-cuda12.tar.gz");
        }
        check("Blackwell retains CUDA 13 on x86-64",
              strata::engine_asset(target, "cuda", "sm_120", cuda_assets) ==
                  "strata-engine-9.8.7-" + target + "-cuda-cuda13.tar.gz");
    }
    check("ARM64 GB10 retains its CUDA 13 bundle",
          strata::engine_asset("linux-aarch64", "cuda", "sm_121", cuda_assets) ==
              "strata-engine-9.8.7-linux-aarch64-cuda-cuda13.tar.gz");
#if (defined(_WIN32) && defined(_M_X64)) || \
    (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))) || \
    (defined(__APPLE__) && defined(__aarch64__))
    {
#if defined(__APPLE__)
        const std::string supported_backend = "metal";
#else
        const std::string supported_backend = "cuda";
#endif
        const auto params = lemon::backends::StrataServer::get_install_params(
            supported_backend, "nonexistent-offline-tag");
        check("Strata get_install_params resolves locally without fetching release manifests",
              params.repo == "Niko1221/Strata" &&
              params.filename.rfind("strata-engine-*-", 0) == 0 &&
              params.filename.size() > 7 &&
              params.filename.compare(params.filename.size() - 7, 7, ".tar.gz") == 0);

        lemon::BackendManager manager;
        const auto enrichment = manager.get_backend_enrichment("strata", supported_backend);
        check("Strata backend enrichment omits wildcard download_filename while keeping release_url and version",
              enrichment.download_filename.empty() &&
              manager.get_download_filename("strata", supported_backend).empty() &&
              !enrichment.version.empty() &&
              enrichment.release_url.rfind("https://github.com/Niko1221/Strata/releases/tag/", 0) == 0);

        auto* previous_config = lemon::RuntimeConfig::global();
        lemon::RuntimeConfig offline_config(
            {{"offline", true}, {"no_fetch_executables", false}});
        lemon::RuntimeConfig::set_global(&offline_config);
        bool offline_rejected = false;
        try {
            strata::spec()->resolve_asset_fn(
                supported_backend, "nonexistent-offline-tag", params.filename);
        } catch (const lemon::NetworkException&) {
            offline_rejected = true;
        }
        lemon::RuntimeConfig::set_global(previous_config);
        check("Strata resolve_asset_fn rejects metadata fetch in offline mode",
              offline_rejected);
    }
#endif
    try {
        strata::engine_asset("windows-x86_64", "cuda", "", release_assets);
        check("Missing Strata release assets fail explicitly", false);
    } catch (const std::invalid_argument&) {
        check("Missing Strata release assets fail explicitly", true);
    }
    auto ambiguous_assets = release_assets;
    ambiguous_assets["strata-engine-9.8.8-windows-x86_64-hip-rx9070.tar.gz"] = "sha256:" + std::string(64, 'b');
    try {
        strata::engine_asset("windows-x86_64", "rocm", "gfx1201", ambiguous_assets);
        check("Ambiguous Strata release assets fail explicitly", false);
    } catch (const std::invalid_argument&) {
        check("Ambiguous Strata release assets fail explicitly", true);
    }
    const std::string flash_checkpoint =
        "ISTA-DASLab/Qwen3.8-Flash-Next-GSQ-RCO-GGUF:Q2_0/"
        "Qwen3.8-Flash-Next-GSQ-RCO-Q2_0-00001-of-00002.gguf";
    check("Flash-Next uses the Qwen engine catalog",
          strata::checkpoint_selection(flash_checkpoint).at("family") == "qwen");
    check("Sharded registrations require the complete catalog entry",
          !strata::ops()->validate_registration_checkpoint(flash_checkpoint).empty());
    lemon::ModelInfo flash;
    flash.checkpoints["main"] = flash_checkpoint;
    const lemon::json discrete_gpu = {
        {"available", true}, {"integrated", false}, {"vram_gb", 24.0}, {"virtual_mem_gb", 96.0}};
    const lemon::json apu = {
        {"available", true}, {"integrated", true}, {"vram_gb", 8.0}, {"virtual_mem_gb", 120.0}};
    const lemon::json discrete_devices = {{"amd_gpu", lemon::json::array({discrete_gpu})}};
    const double discrete_pool = strata::streaming_memory_pool_gb(discrete_devices, {"rocm"}, 128.0, false);
    check("A 24 GB discrete GPU cannot fit a 118 GB resident model using host RAM",
          discrete_pool == 24.0 &&
          lemon::models::streaming_model_exceeds_pool(
              lemon::models::streaming_working_set_gb(0.0, 118.0), discrete_pool));
    check("Discrete GPUs preserve the caller's GTT opt-in pool",
          strata::streaming_memory_pool_gb(discrete_devices, {"rocm"}, 128.0, true) == 120.0);
    const double apu_pool = strata::streaming_memory_pool_gb(
        {{"amd_gpu", lemon::json::array({apu})}}, {"rocm"}, 128.0, false);
    check("Integrated GPUs retain system RAM without architecture identifiers",
          apu_pool == 128.0 && !lemon::models::streaming_model_exceeds_pool(118.0, apu_pool));
    check("Hybrid hosts prefer discrete GPUs regardless of detection order",
          strata::streaming_memory_pool_gb(
              {{"amd_gpu", lemon::json::array({apu, discrete_gpu})}}, {"rocm"}, 128.0, false) == 24.0 &&
          strata::streaming_memory_pool_gb(
              {{"amd_gpu", lemon::json::array({discrete_gpu, apu})}}, {"rocm"}, 128.0, false) == 24.0);
    check("Unavailable or unidentified integrated GPUs do not expose host RAM",
          strata::streaming_memory_pool_gb(
              {{"amd_gpu", lemon::json::array({{{"available", false}, {"integrated", true}}})}},
              {"rocm"}, 128.0, false) == 0.0 &&
          strata::streaming_memory_pool_gb(
              {{"amd_gpu", lemon::json::array({{{"available", true}, {"vram_gb", 24.0}}})}},
              {"rocm"}, 128.0, false) == 24.0);
    const lemon::json hybrid_devices = {
        {"amd_gpu", lemon::json::array({apu})},
        {"nvidia_gpu", lemon::json::array({discrete_gpu})}};
    check("CUDA-only models use NVIDIA VRAM rather than an incompatible AMD APU pool",
          strata::streaming_memory_pool_gb(hybrid_devices, {"cuda"}, 128.0, false) == 24.0);
    check("Compatible discrete GPUs take precedence over integrated GPUs",
          strata::streaming_memory_pool_gb(hybrid_devices, {"cuda", "rocm"}, 128.0, false) == 24.0);
    check("Excluded ROCm backends cannot expose APU system RAM",
          strata::streaming_memory_pool_gb(
              {{"amd_gpu", lemon::json::array({apu})}}, {"cuda"}, 128.0, false) == 0.0);
    check("Apple Silicon retains its unified system RAM pool",
          strata::streaming_memory_pool_gb(
              {{"metal", {{"available", true}}}}, {"metal"}, 128.0, false) == 128.0);
    check("Strata downloads retain the upstream model revision",
          strata::ops()->checkpoint_revision(flash, "main").size() == 40 &&
          strata::ops()->checkpoint_revision(flash, "shard_2") ==
              strata::ops()->checkpoint_revision(flash, "main"));
    try {
        strata::validate_options(8192, "--mtp=0 --chunk 512 --no-graph", 4, true);
        check("GGUF options accept disabled MTP and parallel slots", true);
    } catch (const std::invalid_argument&) {
        check("GGUF options accept disabled MTP and parallel slots", false);
    }
    try {
        strata::validate_options(262144, "--mtp custom-pack", 1, false);
        check("Ready-pack options accept a custom MTP pack", true);
    } catch (const std::invalid_argument&) {
        check("Ready-pack options accept a custom MTP pack", false);
    }
    return failures ? 1 : 0;
}
