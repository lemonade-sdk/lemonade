#pragma once

// thenoise:rocm on Linux: a locked Python environment of the TheNoise wheel and
// the ROCm Torch wheels it is tested with.

#include <filesystem>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/locked_profile.h"
#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace thenoise {

// Triton compiles its HIP glue at first use, which needs a C compiler and the
// system's C headers. This wheel holds the glue prebuilt for one Triton build,
// and a cache manager that hands it to Triton.
inline constexpr const char* kTritonGluePackage = "lemonade-triton-hip";
inline constexpr const char* kTritonCacheManager = "lemonade_triton_hip:CacheManager";

const python_env::ProfileNaming& naming();

// Written by tools/thenoise_rocm_profile.py, which enforces the same rules.
struct Profile : python_env::LockedProfile {
    std::string thenoise_version;
    std::string torchvision_version;
    std::string comfy_kitchen_version;
    std::string triton_version;
};

// GPU families, as the descriptor names them.
const std::vector<std::string>& supported_targets();

// Throws std::invalid_argument naming the first violated rule.
Profile parse_profile(const nlohmann::json& profile, bool local);

using ProfileChoice = python_env::ProfileChoice<Profile>;

ProfileChoice choose_profile(const nlohmann::json& resource, const std::string& target,
                             const std::string& local_profile_path);

// Whether thenoise:`backend` installs a locked environment on this platform.
bool installs_env(const std::string& backend);
// Whether it also runs from it: not when thenoise.rocm_bin is the path of the
// user's own build.
bool runs_env(const std::string& backend);

python_env::Layout env_layout();
// Throws when no supported GPU is detected or thenoise.rocm_bin names a release.
python_env::HostEnv host_env();

// Run inside the new environment, the probe prints kProbePrefix and a JSON object.
inline constexpr const char* kProbePrefix = "LEMONADE_THENOISE_PROBE ";
const std::string& probe_script();
void check_probe(const nlohmann::json& probe, const Profile& profile);

// Environment of every TheNoise Python process in `env_dir`.
python_env::EnvVars runtime_env(const std::filesystem::path& env_dir);

// Installs the environment for this host, replacing the release bundle that
// older Lemonade releases installed.
void install_env(bool force, DownloadProgressCallback progress_cb);

}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
