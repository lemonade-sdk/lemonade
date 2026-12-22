#include "lemon/backends/thenoise/thenoise_env.h"

#include <stdexcept>
#include <utility>

#include "lemon/backends/backend_utils.h"
#include "lemon/backends/thenoise/thenoise.h"
#include "lemon/backends/thenoise/thenoise_bundle.h"
#include "lemon/system_info.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::utils;

namespace lemon {
namespace backends {
namespace thenoise {

namespace {

// The probe runs on a GPU of the profile's target. A sole GPU needs no
// selection, and a ROCr filter by its reported UUID can hide an iGPU.
python_env::EnvVars probe_device_env(const std::string& target) {
    const auto gpus =
        BackendUtils::available_rocm_gpus(SystemInfoCache::get_system_info_with_cache());
    if (gpus.size() < 2) return {};
    for (const auto& gpu : gpus) {
        if (gpu.hip_index >= 0 && SystemInfo::rocm_asset_family(gpu.family) == target) {
            return BackendUtils::select_rocm_gpu("rocm" + std::to_string(gpu.hip_index), gpus).env;
        }
    }
    return {};
}

std::string host_target() {
    const std::string target = SystemInfo::rocm_asset_family(SystemInfo::get_rocm_arch());
    if (target.empty()) throw std::runtime_error("thenoise:rocm needs a supported AMD GPU");
    return target;
}

ProfileChoice profile_for(const std::string& target) {
    const std::string pinned = BackendUtils::get_bin_config_value(descriptor.recipe, "rocm");
    if (!pinned.empty() && pinned != "builtin" && !looks_like_path(pinned)) {
        throw std::runtime_error("thenoise.rocm_bin is '" + pinned + "', but on Linux thenoise:rocm "
                                 "installs only the build this Lemonade release pins; set it to builtin");
    }
    return choose_profile(
        JsonUtils::load_from_file(get_resource_path("resources/thenoise_rocm_profiles.json")), target,
        python_env::local_profile_path(naming()));
}

python_env::HostEnv host_env_for(const std::string& target, const ProfileChoice& choice) {
    return python_env::make_host_env(
        env_layout(), BackendUtils::get_backend_version(descriptor.recipe, "rocm"), target, choice);
}

}  // namespace

const python_env::ProfileNaming& naming() {
    static const python_env::ProfileNaming names = {
        /*product*/    "TheNoise",
        /*backend*/    "thenoise:rocm",
        /*local_dir*/  "thenoise-local",
        /*local_env*/  "LEMONADE_THENOISE_ROCM_PROFILE",
        /*build_hint*/ "a wheel directory from tools/thenoise_rocm_profile.py",
        /*guide_url*/  "https://lemonade-server.ai/docs/guide/configuration/thenoise/",
    };
    return names;
}

const std::vector<std::string>& supported_targets() {
    static const std::vector<std::string> targets = [] {
        std::vector<std::string> families;
        for (const auto& row : descriptor.support) {
            if (row.backend != "rocm") continue;
            for (const auto& [device, names] : row.devices) {
                families.insert(families.end(), names.begin(), names.end());
            }
        }
        return families;
    }();
    return targets;
}

Profile parse_profile(const json& j, bool local) {
    Profile profile;
    python_env::parse_locked_profile(naming(), j, local, supported_targets(), profile);

    const json& expect = j["expect"];
    profile.thenoise_version = python_env::profile_string(naming(), expect, "thenoise", "expect");
    profile.torchvision_version =
        python_env::profile_string(naming(), expect, "torchvision", "expect");
    profile.comfy_kitchen_version =
        python_env::profile_string(naming(), expect, "comfy-kitchen", "expect");
    profile.triton_version = python_env::profile_string(naming(), expect, "triton", "expect");

    python_env::require_wheel(naming(), profile, "thenoise", profile.thenoise_version);
    python_env::require_wheel(naming(), profile, "torchvision", profile.torchvision_version);
    python_env::require_wheel(naming(), profile, "comfy-kitchen", profile.comfy_kitchen_version);
    python_env::require_wheel(naming(), profile, "triton", profile.triton_version);
    python_env::require_wheel(naming(), profile, kTritonGluePackage, profile.triton_version);
    // The release on PyPI has no HIP kernels and would run on the CPU.
    if (profile.comfy_kitchen_version.find("+rocm") == std::string::npos) {
        python_env::fail_profile(naming(), "comfy-kitchen must be the ROCm build");
    }
    return profile;
}

ProfileChoice choose_profile(const json& resource, const std::string& target,
                             const std::string& local_profile_path) {
    return python_env::choose_profile<Profile>(naming(), resource, target, local_profile_path,
                                               parse_profile);
}

bool installs_env(const std::string& backend) {
#ifdef __linux__
    return backend == "rocm";
#else
    (void)backend;
    return false;
#endif
}

bool runs_env(const std::string& backend) {
    return installs_env(backend) &&
           !looks_like_path(BackendUtils::get_bin_config_value(descriptor.recipe, backend));
}

python_env::Layout env_layout() {
    return {path_from_utf8(BackendUtils::get_install_directory(descriptor.recipe, "rocm"))};
}

python_env::HostEnv host_env() {
    python_env::require_supported_host(naming());
    const std::string target = host_target();
    return host_env_for(target, profile_for(target));
}

const std::string& probe_script() {
    static const std::string script = python_env::probe_script(kProbePrefix, R"PY(
import tempfile

for name in ("thenoise", "torchvision", "comfy-kitchen", "triton"):
    result[name] = dists.get(name)
import comfy_kitchen
import thenoise.api
import thenoise.runtime
import torchvision.ops
from triton.backends.amd.driver import HIPUtils

# With no compiler and an empty cache, only the prebuilt glue can load.
with tempfile.TemporaryDirectory() as cache:
    os.environ.update(TRITON_CACHE_DIR=cache, CC=os.path.join(cache, "no-compiler"))
    try:
        HIPUtils()
    except Exception as error:
        result["triton_glue_error"] = f"{type(error).__name__}: {error}"
)PY");
    return script;
}

void check_probe(const json& probe, const Profile& profile) {
    const python_env::ProbeCheck check(naming(), probe);
    check.require_rocm_torch(profile);
    check.require_version("thenoise", "thenoise", profile.thenoise_version);
    check.require_version("torchvision", "torchvision", profile.torchvision_version);
    check.require_version("comfy-kitchen", "comfy-kitchen", profile.comfy_kitchen_version);
    check.require_version("triton", "triton", profile.triton_version);
    check.require(!probe.contains("triton_glue_error"),
                  "Triton cannot load its prebuilt HIP glue: " + check.text("triton_glue_error"));
    check.require_gpu(profile, "LEMONADE_THENOISE_PROBE");
}

python_env::EnvVars runtime_env(const fs::path& env_dir) {
    python_env::EnvVars env = thenoise_bundle::rocm_launcher_env();
    env.emplace_back("TRITON_CACHE_MANAGER", kTritonCacheManager);
    python_env::append_rocm_env(env, env_dir);
    return env;
}

void install_env(bool force, DownloadProgressCallback progress_cb) {
    python_env::require_supported_host(naming());
    const std::string target = host_target();
    const auto choice = profile_for(target);
    const python_env::HostEnv host = host_env_for(target, choice);
    if (choice.profile && fs::exists(host.layout.root / "bin" / descriptor.binary)) {
        LOG(INFO, "TheNoise") << "Removing the release bundle of an older Lemonade" << std::endl;
        python_env::remove_store(host.layout);
    }

    const python_env::EnvProbe probe = {
        kProbePrefix,
        probe_script(),
        [&](const fs::path& env_dir) {
            auto env = runtime_env(env_dir);
            const auto device = probe_device_env(target);
            env.insert(env.end(), device.begin(), device.end());
            return env;
        },
        [&](const json& result) { check_probe(result, *choice.profile); },
    };
    python_env::install_profile(naming(), host, probe, force, std::move(progress_cb));
}

}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
