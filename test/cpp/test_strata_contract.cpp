#include "lemon/backend_manager.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/strata/strata_server.h"
#include "lemon/config_file.h"
#include "lemon/model_manager.h"
#include "lemon/models/store_builder.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "support/server_wired_manager.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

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
    const auto program_dir = std::filesystem::temp_directory_path() /
        ("strata-program-" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(program_dir);
#ifdef _WIN32
    const std::string engine_extension = ".exe";
#else
    const std::string engine_extension;
#endif
    const auto q4_program = program_dir / ("strata-q4-lite" + engine_extension);
    const auto gguf_program = program_dir / ("strata" + engine_extension);
    std::ofstream(q4_program) << "q4-lite";
    std::ofstream(gguf_program) << "strata";
    const lemon::json qwen4_ready = {{"family", "qwen4"}, {"format", "ready"}};
    const lemon::json qwen4_gguf = {{"family", "qwen4"}, {"format", "gguf"}};
    check("Qwen4 native tiers select the standalone Qwen4-lite program",
          std::filesystem::path(strata::program_for_selection(q4_program.string(), qwen4_ready)) ==
              q4_program);
    check("Qwen4 GGUF selects Strata's classic engine from the same component",
          std::filesystem::path(strata::program_for_selection(q4_program.string(), qwen4_gguf)) ==
              gguf_program);
    std::filesystem::remove(gguf_program);
    try {
        strata::program_for_selection(q4_program.string(), qwen4_gguf);
        check("Missing classic Strata program fails explicitly for Qwen4 GGUF", false);
    } catch (const std::runtime_error&) {
        check("Missing classic Strata program fails explicitly for Qwen4 GGUF", true);
    }
    std::filesystem::remove_all(program_dir);
    const auto strata_effects = strata::ops()->config_change_effects({{"runtime", "inkling"}});
    check("Strata runtime changes request unloading and model cache invalidation",
          strata_effects.unload_models && strata_effects.invalidate_models_cache);
    const auto flm_effects = lemon::backends::ops_for("flm")->config_change_effects({{"runtime", "hrx"}});
    check("FLM runtime changes request unloading without changing model visibility",
          flm_effects.unload_models && !flm_effects.invalidate_models_cache);
    for (const std::string recipe : {"strata", "flm", "llamacpp"}) {
        const auto effects = lemon::backends::ops_for(recipe)->config_change_effects({{"args", ""}});
        check("Unrelated backend settings do not trigger runtime lifecycle effects",
              !effects.unload_models && !effects.invalidate_models_cache);
    }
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
    const auto checkpoint_path = std::filesystem::temp_directory_path() /
        ("strata-contract-" + std::to_string(std::random_device{}()) + ".strata");
    {
        std::ofstream file(checkpoint_path, std::ios::binary);
        file << "invalid";
    }
    check("Truncated Strata checkpoint headers are rejected",
          !strata::ops()->validate_checkpoint_file(checkpoint_path.string()).empty());
    {
        std::ofstream file(checkpoint_path, std::ios::binary);
        file.write("STRATA\0\1", 8);
    }
    check("Native Strata checkpoint headers are accepted",
          strata::ops()->validate_checkpoint_file(checkpoint_path.string()).empty());
    std::filesystem::remove(checkpoint_path);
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
    for (const std::string arch : {"gfx1030", "gfx1031"}) {
        check("Strata advertises supported RDNA2 architectures",
              lemon::SystemInfo::backend_supports_arch("strata", "rocm", arch));
    }
    for (const std::string target : {"linux-x86_64", "windows-x86_64"}) {
        check("RDNA2 architectures select platform-specific archives",
              strata::engine_asset(target, "rocm", "gfx1030", rdna2_assets) ==
                  (target == "windows-x86_64"
                       ? "strata-engine-9.8.7-windows-x86_64-hip-rdna2.tar.gz"
                       : "strata-engine-9.8.7-linux-x86_64-hip-rx6000.tar.gz"));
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
        check("Pre-Blackwell GPUs select CUDA 12 on x86-64",
              strata::engine_asset(target, "cuda", "sm_89", cuda_assets) ==
                  "strata-engine-9.8.7-" + target + "-cuda-cuda12.tar.gz");
        check("Blackwell retains CUDA 13 on x86-64",
              strata::engine_asset(target, "cuda", "sm_120", cuda_assets) ==
                  "strata-engine-9.8.7-" + target + "-cuda-cuda13.tar.gz");
    }
    check("ARM64 GB10 retains its CUDA 13 bundle",
          strata::engine_asset("linux-aarch64", "cuda", "sm_121", cuda_assets) ==
              "strata-engine-9.8.7-linux-aarch64-cuda-cuda13.tar.gz");
    const lemon::json shape_assets = {
        {"strata-engine-9.8.7-windows-x86_64-hip-rdna3.tar.gz", "sha256:" + std::string(64, 'a')},
        {"strata-hy4-9.8.6-windows-x86_64-hip-strix.tar.gz", "sha256:" + std::string(64, 'b')},
        {"strata-inkling-9.8.7-windows-x86_64-hip-strix.tar.gz", "sha256:" + std::string(64, 'c')}};
    const lemon::json qwen4_assets = {
        {"strata-q4-lite-0.1.74-windows-x86_64-cuda-cuda12.tar.gz",
         "sha256:" + std::string(64, 'd')}};
    check("Qwen4-lite selects its official component package",
          strata::engine_asset("windows-x86_64", "cuda", "sm_89", qwen4_assets, "qwen4-lite") ==
              "strata-q4-lite-0.1.74-windows-x86_64-cuda-cuda12.tar.gz");
    check("Strata feed resolves an engine published in an earlier release",
          strata::feed_asset_release("v0.2.29",
              "https://github.com/Niko1221/Strata/releases/download/v0.2.26/strata-q4-lite.tar.gz") ==
              "v0.2.26");
    check("Strata feed resolves relative assets in the pinned release",
          strata::feed_asset_release("v0.2.29", "strata-q4-lite.tar.gz") == "v0.2.29");
    try {
        strata::feed_asset_release("v0.2.29", "https://example.com/v0.2.26/strata-q4-lite.tar.gz");
        check("Strata feed rejects foreign asset URLs", false);
    } catch (const std::invalid_argument&) {
        check("Strata feed rejects foreign asset URLs", true);
    }
    for (const std::string family : {"hy4", "inkling"}) {
        check("Shape engines select their own Strix Halo packages rather than Qwen",
              strata::engine_asset("windows-x86_64", "rocm", "gfx1151", shape_assets, family) ==
                  "strata-" + family + (family == "hy4" ? "-9.8.6" : "-9.8.7") +
                  "-windows-x86_64-hip-strix.tar.gz");
    }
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
    const auto catalog = lemon::utils::JsonUtils::load_from_file(
        lemon::utils::get_resource_path("resources/server_models.json"));
    bool catalog_has_strata_models = false;
    bool catalog_metadata_matches = true;
    bool single_file_registration_supported = false;
    std::string qwen_checkpoint;
    std::string qwen_model_name;
    std::string sharded_checkpoint;
    std::string inkling_gguf;
    for (const auto& [name, row] : catalog.items()) {
        if (row.value("recipe", "") != "strata" || !row.contains("strata")) continue;
        catalog_has_strata_models = true;
        lemon::ModelInfo info;
        const lemon::json sources = row.contains("checkpoints") ? row.at("checkpoints") :
            lemon::json{{"main", row.at("checkpoint")}};
        for (const auto& [type, source] : sources.items()) {
            info.checkpoints[type] = source.get<std::string>();
        }
        const lemon::json& selection = row.at("strata");
        catalog_metadata_matches =
            catalog_metadata_matches &&
            strata::checkpoint_selection(info.checkpoint()) == selection;
        for (const auto& [type, source] : sources.items()) {
            const std::string revision = selection.contains("revisions") ?
                selection.at("revisions").value(type, "") :
                selection.value("revision", "");
            catalog_metadata_matches =
                catalog_metadata_matches &&
                strata::ops()->checkpoint_revision(info, type) == revision;
        }
        const std::string checkpoint = info.checkpoint();
        const std::string family = selection.value("family", "");
        if (qwen_checkpoint.empty() && family == "qwen") {
            qwen_checkpoint = checkpoint;
            qwen_model_name = name;
        }
        if (sharded_checkpoint.empty() &&
            checkpoint.find("-00001-of-") != std::string::npos) {
            sharded_checkpoint = checkpoint;
        }
        if (inkling_gguf.empty() && family == "inkling" &&
            selection.value("format", "gguf") == "gguf") {
            inkling_gguf = checkpoint;
        }
        if (!single_file_registration_supported &&
            selection.value("format", "gguf") != "ready" &&
            selection.value("family", "") != "inkling" &&
            info.checkpoint().find("-00001-of-") == std::string::npos) {
            single_file_registration_supported =
                strata::ops()->validate_registration_checkpoint(info.checkpoint()).empty();
        }
    }
    check("Strata catalog entries resolve their declared metadata and revisions",
          catalog_has_strata_models && catalog_metadata_matches);
    check("Single-file GGUF registration is supported", single_file_registration_supported);
    check("Sharded registrations require the complete catalog entry",
          !sharded_checkpoint.empty() &&
              !strata::ops()->validate_registration_checkpoint(sharded_checkpoint).empty());
    check("Inkling GGUF registration requires its companion checkpoints",
          !inkling_gguf.empty() &&
              strata::checkpoint_selection(inkling_gguf).value("family", "") == "inkling" &&
          !strata::ops()->validate_registration_checkpoint(inkling_gguf).empty());
    lemon::ModelInfo qwen_model;
    qwen_model.checkpoints["main"] = qwen_checkpoint;
    check("Qwen3.6 Strata registration keeps text labels without vision",
          catalog.at("Qwen3.6-35B-A3B-Strata").at("labels") ==
              lemon::json::array({"chat", "reasoning", "tool-calling", "mtp"}));
    check("gfx1150 supports only Inkling and Ling32 ROCm runtimes",
          !strata::rocm_runtime_arch_supported("gfx1150", "qwen") &&
              !strata::rocm_runtime_arch_supported("gfx1150", "hy4") &&
              strata::rocm_runtime_arch_supported("gfx1150", "inkling") &&
              strata::rocm_runtime_arch_supported("gfx1150", "ling32"));
    check("gfx1103 keeps the existing Qwen ROCm exclusions",
          !strata::rocm_runtime_arch_supported("gfx1103", "qwen") &&
              !strata::rocm_runtime_arch_supported("gfx1103", "qwen4-lite") &&
              strata::rocm_runtime_arch_supported("gfx1103", "inkling"));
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
    try {
        strata::validate_options(1048576, "", 64, false, "inkling");
        check("Inkling supports 64 concurrent slots", true);
    } catch (const std::invalid_argument&) {
        check("Inkling supports 64 concurrent slots", false);
    }
    for (const std::string family : {"qwen", "qwen4", "ling32", "hy4", "inkling"}) {
        try {
            strata::validate_options(32768, "",
                                     family == "qwen" ? 9 : family == "qwen4" ? 9 :
                                     family == "ling32" ? 2 : family == "hy4" ? 2 : 65,
                                     false, family);
            check("Parallelism exceeding the selected engine's limit fails explicitly", false);
        } catch (const std::invalid_argument&) {
            check("Parallelism exceeding the selected engine's limit fails explicitly", true);
        }
    }
    for (const std::string args : {"--parallel 64", "--engram custom.strata", "--native-dense-gguf custom.gguf"}) {
        try {
            strata::validate_options(32768, args, 1, false);
            check("Custom arguments cannot replace managed model files or parallelism", false);
        } catch (const std::invalid_argument&) {
            check("Custom arguments cannot replace managed model files or parallelism", true);
        }
    }
    {
        lemon::json runtime_config = lemon::ConfigFile::base_defaults();
        runtime_config["offline"] = true;
        runtime_config["no_fetch_executables"] = false;
        lemon::RuntimeConfig config(runtime_config);
        auto* previous = lemon::RuntimeConfig::global();
        lemon::RuntimeConfig::set_global(&config);
        const lemon::json pins = {
            {"rocm", "v0.2.19"},
            {"qwen4-lite", {{"rocm", "v0.2.26"}}},
            {"ling32", {{"rocm", "v0.2.20"}}},
            {"hy4", {{"rocm", "v0.2.18"}}},
            {"inkling", {{"rocm", "v0.2.19"}}}};
        check("Unconfigured Strata selects the Qwen runtime",
              strata::ops()->model_visible(qwen_model));
        for (const std::string runtime : {"qwen", "qwen4-lite", "qwen4", "ling32", "hy4", "inkling"}) {
            config.set({{"strata", {{"runtime", runtime}}}});
            for (const auto& [name, row] : catalog.items()) {
                if (row.value("recipe", "") != "strata") continue;
                lemon::ModelInfo model;
                model.checkpoints["main"] = row.contains("checkpoint") ?
                    row.at("checkpoint").get<std::string>() :
                    row.at("checkpoints").at("main").get<std::string>();
                const std::string family = row.at("strata").at("family");
                const bool expected = runtime == "qwen" ?
                    family != "hy4" && family != "inkling" &&
                    family != "ling32" && family != "qwen4" :
                    (runtime == "qwen4" || runtime == "qwen4-lite") ?
                    family == "qwen4" : family == runtime;
                if (strata::ops()->model_visible(model) != (model.downloaded || expected)) {
                    std::fprintf(stderr, "Visibility mismatch: %s in runtime %s\n",
                                 name.c_str(), runtime.c_str());
                    check("Catalog preparation families select the correct engine runtime", false);
                }
            }
        }
        config.set({{"strata", {{"runtime", "qwen"}}}});
        lemon::ModelInfo unknown;
        unknown.checkpoints["main"] = "unsupported/model.gguf";
        check("Unknown checkpoints remain hidden in the Qwen runtime",
              !strata::ops()->model_visible(unknown));
        lemon::ModelInfo downloaded_ling;
        downloaded_ling.checkpoints["main"] =
            "strata-engine/Ling-3.2-Air-Strata:Ling-3.2-Air-SQ-96.strata.part-aa";
        downloaded_ling.downloaded = true;
        check("Downloaded models remain visible outside the selected runtime",
              strata::ops()->model_visible(downloaded_ling));
        const auto cache = std::filesystem::temp_directory_path() /
            ("strata-runtime-" + std::to_string(std::random_device{}()));
        const std::string previous_cache = lemon::utils::get_cache_dir();
        lemon::utils::set_cache_dir(cache.string());
#if defined(__APPLE__)
        const std::string backend = "metal";
#elif defined(__aarch64__)
        const std::string backend = "cuda";
#else
        const std::string backend = "rocm";
#endif
        const std::filesystem::path install =
            lemon::backends::BackendUtils::get_install_directory("strata", backend);
        std::filesystem::create_directories(install);
        for (const std::string file : {
                "python/python.exe", "python/bin/python3", "serve/server.py", "setup.py",
                "tools/strata_tokenizer.py", "tools/iq_pack.py", "tools/strata_gguf.py",
                "tools/qwen4_split_gguf.py", "tools/mtp_fetch.py", "tools/mtp_pack.py", "tools/mtp_rt.py",
                "third_party/strata-gguf-py/gguf/__init__.py", "tools/hy4_tokenizer.py",
                "tools/inkling_tokenizer.py", "strata_control/drafting.py",
                "strata_control/drafting_fetch.py", "strata_control/qwen4_family.py",
                "strata_control/qwen4_fit.py", "serve/qwen4_kind.py", "serve/qwen4_dialect.py"}) {
            const auto path = install / "control" / file;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path) << "fixture";
        }
        lemon::BackendManager manager;
        const auto release_pins = lemon::utils::JsonUtils::load_from_file(
            lemon::utils::get_resource_path("resources/backend_versions.json")).at("strata");
        for (const std::string selected : {"qwen", "qwen4-lite", "qwen4", "ling32", "hy4", "inkling"}) {
            config.set({{"strata", {{"runtime", selected}}}});
            const std::string component = selected == "qwen" ? "strata-engine" :
                selected == "qwen4" || selected == "qwen4-lite" ? "strata-q4-lite" :
                selected == "ling32" ? "strata-ling32" : "strata-" + selected;
            const std::string binary = selected == "qwen" ? "strata" : component;
            const std::string filename = binary +
#ifdef _WIN32
                ".exe";
#else
                "";
#endif
            std::ofstream(install / filename) << "engine";
            std::ofstream(install / "version.txt") << strata::ops()->expected_version(pins, "rocm");
            std::ofstream(install / "engine-component.json") <<
                lemon::json({{"id", component}, {"entrypoint", filename}, {"version", "0.1.65"},
                             {"platform", "linux-x86_64"}, {"backend", "hip"}, {"variant", "rx7900"}}).dump();
            check("Runtime selection changes the managed executable", strata::spec()->binary == binary);
            const auto* registered_spec = lemon::backends::spec_for("strata");
            check("Registry lookup follows runtime changes after initialization",
                  registered_spec->binary == binary);
            check("Strata spec provides runtime-aware install parameters",
                  registered_spec->install_params_for_runtime_fn ==
                      &lemon::backends::StrataServer::get_install_params_for_runtime);
            for (const std::string other : {"strata", "strata-hy4", "strata-inkling"}) {
                if (other == binary) continue;
                const auto previous_binary = lemon::backends::BackendUtils::find_executable_in_install_dir(
                    install.string(), other);
                if (!previous_binary.empty()) std::filesystem::remove(previous_binary);
            }
            check("The installer finds the selected runtime without an older engine present",
                  !lemon::backends::BackendUtils::find_executable_in_install_dir(
                      install.string(), registered_spec->binary).empty());
            check("Selected runtime uses its own release pin",
                  lemon::backends::BackendUtils::get_backend_version("strata", "rocm") ==
                      strata::ops()->expected_version(release_pins, "rocm"));
            check("Build matching validates the selected engine manifest",
                  strata::spec()->build_matches(install, component + "-0.1.65-linux-x86_64-hip-rx7900.tar.gz"));
            check("Build matching rejects a different architecture variant",
                  !strata::spec()->build_matches(install, component + "-0.1.65-linux-x86_64-hip-halo.tar.gz"));
            try {
                manager.install_backend("strata", backend);
                check("A matching runtime can be reused offline without release metadata",
                      strata::ops()->check_install(backend, true).installed);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Offline runtime reuse failed: %s\n", error.what());
                check("A matching runtime can be reused offline without release metadata", false);
            }
            config.set({{"strata", {{"runtime", selected == "qwen" ? "inkling" : "qwen"}}}});
            check("Changing runtime rejects the previously installed build", !strata::spec()->build_matches(install, ""));
            const auto status = strata::ops()->check_install(backend, true);
            const auto unavailable = strata::ops()->classify_unavailable(
                backend, status.error, "lemonade backends install strata:" + backend);
            check("Changing runtime requires updating the managed engine",
                  !status.installed && unavailable && unavailable->state == "update_required");
            bool rejected = false;
            try {
                manager.install_backend("strata", backend);
            } catch (const std::runtime_error& error) {
                rejected = std::string(error.what()).find("offline mode") != std::string::npos;
            }
            check("A different runtime cannot be installed offline", rejected);
        }
        check("Staged Strata build matching follows the requested archive runtime",
              strata::spec()->build_matches(
                  install, "strata-inkling-0.1.65-linux-x86_64-hip-rx7900.tar.gz"));
        check("Staged Strata build matching rejects a different archive runtime",
              !strata::spec()->build_matches(
                  install, "strata-engine-0.1.65-linux-x86_64-hip-rx7900.tar.gz"));
        std::ofstream(install / "engine-component.json") << R"({"id":42,"entrypoint":false})";
        check("Malformed engine manifests report a mismatch", !strata::spec()->build_matches(install, ""));
        const lemon::backends::BackendAsset control{"control.tar.gz", "control", {"setup.py"}, "v0.2.19"};
        check("Independently pinned Control requires a release marker", !control.is_complete(install.string()));
        std::ofstream(install / "control" / ".lemonade-release") << "v0.2.18";
        check("An older Control release must be updated", !control.is_complete(install.string()));
        std::ofstream(install / "control" / ".lemonade-release") << "v0.2.19";
        check("Matching Control can be reused alongside an older engine", control.is_complete(install.string()));
        const auto external = cache / "external-strata";
        std::ofstream(external) << "external engine";
        const auto set_env = [](const char* name, const char* value) {
#ifdef _WIN32
            _putenv_s(name, value);
#else
            setenv(name, value, 1);
#endif
        };
        // This test process must not resolve public release metadata.
        set_env("https_proxy", "http://127.0.0.1:9");
        set_env("HTTPS_PROXY", "http://127.0.0.1:9");
        set_env("no_proxy", "");
        set_env("NO_PROXY", "");
        const auto model_store = cache / "models";
        const auto separator = qwen_checkpoint.find(':');
        const std::string repository = qwen_checkpoint.substr(0, separator);
        const std::string filename = qwen_checkpoint.substr(separator + 1);
        std::string repository_slug = "models--";
        for (const char c : repository) {
            repository_slug += c == '/' ? "--" : std::string(1, c);
        }
        const auto& qwen_row = catalog.at(qwen_model_name);
        const std::string snapshot = qwen_row.at("strata").at("revision");
        const auto repo_cache = model_store / repository_slug;
        const auto snapshot_dir = repo_cache / "snapshots" / snapshot;
        std::filesystem::create_directories(snapshot_dir);
        std::filesystem::create_directories(repo_cache / "refs");
        std::ofstream(repo_cache / "refs" / "main") << snapshot;
        if (qwen_row.contains("checkpoints")) {
            for (const auto& [type, checkpoint] : qwen_row.at("checkpoints").items()) {
                (void)type;
                const std::string value = checkpoint.get<std::string>();
                const auto path = snapshot_dir / value.substr(value.find(':') + 1);
                std::filesystem::create_directories(path.parent_path());
                std::ofstream(path) << "GGUF";
            }
        } else {
            const auto path = snapshot_dir / filename;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path) << "GGUF";
        }
        lemon::utils::set_config_dir(lemon::utils::path_to_utf8(cache / "config"));
        lemon::utils::set_models_dir(lemon::utils::path_to_utf8(model_store));
        config.set({{"offline", false}, {"disable_model_filtering", true}, {"extra_models_dir", ""}, {"strata", {
            {"runtime", "qwen"}, {backend + "_bin", external.string()}}}});
        check("External Strata accepts prepared Control without a matching managed engine",
              strata::ops()->check_install(backend, true).installed);
        const auto supported = strata::ops()->model_backends(qwen_model).value();
        if (std::find(supported.begin(), supported.end(), backend) != supported.end()) {
            try {
                lemon::ModelManager model_manager(lemon::test::server_wired_config());
                const lemon::ModelInfo external_model = model_manager.get_model_info(qwen_model_name);
                check("ModelManager fixture resolves the Strata checkpoint as downloaded",
                      external_model.downloaded && !external_model.resolved_path().empty() &&
                          std::filesystem::is_regular_file(
                              lemon::utils::path_from_utf8(external_model.resolved_path())));
                const lemon::RecipeOptions options("strata", {
                    {"strata_backend", backend}, {"ctx_size", 32768},
                    {"strata_parallel", 1}, {"strata_drafting", "off"}});
                lemon::backends::StrataServer server("error", &model_manager, &manager);
                std::filesystem::remove(install / "version.txt");
                bool reached_preparation = false;
                try {
                    server.load(external_model.model_name, external_model, options);
                } catch (const std::runtime_error& error) {
                    reached_preparation =
                        std::string(error.what()) == "Cannot read the installed Strata version";
                }
                check("External loading bypasses upstream metadata but still requires version.txt",
                      reached_preparation);
                std::filesystem::remove(install / "control" / "setup.py");
                bool rejected_incomplete_control = false;
                try {
                    server.load(external_model.model_name, external_model, options);
                } catch (const std::runtime_error& error) {
                    rejected_incomplete_control =
                        std::string(error.what()) == "Strata engine or bundled Python server is missing";
                }
                check("External loading rejects incomplete Control before model preparation",
                      rejected_incomplete_control);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "External Strata ModelManager fixture failed: %s\n", error.what());
                check("ModelManager fixture resolves the Strata checkpoint as downloaded", false);
            }
        } else {
            std::printf("SKIP External loading requires a compatible Strata device\n");
        }
        std::filesystem::remove(install / "control" / "setup.py");
        check("External Strata still requires the complete prepared Control bundle",
              !strata::ops()->check_install(backend, true).installed);
        lemon::utils::set_config_dir("");
        lemon::utils::set_models_dir("");
        lemon::utils::set_cache_dir(previous_cache);
        std::filesystem::remove_all(cache);
        lemon::RuntimeConfig::set_global(previous);
    }
    for (const std::string family : {"qwen", "hy4"}) {
        try {
            strata::engine_asset("linux-x86_64", "rocm", "gfx1150", shape_assets, family);
            check("Unsupported gfx1150 runtimes fail before downloading an incompatible engine", false);
        } catch (const std::invalid_argument& error) {
            check("Unsupported gfx1150 runtimes fail before downloading an incompatible engine",
                  std::string(error.what()).find("No prebuilt") != std::string::npos);
        }
    }
    return failures ? 1 : 0;
}
