#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/vllm/vllm_arg_resolver.h"
#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/error_types.h"
#include "lemon/runtime_config.h"
#include "lemon/server/download_manager.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;

using lemon::SystemInfo;
using lemon::backends::BackendUtils;
using lemon::backends::device_class_launch_policy;
using lemon::backends::is_discrete_hbm_arch;
using lemon::backends::resolve_vllm_args;

namespace {

int failures = 0;

void expect(bool condition, const std::string& label) {
    if (condition) {
        std::cout << "PASS: " << label << std::endl;
    } else {
        std::cout << "FAIL: " << label << std::endl;
        ++failures;
    }
}

}  // namespace

int main() {
#ifdef __linux__
    unsetenv("ROCR_VISIBLE_DEVICES");
#endif

    expect(SystemInfo::backend_supports_arch("vllm", "rocm", "gfx942"),
           "vllm:rocm supports gfx942 (Instinct MI300X)");
    expect(SystemInfo::backend_supports_arch("vllm", "rocm", "gfx950"),
           "vllm:rocm supports gfx950 (Instinct MI350)");

    expect(SystemInfo::backend_supports_arch("vllm", "rocm", "gfx1100"),
           "vllm:rocm supports gfx1100 (Radeon RX 7900 XTX) via the gfx110X wildcard");
    expect(SystemInfo::backend_supports_arch("vllm", "rocm", "gfx1151"),
           "vllm:rocm supports gfx1151 (Strix Halo)");
    expect(SystemInfo::backend_supports_arch("vllm", "rocm", "gfx1201"),
           "vllm:rocm supports gfx1201 (Radeon RX 9070 XT) via the gfx120X wildcard");

    expect(!SystemInfo::backend_supports_arch("vllm", "rocm", "gfx906"),
           "vllm:rocm does not support gfx906 (Instinct MI50, not in the bundle)");
    expect(!SystemInfo::backend_supports_arch("vllm", "rocm", "gfx1036"),
           "vllm:rocm does not support gfx1036 (Ryzen 7000 iGPU, not in the bundle)");

    expect(is_discrete_hbm_arch("gfx942"), "gfx942 is discrete-HBM class");
    expect(is_discrete_hbm_arch("gfx950"), "gfx950 is discrete-HBM class");
    expect(is_discrete_hbm_arch("gfx90a"), "gfx90a is discrete-HBM class");
    expect(!is_discrete_hbm_arch("gfx1151"), "gfx1151 (Strix Halo APU) is not discrete-HBM");
    expect(!is_discrete_hbm_arch("gfx1100"), "gfx1100 (consumer dGPU) keeps conservative defaults");
    expect(!is_discrete_hbm_arch("gfx1201"), "gfx1201 (RDNA4) keeps conservative defaults");
    expect(!is_discrete_hbm_arch(""), "empty arch is not discrete-HBM");

    expect(SystemInfo::rocm_asset_family("gfx942") == "gfx942",
           "rocm_asset_family passes gfx942 through unchanged (release tag arch)");
    expect(SystemInfo::rocm_asset_family("gfx1100") == "gfx110X",
           "rocm_asset_family collapses gfx1100 to gfx110X");
    expect(SystemInfo::rocm_asset_family("gfx1201") == "gfx120X",
           "rocm_asset_family collapses gfx1201 to gfx120X");

    // The discrete-HBM vs conservative-default wiring that VLLMServer::load() applies.
    auto apu = device_class_launch_policy("gfx1151", false);
    expect(apu.enforce_eager && apu.cap_kv_cache && apu.force_awq_kernel,
           "gfx1151 (Strix Halo APU) keeps conservative defaults: eager + kv-cap + awq-force");
    auto cdna = device_class_launch_policy("gfx942", false);
    expect(!cdna.enforce_eager && !cdna.cap_kv_cache && !cdna.force_awq_kernel,
           "gfx942 (MI300X) gets vLLM-native budgeting: no eager, no kv-cap, no awq-force");
    auto cdna_budget = device_class_launch_policy("gfx942", true);
    expect(!cdna_budget.cap_kv_cache,
           "explicit user memory budget suppresses the kv-cap on discrete-HBM");
    auto rdna_dgpu = device_class_launch_policy("gfx1100", false);
    expect(rdna_dgpu.enforce_eager && rdna_dgpu.cap_kv_cache && rdna_dgpu.force_awq_kernel,
           "gfx1100 (consumer dGPU) keeps conservative defaults");

    // An explicit --enforce-eager forces eager even on discrete-HBM, leaving the other
    // discrete-HBM defaults intact.
    auto cdna_eager = device_class_launch_policy("gfx942", false, /*has_enforce_eager=*/true);
    expect(cdna_eager.enforce_eager,
           "explicit --enforce-eager overrides the discrete-HBM graph default on gfx942");
    expect(!cdna_eager.cap_kv_cache && !cdna_eager.force_awq_kernel,
           "the eager escape hatch does not disturb the other gfx942 defaults");

    // Reachability: the policy above only matters if --enforce-eager survives the
    // resolver — not rejected as protected, reported as intent, stripped from passthrough.
    {
        auto eager = resolve_vllm_args("m", "some/checkpoint", nlohmann::json::object(), "--enforce-eager");
        expect(eager.has_enforce_eager,
               "resolve_vllm_args accepts --enforce-eager and records it as a managed intent");
        bool leaked = std::find(eager.args.begin(), eager.args.end(), "--enforce-eager") != eager.args.end();
        expect(!leaked,
               "resolve_vllm_args strips --enforce-eager from passthrough args (no duplicate flag)");
    }
    {
        auto plain = resolve_vllm_args("m", "some/checkpoint", nlohmann::json::object(), "");
        expect(!plain.has_enforce_eager,
               "resolve_vllm_args without --enforce-eager reports has_enforce_eager=false");
    }

    // speculative_config (e.g. MTP) is read as an object and serialized for the backend.
    {
        nlohmann::json cfg;
        cfg["models"]["M"]["speculative_config"] = {{"method", "mtp"}, {"num_speculative_tokens", 1}};
        auto res = resolve_vllm_args("M", "cp", cfg, "");
        expect(!res.speculative_config.empty(),
               "resolve_vllm_args surfaces model speculative_config");
        expect(res.speculative_config.find("mtp") != std::string::npos &&
               res.speculative_config.find("num_speculative_tokens") != std::string::npos,
               "speculative_config serializes the MTP JSON for --speculative-config");
        auto none = resolve_vllm_args("M", "cp", nlohmann::json::object(), "");
        expect(none.speculative_config.empty(),
               "speculative_config is empty when the model config does not set it");
    }

    // speculative_config resolves family-first then model (model wins).
    {
        nlohmann::json cfg;
        cfg["families"]["fam"]["speculative_config"] = {{"method", "mtp"}, {"num_speculative_tokens", 2}};
        cfg["models"]["FM"]["family"] = "fam";
        auto fam = resolve_vllm_args("FM", "cp", cfg, "");
        expect(fam.speculative_config.find("\"num_speculative_tokens\":2") != std::string::npos,
               "family-level speculative_config is applied when the model sets none");
        cfg["models"]["FM"]["speculative_config"] = {{"method", "mtp"}, {"num_speculative_tokens", 1}};
        auto model_wins = resolve_vllm_args("FM", "cp", cfg, "");
        expect(model_wins.speculative_config.find("\"num_speculative_tokens\":1") != std::string::npos,
               "model-level speculative_config overrides the family-level one");
    }

    // speculative_config must be a JSON object — a scalar/array is a config mistake,
    // rejected with a clear error rather than silently dumped (fl0rianr review).
    {
        nlohmann::json cfg;
        cfg["models"]["M"]["speculative_config"] = "mtp";  // wrong: a string, not an object
        bool threw = false;
        try {
            resolve_vllm_args("M", "cp", cfg, "");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        expect(threw, "a non-object speculative_config is rejected with a clear error");
    }

    // The device list is iGPU-first, so a hybrid host (gfx1151 APU + gfx942 dGPU) must
    // still resolve gfx942.
    {
        nlohmann::json hybrid = nlohmann::json::array();
        hybrid.push_back({{"name", "AMD Radeon 8060S"}, {"family", "gfx1151"}, {"integrated", true}, {"available", true}});
        hybrid.push_back({{"name", "AMD Instinct MI300X"}, {"family", "gfx942"}, {"integrated", false}, {"available", true}});
        expect(SystemInfo::select_rocm_arch(hybrid) == "gfx942",
               "hybrid iGPU(gfx1151)+dGPU(gfx942): the discrete MI300X wins over the iGPU");

        nlohmann::json igpu_only = nlohmann::json::array();
        igpu_only.push_back({{"name", "AMD Radeon 8060S"}, {"family", "gfx1151"}, {"integrated", true}, {"available", true}});
        expect(SystemInfo::select_rocm_arch(igpu_only) == "gfx1151",
               "iGPU-only (Strix Halo) still resolves its integrated arch");

        nlohmann::json dgpu_only = nlohmann::json::array();
        dgpu_only.push_back({{"name", "AMD Instinct MI300X"}, {"family", "gfx942"}, {"integrated", false}, {"available", true}});
        expect(SystemInfo::select_rocm_arch(dgpu_only) == "gfx942",
               "dGPU-only resolves the discrete arch");

        nlohmann::json unavailable_dgpu = nlohmann::json::array();
        unavailable_dgpu.push_back({{"name", "AMD Radeon 8060S"}, {"family", "gfx1151"}, {"integrated", true}, {"available", true}});
        unavailable_dgpu.push_back({{"name", "AMD Instinct MI300X"}, {"family", "gfx942"}, {"integrated", false}, {"available", false}});
        expect(SystemInfo::select_rocm_arch(unavailable_dgpu) == "gfx1151",
               "an unavailable discrete GPU falls back to the available iGPU");
    }

    expect(lemon::backends::recipe_has_rocm_channels("vllm"),
           "vllm publishes ROCm channels");
    expect(!lemon::backends::recipe_uses_therock_runtime("vllm"),
           "vllm bundles ROCm, so its stable channel does not install TheRock");
    expect(lemon::backends::recipe_uses_therock_runtime("llamacpp") &&
               lemon::backends::recipe_uses_therock_runtime("sd-cpp"),
           "llamacpp and sd-cpp stable channels still install TheRock");
    expect(!lemon::backends::recipe_uses_therock_runtime("whispercpp"),
           "a recipe without ROCm channels never installs TheRock through a channel");

    for (const char* channel_backend : {"rocm-stable", "rocm-nightly"}) {
        expect(SystemInfo::backend_supports_arch("vllm", channel_backend, "gfx1151") &&
                   SystemInfo::backend_supports_arch("vllm", channel_backend, "gfx942"),
               std::string("vllm:") + channel_backend + " supports the same GPUs as vllm:rocm");
        expect(!SystemInfo::backend_supports_arch("vllm", channel_backend, "gfx906"),
               std::string("vllm:") + channel_backend + " does not support gfx906");
    }

    {
        lemon::RuntimeConfig stable_config(nlohmann::json{{"rocm_channel", "stable"}});
        lemon::RuntimeConfig::set_global(&stable_config);
        expect(lemon::BackendManager::canonical_backend_name("vllm", "rocm") == "rocm-stable",
               "vllm:rocm resolves to rocm-stable on the stable channel");
        const std::string stable_pin = BackendUtils::get_backend_version("vllm", "rocm");
        expect(stable_pin == BackendUtils::get_backend_version("vllm", "rocm-stable"),
               "vllm:rocm reads the rocm-stable pin on the stable channel");

        lemon::RuntimeConfig nightly_config(nlohmann::json{{"rocm_channel", "nightly"}});
        lemon::RuntimeConfig::set_global(&nightly_config);
        expect(lemon::BackendManager::canonical_backend_name("vllm", "rocm") == "rocm-nightly",
               "vllm:rocm resolves to rocm-nightly on the nightly channel");
        const std::string nightly_pin = BackendUtils::get_backend_version("vllm", "rocm");
        expect(nightly_pin == BackendUtils::get_backend_version("vllm", "rocm-nightly"),
               "vllm:rocm reads the rocm-nightly pin on the nightly channel");

        const std::string config_dir = fs::temp_directory_path().string();
        lemon::RuntimeConfig bin_config(nlohmann::json{
            {"rocm_channel", "stable"}, {"vllm", {{"rocm_bin", config_dir}}}});
        lemon::RuntimeConfig::set_global(&bin_config);
        expect(BackendUtils::get_bin_config_value("vllm", "rocm-stable") == config_dir &&
                   BackendUtils::get_bin_config_value("vllm", "rocm-nightly") == config_dir,
               "vllm.rocm_bin applies to both channels");
        lemon::RuntimeConfig::set_global(nullptr);
    }

#ifdef __linux__
    const std::string stem = "vllm-portable-rocm-device-all-0.1.0-py314-x64";
    const std::string stable_host = "https://rocm.frameworks.amd.com/whl-multi-arch/vllm/tarball/";
    const std::string nightly_host =
        "https://rocm.frameworks-nightlies.amd.com/whl-multi-arch-staging/vllm/tarball/";

    // One device-all bundle serves every GPU, so the URL depends on the channel
    // alone, and the version recorded is the pin itself.
    for (const char* arch : {"gfx1151", "gfx942"}) {
        SystemInfo::set_rocm_arch_override(arch);
        const auto stable = lemon::backends::VLLMServer::get_install_params("rocm-stable", stem);
        const auto nightly = lemon::backends::VLLMServer::get_install_params("rocm-nightly", stem);
        SystemInfo::set_rocm_arch_override("");
        for (const auto* params : {&stable, &nightly}) {
            expect(params->repo.empty() && params->version_override.empty(),
                   std::string(arch) + ": vllm is not a GitHub release and keeps the pin as its version");
            expect(params->filename == stem + ".tar.gz",
                   std::string(arch) + ": vllm downloads the pinned bundle file");
        }
        expect(stable.url == stable_host + stem + ".tar.gz",
               std::string(arch) + ": rocm-stable downloads from AMD's stable host");
        expect(nightly.url == nightly_host + stem + ".tar.gz",
               std::string(arch) + ": rocm-nightly downloads from AMD's nightly host");
        expect(stable.url.find("nightlies") == std::string::npos,
               std::string(arch) + ": rocm-stable never resolves to the nightly host");
    }
    {
        expect(lemon::backends::VLLMServer::get_install_params("rocm", stem).url ==
                   stable_host + stem + ".tar.gz",
               "vllm:rocm uses the stable host when no config is loaded");
        lemon::RuntimeConfig nightly_config(nlohmann::json{{"rocm_channel", "nightly"}});
        lemon::RuntimeConfig::set_global(&nightly_config);
        expect(lemon::backends::VLLMServer::get_install_params("rocm", stem).url ==
                   nightly_host + stem + ".tar.gz",
               "vllm:rocm follows rocm_channel=nightly");
        lemon::RuntimeConfig::set_global(nullptr);
    }
    for (const char* backend : {"rocm", "rocm-stable", "rocm-nightly"}) {
        bool rejected = false;
        try {
            lemon::backends::VLLMServer::get_install_params(backend, "vllm0.20.1-rocm7.12.0");
        } catch (const std::runtime_error& e) {
            rejected = std::string(e.what()).find("rocm_bin to 'builtin'") != std::string::npos;
        }
        expect(rejected, std::string(backend) +
                             ": an old lemonade-sdk/vllm-rocm tag is refused with a way to fix it");
    }
    for (const char* backend : {"vulkan", "rocm-preview", ""}) {
        bool rejected = false;
        try {
            lemon::backends::VLLMServer::get_install_params(backend, stem);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        expect(rejected, std::string("vllm backend '") + backend + "' is refused");
    }
#endif

    // An install made before vllm had ROCm channels lives in <recipe>/rocm.
    {
        const fs::path root = fs::temp_directory_path() / "lemonade-vllm-adopt-test";
        auto reset = [&root] {
            fs::remove_all(root);
            fs::create_directories(root);
        };
        auto write = [](const fs::path& file, const std::string& text) {
            fs::create_directories(file.parent_path());
            std::ofstream(file) << text;
        };
        auto read = [](const fs::path& file) {
            std::ifstream in(file);
            std::string text;
            std::getline(in, text);
            return text;
        };

        // Every AMD bundle installed before the channels came from the nightly host.
        const std::string amd_bundle =
            "vllm-portable-rocm-device-all-0.32.1.dev0_g5df63a720.d20261105.rocm103-py314-x64";
        auto home_of = [&root](const std::string& active) {
            return BackendUtils::unchanneled_rocm_install_backend(root.string(), active,
                                                                  "vllm-portable-");
        };
        reset();
        write(root / "rocm" / "version.txt", amd_bundle + "\n");
        expect(home_of("rocm-stable") == "rocm-nightly" && home_of("rocm-nightly") == "rocm-nightly",
               "an unchanneled AMD bundle belongs to the nightly channel on either channel");
        expect(BackendUtils::unchanneled_rocm_install_backend(root.string(), "rocm-stable", "") ==
                   "rocm-stable",
               "a recipe without a nightly marker uses the active channel");
        write(root / "rocm" / "version.txt", "vllm0.20.1-rocm7.12.0");
        expect(home_of("rocm-stable") == "rocm-stable" && home_of("rocm-nightly") == "rocm-nightly",
               "an unchanneled build that is not an AMD bundle follows the active channel");
        reset();
        expect(home_of("rocm-stable") == "rocm-stable",
               "an install without a version follows the active channel");

        reset();
        write(root / "rocm" / "version.txt", amd_bundle);
        write(root / "rocm" / "bin" / "vllm-server", "launcher");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), home_of("rocm-stable"));
        expect(!fs::exists(root / "rocm") && !fs::exists(root / "rocm-stable") &&
                   read(root / "rocm-nightly" / "version.txt") == amd_bundle &&
                   fs::exists(root / "rocm-nightly" / "bin" / "vllm-server"),
               "on the stable channel a nightly bundle moves to rocm-nightly, not rocm-stable");

        reset();
        write(root / "rocm" / "version.txt", "old-pin");
        write(root / "rocm" / "bin" / "vllm-server", "launcher");
        write(root / "rocm.staging" / "partial", "x");
        write(root / "rocm.old" / "stale", "x");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable");
        expect(!fs::exists(root / "rocm") &&
                   read(root / "rocm-stable" / "version.txt") == "old-pin" &&
                   fs::exists(root / "rocm-stable" / "bin" / "vllm-server"),
               "an unchanneled install moves to the chosen channel with its version");
        expect(!fs::exists(root / "rocm.staging") && !fs::exists(root / "rocm.old"),
               "leftovers of an interrupted unchanneled install are removed");

        reset();
        write(root / "rocm" / "version.txt", "old-pin");
        write(root / "rocm-nightly" / "version.txt", "new-pin");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-nightly");
        expect(!fs::exists(root / "rocm") &&
                   read(root / "rocm-nightly" / "version.txt") == "new-pin",
               "an unchanneled install is removed when the channel already has one");

        reset();
        write(root / "rocm-stable" / "version.txt", "new-pin");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-nightly");
        expect(!fs::exists(root / "rocm-nightly") &&
                   read(root / "rocm-stable" / "version.txt") == "new-pin",
               "nothing is created or touched when there is no unchanneled install");

        reset();
        write(root / "rocm" / "version.txt", "old-pin");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "");
        expect(read(root / "rocm" / "version.txt") == "old-pin",
               "a backend that is not a ROCm channel leaves the install alone");

        for (const fs::path& configured : {root / "rocm" / "bin", root / "rocm",
                                           root / "rocm" / "bin" / "vllm-server"}) {
            reset();
            write(root / "rocm" / "bin" / "vllm-server", "launcher");
            BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable",
                                                         configured.string());
            expect(fs::exists(root / "rocm" / "bin" / "vllm-server") &&
                       !fs::exists(root / "rocm-stable"),
                   "an unchanneled install that rocm_bin points into stays in place");

            write(root / "rocm-stable" / "version.txt", "new-pin");
            BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable",
                                                         configured.string());
            expect(fs::exists(root / "rocm" / "bin" / "vllm-server"),
                   "an unchanneled install that rocm_bin points into is not removed");
        }

        for (const std::string& configured :
             {std::string("builtin"), std::string("latest"), std::string(""),
              (root / "rocm-other" / "bin").string(), (root / "rocmx").string(),
              (root.parent_path() / "elsewhere" / "bin").string()}) {
            reset();
            write(root / "rocm" / "bin" / "vllm-server", "launcher");
            BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable", configured);
            expect(!fs::exists(root / "rocm") &&
                       fs::exists(root / "rocm-stable" / "bin" / "vllm-server"),
                   "rocm_bin '" + configured + "' does not hold back the move");
        }

        // Symlinks need a privilege on Windows; the cases only run where one can be made.
        const fs::path outside = fs::temp_directory_path() / "lemonade-vllm-adopt-outside";
        std::error_code link_error;

        reset();
        fs::remove_all(outside);
        write(outside / "bin" / "vllm-server", "launcher");
        fs::create_directories(root / "rocm");
        fs::create_directory_symlink(outside / "bin", root / "rocm" / "bin", link_error);
        if (!link_error) {
            BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable",
                                                         (root / "rocm" / "bin").string());
            expect(fs::exists(root / "rocm" / "bin" / "vllm-server") &&
                       !fs::exists(root / "rocm-stable"),
                   "rocm_bin through a symlink inside the unchanneled install keeps it");
        }

        fs::remove_all(outside);
        reset();
        write(root / "rocm" / "bin" / "vllm-server", "launcher");
        fs::create_directory_symlink(root, outside, link_error);
        if (!link_error) {
            BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable",
                                                         (outside / "rocm" / "bin").string());
            expect(fs::exists(root / "rocm" / "bin" / "vllm-server") &&
                       !fs::exists(root / "rocm-stable"),
                   "rocm_bin through a symlink to the recipe directory keeps the install");
            BackendUtils::adopt_unchanneled_rocm_install(outside.string(), "rocm-stable",
                                                         (root / "rocm" / "bin").string());
            expect(fs::exists(root / "rocm" / "bin" / "vllm-server") &&
                       !fs::exists(root / "rocm-stable"),
                   "a symlinked recipe directory keeps an install rocm_bin points into");
        }
        fs::remove(outside, link_error);

        reset();
        write(root / "rocm", "a file, not an install");
        BackendUtils::adopt_unchanneled_rocm_install(root.string(), "rocm-stable");
        expect(fs::is_regular_file(root / "rocm") && !fs::exists(root / "rocm-stable"),
               "a file named rocm is not treated as an install");

        fs::remove_all(root);
    }

    // A load resolves its channel once and launches from that channel's install,
    // whatever rocm_channel says by then.
    {
        const fs::path cache = fs::temp_directory_path() / "lemonade-vllm-channel-test";
        fs::remove_all(cache);
        const fs::path launcher = cache / "bin" / "vllm" / "rocm-nightly" / "bin" / "vllm-server";
        fs::create_directories(launcher.parent_path());
        std::ofstream(launcher) << "launcher";
        lemon::utils::set_cache_dir(cache.string());
        lemon::RuntimeConfig stable_config(nlohmann::json{{"rocm_channel", "stable"}});
        lemon::RuntimeConfig::set_global(&stable_config);
        const auto* spec = lemon::backends::try_get_spec_for_recipe("vllm");

        expect(spec != nullptr &&
                   fs::path(BackendUtils::get_backend_binary_path(*spec, "rocm-nightly")) == launcher,
               "a channel-qualified name finds its own install after the channel changed");
        bool missing = false;
        try {
            BackendUtils::get_backend_binary_path(*spec, "rocm");
        } catch (const std::exception&) {
            missing = true;
        }
        expect(missing, "the bare name follows the current channel, which has no install");

        // Without a connection the stable bundle cannot be installed, so the
        // error names the bundle that is there and how to use it.
        auto install_error = [](const char* channel, const std::string& backend, bool offline) {
            lemon::RuntimeConfig config(nlohmann::json{{"rocm_channel", channel},
                                                       {"offline", offline},
                                                       {"no_fetch_executables", false}});
            lemon::RuntimeConfig::set_global(&config);
            lemon::BackendManager manager;
            std::string message;
            try {
                manager.install_backend("vllm", backend);
            } catch (const std::runtime_error& error) {
                message = error.what();
            }
            lemon::RuntimeConfig::set_global(nullptr);
            return message;
        };
        const std::string hint =
            "vllm:rocm-nightly is installed: to use it, run `lemonade config set rocm_channel=nightly`";
        auto offline_error = [&install_error](const char* channel, const std::string& backend) {
            return install_error(channel, backend, true);
        };
        std::string message = offline_error("stable", "rocm");
        expect(message.find("Cannot install vllm:rocm-stable: offline mode") != std::string::npos &&
                   message.find(hint) != std::string::npos,
               "an offline stable install points at the installed nightly bundle");
        message = offline_error("nightly", "rocm-stable");
        expect(message.find("offline mode") != std::string::npos &&
                   message.find("rocm_channel=") == std::string::npos,
               "no hint to switch to the channel that is already active");

#ifdef __linux__
        // A bundle whose SHA-256 is not pinned is refused before any download,
        // which stands in for an install that fails once it is under way.
        setenv("LEMONADE_VLLM_ROCM_BIN",
               "vllm-portable-rocm-device-all-9.9.9_gabc.d20990101.rocm103-py314-x64", 1);
        message = install_error("stable", "rocm", false);
        unsetenv("LEMONADE_VLLM_ROCM_BIN");
        expect(message.find("No SHA-256") != std::string::npos &&
                   message.find(hint) != std::string::npos &&
                   message.find("..") == std::string::npos,
               "a failed stable install points at the installed nightly bundle");
#endif
        fs::remove_all(cache / "bin" / "vllm" / "rocm-nightly");
        message = offline_error("stable", "rocm");
        expect(message.find("offline mode") != std::string::npos &&
                   message.find("is installed") == std::string::npos,
               "no hint when no other channel is installed");

        lemon::RuntimeConfig::set_global(nullptr);
        fs::remove_all(cache);
    }

#ifdef __linux__
    {
        const fs::path cache = fs::temp_directory_path() / "lemonade-therock-reuse-test";
        fs::remove_all(cache);
        lemon::utils::set_cache_dir(cache.string());
        lemon::SystemInfo::set_rocm_arch_override("gfx1100");

        const fs::path system_rocm = cache / "system-rocm";
        fs::create_directories(system_rocm / "lib");
        std::ofstream(system_rocm / "lib" / "libamdhip64.so");
        std::ofstream(system_rocm / "version") << "1.0.0";
        setenv("ROCM_PATH", system_rocm.c_str(), 1);

        const fs::path launcher = cache / "bin" / "llamacpp" / "rocm-stable" / "llama-server";
        fs::create_directories(launcher.parent_path());
        std::ofstream(launcher) << "launcher";
        fs::permissions(launcher, fs::perms::owner_exec, fs::perm_options::add);

        const auto versions = nlohmann::json::parse(
            std::ifstream(lemon::utils::get_resource_path("resources/backend_versions.json")));
        const auto version = versions["therock"]["version"].get<std::string>();
        const auto cache_runtime = [&version](const std::string& arch) {
            const fs::path root = BackendUtils::get_therock_install_dir(arch, version);
            fs::create_directories(root / "lib");
            std::ofstream(root / "version.txt") << version;
        };
        bool reuse_threw_config_error = false;
        const auto reuse_error = [&](bool offline) {
            lemon::RuntimeConfig config(nlohmann::json{
                {"offline", offline}, {"no_fetch_executables", !offline}});
            lemon::RuntimeConfig::set_global(&config);
            lemon::BackendManager manager;
            std::string message;
            try {
                manager.install_backend("llamacpp", "rocm-stable");
            } catch (const lemon::ConfigurationException& error) {
                message = error.what();
                reuse_threw_config_error = true;
            }
            lemon::RuntimeConfig::set_global(nullptr);
            return message;
        };

        cache_runtime("gfx1201");
        const std::string missing = "TheRock runtime for gfx1100 is missing or incomplete";
        expect(reuse_error(true).find(missing) != std::string::npos,
               "offline reuse rejects a runtime cached only for another ISA");
        expect(reuse_threw_config_error,
               "a missing-runtime reuse failure is a ConfigurationException, so the Router does not evict other models");
        expect(reuse_error(false).find(missing) != std::string::npos,
               "download-disabled reuse rejects a runtime cached only for another ISA");

        // A self-contained external backend (rocm_bin pointing at a binary that
        // ships its own ROCm libraries) launches with its executable directory on
        // LD_LIBRARY_PATH, so it must be reusable offline without Lemonade's managed
        // TheRock runtime.
        {
            reuse_threw_config_error = false;
            const fs::path external_dir = cache / "external-llama";
            fs::create_directories(external_dir);
            std::ofstream(external_dir / "llama-server") << "launcher";
            lemon::RuntimeConfig external_config(nlohmann::json{
                {"offline", true}, {"no_fetch_executables", false},
                {"llamacpp", {{"rocm_bin", external_dir.string()}}}});
            lemon::RuntimeConfig::set_global(&external_config);
            lemon::BackendManager manager;
            bool threw = false;
            try {
                manager.install_backend("llamacpp", "rocm-stable");
            } catch (const std::exception&) {
                threw = true;
            }
            lemon::RuntimeConfig::set_global(nullptr);
            expect(!threw && !reuse_threw_config_error,
                   "offline reuse of a self-contained external backend does not require the managed TheRock runtime");
            fs::remove(external_dir / "llama-server");
            fs::remove(external_dir);
        }

        cache_runtime("gfx1100");
        expect(reuse_error(true).empty(), "offline reuse accepts the runtime for the selected ISA");
        fs::remove_all(BackendUtils::get_therock_install_dir("gfx1100", version));
        std::ofstream(system_rocm / "version") << version;
        expect(reuse_error(true).empty(), "offline reuse accepts a compatible system ROCm runtime");

        unsetenv("ROCM_PATH");
        lemon::SystemInfo::set_rocm_arch_override("");
        fs::remove_all(cache);
    }

    // Delegation coverage for the ConfigurationException worker boundary: the
    // normal server path attaches a DownloadManager, and install_backend() without
    // a progress callback delegates to run_tracked() on a worker thread. The
    // thread-local arch override is not visible there, so the guard's arch comes
    // from the process-global cache - this only runs on a host with a resolvable
    // ROCm arch and skips elsewhere (the worker-boundary logic itself is covered
    // portably in test_download_wait).
    {
        const std::string host_arch = SystemInfo::get_rocm_arch();
        if (host_arch.empty()) {
            std::cout << "SKIP: no supported AMD GPU on this host; the tracked-install "
                         "coverage needs a resolvable ROCm arch" << std::endl;
        } else {
            const fs::path cache = fs::temp_directory_path() / "lemonade-therock-delegation-test";
            fs::remove_all(cache);
            lemon::utils::set_cache_dir(cache.string());

            // A mismatched system ROCm keeps will_install_therock() true on any host.
            const fs::path system_rocm = cache / "system-rocm";
            fs::create_directories(system_rocm / "lib");
            std::ofstream(system_rocm / "lib" / "libamdhip64.so");
            std::ofstream(system_rocm / "version") << "1.0.0";
            setenv("ROCM_PATH", system_rocm.c_str(), 1);

            const fs::path launcher = cache / "bin" / "llamacpp" / "rocm-stable" / "llama-server";
            fs::create_directories(launcher.parent_path());
            std::ofstream(launcher) << "launcher";
            fs::permissions(launcher, fs::perms::owner_exec, fs::perm_options::add);

            lemon::RuntimeConfig config(nlohmann::json{
                {"offline", true}, {"no_fetch_executables", false}});
            lemon::RuntimeConfig::set_global(&config);
            lemon::DownloadManager downloads;
            lemon::BackendManager manager;
            manager.set_download_manager(&downloads);

            bool caught_config = false;
            std::string message;
            try {
                manager.install_backend("llamacpp", "rocm-stable");
            } catch (const lemon::ConfigurationException& error) {
                caught_config = true;
                message = error.what();
            } catch (const std::exception& error) {
                message = error.what();
            }
            lemon::RuntimeConfig::set_global(nullptr);

            expect(caught_config,
                   "a tracked install rethrows the typed ConfigurationException, so the Router does not evict other models");
            expect(message.find("TheRock runtime for") != std::string::npos &&
                       message.find("is missing or incomplete") != std::string::npos,
                   "the tracked-install error keeps the missing-runtime diagnostic");

            bool job_error = false;
            for (const auto& job : downloads.list()) {
                if (job["id"] == "backend:llamacpp:rocm-stable") {
                    job_error = job.value("status", "") == "error";
                }
            }
            expect(job_error, "the tracked install job is left in the error state");

            unsetenv("ROCM_PATH");
            fs::remove_all(cache);
        }
    }
#endif

    if (failures != 0) {
        std::cout << failures << " assertion(s) failed" << std::endl;
        return 1;
    }
    std::cout << "All vllm CDNA gating assertions passed" << std::endl;
    return 0;
}
