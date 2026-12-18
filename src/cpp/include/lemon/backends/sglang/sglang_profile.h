#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace sglang {

// The SGLang plugin built and validated with each sglang-build release. It makes
// dense compressed-tensors WNA16 checkpoints load on ROCm and carries the
// gfx115x decode kernels; SGLang loads it through its plugin entry point.
inline constexpr const char* kPluginPackage = "lemonade-sglang-rocm";
inline constexpr const char* kPluginEntryPoint = "lemonade_sglang_rocm";

// A complete, hash-pinned SGLang environment for one GPU target, as written by
// sglang-build next to its wheels and checked by tools/sglang_rocm_profile.py.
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
    bool local = false;  // supplied from a local file or wheel directory
};

// A wheel directory holds this file next to the wheels it names.
inline constexpr const char* kLocalProfileFile = "lemonade-profile.json";

// GPU targets this release installs. gfx942/gfx950 builds exist upstream but
// have no verified dependency set yet.
const std::vector<std::string>& supported_targets();

// Throw std::invalid_argument naming the first violated rule. A local profile
// may name wheels by file:// URL or by a bare file name relative to its
// directory; a built-in one is https only.
Profile parse_profile(const nlohmann::json& profile, bool local);

// "<pin>-<target>-<12 hex of digest>", with "local-" before the digest for a
// local profile. Starting with "<pin>-" keeps it a match for the version pin.
std::string installed_id(const std::string& pin, const Profile& profile);

// The profile to install for `target`, or why there is none. A non-empty
// `local_profile_path` names a profile JSON file or a wheel directory holding
// kLocalProfileFile, and replaces the built-in profile. Bare wheel names are
// resolved against that directory and must exist with the stated size.
struct ProfileChoice {
    std::optional<Profile> profile;
    std::string unavailable_reason;
    // No profile is configured: this release pins none for the target and no
    // local one is set, as opposed to a configured profile that is broken.
    bool unpublished = false;
    // A local profile whose wheel files are not all present any more. It cannot
    // install, but its installed_id still names the environment built from it.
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

// Python run inside the new environment; prints one line starting with
// kProbePrefix followed by a JSON object.
inline constexpr const char* kProbePrefix = "LEMONADE_SGLANG_PROBE ";
const std::string& probe_script();
std::optional<nlohmann::json> parse_probe_line(const std::string& line);
void check_probe(const nlohmann::json& probe, const Profile& profile);

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
