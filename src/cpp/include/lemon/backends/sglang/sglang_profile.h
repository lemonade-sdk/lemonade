#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/locked_profile.h"

namespace lemon {
namespace backends {
namespace sglang {

inline constexpr const char* kPluginPackage = "lemonade-sglang-rocm";
inline constexpr const char* kPluginEntryPoint = "lemonade_sglang_rocm";

const python_env::ProfileNaming& naming();

// Written by sglang-build next to its wheels; tools/sglang_rocm_profile.py
// enforces the same rules before a profile is pinned.
struct Profile : python_env::LockedProfile {
    std::string sglang_source;
    std::string sglang_version;
    std::string kernel_version;
    std::string hip_version;
    std::string plugin_version;
    bool cxx11_abi = true;
};

using python_env::active_env_serves;
using python_env::installed_id;
using python_env::kLocalProfileFile;

// gfx942/gfx950 builds exist upstream but have no verified dependency set yet.
const std::vector<std::string>& supported_targets();

// Throws std::invalid_argument naming the first violated rule.
Profile parse_profile(const nlohmann::json& profile, bool local);

using ProfileChoice = python_env::ProfileChoice<Profile>;
ProfileChoice choose_profile(const nlohmann::json& resource,
                             const std::string& target,
                             const std::string& local_profile_path);

// Run inside the new environment, the probe prints kProbePrefix and a JSON object.
inline constexpr const char* kProbePrefix = "LEMONADE_SGLANG_PROBE ";
const std::string& probe_script();
std::optional<nlohmann::json> parse_probe_line(const std::string& line);
void check_probe(const nlohmann::json& probe, const Profile& profile);

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
