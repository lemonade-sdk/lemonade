#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace sglang {

inline constexpr const char* kPluginPackage = "lemonade-sglang-rocm";
inline constexpr const char* kPluginEntryPoint = "lemonade_sglang_rocm";

// Written by sglang-build next to its wheels; tools/sglang_rocm_profile.py
// enforces the same rules before a profile is pinned.
struct Profile {
    std::string label;
    std::string target;
    std::string python;
    std::string sglang_source;
    std::string sglang_version;
    std::string kernel_version;
    std::string torch_version;
    std::string hip_version;
    std::string plugin_version;
    bool cxx11_abi = true;
    std::string min_glibc;  // empty when the profile states no floor
    std::vector<python_env::LockedWheel> packages;
    std::string digest;  // SHA-256 of the canonical profile JSON
    bool local = false;
};

inline constexpr const char* kLocalProfileFile = "lemonade-profile.json";

// gfx942/gfx950 builds exist upstream but have no verified dependency set yet.
const std::vector<std::string>& supported_targets();

// Throws std::invalid_argument naming the first violated rule. Only a local
// profile may name wheels by file:// URL or by a file name in its directory.
Profile parse_profile(const nlohmann::json& profile, bool local);

// "<pin>-<target>-<12 hex of digest>", with "local-" before the digest for a
// local profile. Starting with "<pin>-" keeps it a match for the version pin.
std::string installed_id(const std::string& pin, const Profile& profile);

// A non-empty `local_profile_path`, a profile JSON or a directory holding
// kLocalProfileFile, replaces the built-in profile.
struct ProfileChoice {
    std::optional<Profile> profile;
    std::string unavailable_reason;
    // Nothing is configured, as opposed to a configured profile that is broken.
    bool unpublished = false;
    // Its wheels are gone, but its installed_id still names the environment
    // built from it.
    std::optional<Profile> unresolved;
};
ProfileChoice choose_profile(const nlohmann::json& resource,
                             const std::string& target,
                             const std::string& local_profile_path);

// Whether the active environment may serve although `choice` cannot install:
// when no profile is configured and it was built for the same pin and target,
// or when it was built from exactly the profile whose wheels are gone.
bool active_env_serves(const ProfileChoice& choice, const std::string& active_id,
                       const std::string& pin, const std::string& target);

// Run inside the new environment, the probe prints kProbePrefix and a JSON object.
inline constexpr const char* kProbePrefix = "LEMONADE_SGLANG_PROBE ";
const std::string& probe_script();
std::optional<nlohmann::json> parse_probe_line(const std::string& line);
void check_probe(const nlohmann::json& probe, const Profile& profile);

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
