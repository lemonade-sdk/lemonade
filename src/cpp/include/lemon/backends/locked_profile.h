#pragma once

// Locked profiles: which wheels a Python backend on ROCm Torch installs for one
// GPU target, and the install and checks that follow from them. A backend
// derives its own profile from LockedProfile, adding the versions it pins, and
// supplies the part of the environment probe only it can check.

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace python_env {

// How a backend's profiles are named in messages, on disk and in the environment.
struct ProfileNaming {
    std::string product;     // "SGLang"
    std::string backend;     // "sglang:rocm"
    std::string local_dir;   // folder of the cache directory holding a local build
    std::string local_env;   // variable naming a local build elsewhere
    std::string build_hint;  // what a build directory is, "an sglang-build wheel directory"
    std::string guide_url;
};

struct LockedProfile {
    std::string label;
    std::string target;
    std::string python;
    std::string torch_version;
    std::string min_glibc;  // empty when the profile states no floor
    std::vector<LockedWheel> packages;
    std::string digest;  // SHA-256 of the canonical profile JSON
    bool local = false;
};

inline constexpr const char* kLocalProfileFile = "lemonade-profile.json";

// Throws std::invalid_argument prefixed with "<product> profile: ".
[[noreturn]] void fail_profile(const ProfileNaming& naming, const std::string& message);
std::string profile_string(const ProfileNaming& naming, const nlohmann::json& object,
                           const char* key, const std::string& where);

// Reads what every profile has into `profile` and applies the rules for ROCm
// wheels. Only a local profile may name wheels by file:// URL or by a file name
// in its directory. Throws std::invalid_argument naming the first violated rule.
void parse_locked_profile(const ProfileNaming& naming, const nlohmann::json& json, bool local,
                          const std::vector<std::string>& targets, LockedProfile& profile);

// The wheel `name`, which must have the version `expected`.
const LockedWheel& require_wheel(const ProfileNaming& naming, const LockedProfile& profile,
                                 const std::string& name, const std::string& expected);

// "<pin>-<target>-<12 hex of digest>", with "local-" before the digest for a
// local profile. Starting with "<pin>-" keeps it a match for the version pin.
std::string installed_id(const std::string& pin, const LockedProfile& profile);

// The local build to install instead of the built-in profile: the path in
// `local_env`, else `local_dir` when it holds a profile, else empty.
std::string local_profile_path(const ProfileNaming& naming);

template <typename Profile>
struct ProfileChoice {
    std::optional<Profile> profile;
    std::string unavailable_reason;
    // Nothing is configured, as opposed to a configured profile that is broken.
    bool unpublished = false;
    // Its wheels are gone, but its installed_id still names the environment
    // built from it.
    std::optional<Profile> unresolved;
};

// The profile JSON that applies to `target`, before the backend parses it.
struct ProfileSource {
    std::optional<nlohmann::json> json;
    std::filesystem::path dir;  // of a local profile
    std::string origin;         // for messages
    std::string unavailable_reason;
    bool unpublished = false;
};
ProfileSource find_profile(const ProfileNaming& naming, const nlohmann::json& resource,
                           const std::string& target, const std::string& local_path);

// A non-empty `local_path`, a profile JSON or a directory holding
// kLocalProfileFile, replaces the built-in profile.
template <typename Profile>
ProfileChoice<Profile> choose_profile(const ProfileNaming& naming, const nlohmann::json& resource,
                                      const std::string& target, const std::string& local_path,
                                      Profile (*parse)(const nlohmann::json&, bool local)) {
    const ProfileSource source = find_profile(naming, resource, target, local_path);
    ProfileChoice<Profile> choice;
    choice.unavailable_reason = source.unavailable_reason;
    choice.unpublished = source.unpublished;
    if (!source.json) return choice;
    try {
        Profile profile = parse(*source.json, !local_path.empty());
        if (profile.target != target) {
            choice.unavailable_reason = source.origin + " is for " + profile.target +
                                        ", but the selected GPU is " + target;
            return choice;
        }
        if (profile.local) {
            try {
                resolve_local_wheels(profile.packages, source.dir);
            } catch (const std::invalid_argument& e) {
                choice.unavailable_reason = e.what();
                choice.unresolved = std::move(profile);
                return choice;
            }
        }
        choice.profile = std::move(profile);
    } catch (const std::invalid_argument& e) {
        choice.unavailable_reason = e.what();
    }
    return choice;
}

// Whether the active environment may serve although `choice` cannot install:
// when no profile is configured and it was built for the same pin and target,
// or when it was built from exactly the profile whose wheels are gone.
template <typename Profile>
bool active_env_serves(const ProfileChoice<Profile>& choice, const std::string& active_id,
                       const std::string& pin, const std::string& target) {
    if (active_id.empty()) return false;
    if (choice.unresolved) return active_id == installed_id(pin, *choice.unresolved);
    return choice.unpublished && active_id.rfind(pin + "-" + target + "-", 0) == 0;
}

// A backend's locked environment on this host.
struct HostEnv {
    Layout layout;
    std::string pin;     // the backend's version in backend_versions.json
    std::string target;  // of the GPU it runs on
    ProfileChoice<LockedProfile> choice;
};

template <typename Profile>
HostEnv make_host_env(Layout layout, std::string pin, std::string target,
                      const ProfileChoice<Profile>& choice) {
    return {std::move(layout), std::move(pin), std::move(target),
            {choice.profile, choice.unavailable_reason, choice.unpublished, choice.unresolved}};
}

// The active environment while a load may run it, which can be older than the
// profile while an update is pending.
std::optional<ActiveEnv> usable_env(const HostEnv& host);

// ---------------------------------------------------------------------------
// Environment probe

// Python run inside a new environment. It collects what every backend checks,
// runs `checks`, which may read `dists` (normalized name to version) and `torch`
// and add to `result`, then initializes the GPU and prints `prefix` and `result`
// as JSON.
std::string probe_script(const std::string& prefix, const std::string& checks);
std::optional<nlohmann::json> parse_probe_line(const std::string& prefix, const std::string& line);

// Reads a probe's result; a failed requirement throws std::runtime_error.
class ProbeCheck {
public:
    ProbeCheck(const ProfileNaming& naming, const nlohmann::json& probe)
        : naming_(naming), probe_(probe) {}

    std::string text(const char* key) const;
    void require(bool ok, const std::string& message) const;
    void require_version(const char* key, const std::string& label,
                         const std::string& expected) const;
    // Python, Torch and its build, no CUDA packages.
    void require_rocm_torch(const LockedProfile& profile) const;
    // The GPU the environment sees belongs to the profile's target.
    void require_gpu(const LockedProfile& profile, const std::string& probe_name) const;

private:
    const ProfileNaming& naming_;
    const nlohmann::json& probe_;
};

// ---------------------------------------------------------------------------
// Install and use

struct EnvProbe {
    std::string prefix;
    std::string script;
    std::function<EnvVars(const std::filesystem::path& env_dir)> env;
    std::function<void(const nlohmann::json& probe)> check;
};

// BackendSpec::custom_install_fn of a locked environment: builds the one of
// `host`'s profile with the shared uv, probes it and makes it the active one;
// see install_env for failures and cancellation. Without a profile, or while
// fetching is disabled, an environment that may still serve is kept.
void install_profile(const ProfileNaming& naming, const HostEnv& host, const EnvProbe& probe,
                     bool force, DownloadProgressCallback progress_cb);

// BackendSpec::install_params_fn of a locked environment: the wheel `package`
// stands for all of them.
InstallParams wheel_install_params(const HostEnv& host, const std::string& package);

// Throws unless this is Linux x86_64, the only platform with locked environments.
void require_supported_host(const ProfileNaming& naming);

// Holds `env_dir` against removal for as long as a process runs from it. Throws
// ConfigurationException while the environment is being replaced, so the router
// does not unload other models to retry.
std::unique_ptr<FileLock> hold_env(const ProfileNaming& naming,
                                   const std::filesystem::path& env_dir);

// PATH, LD_LIBRARY_PATH, ROCM_PATH and ROCM_HOME for a process of `env_dir`: its
// own tools and ROCm SDK, never a system ROCm.
void append_rocm_env(EnvVars& env, const std::filesystem::path& env_dir);

// The /system-info state of a backend that installs locked environments. One
// counts as installed only while a load would run it, so a broken configured
// profile shows as action required.
class LockedEnvOps : public BackendOps {
public:
    InstallCheck check_install(const std::string& backend, bool binary_found) const override;
    std::string resolve_version(const std::string& backend,
                                const std::string& file_version) const override;
    std::optional<std::string> expected_install_version(const std::string& backend) const override;
    std::optional<UnavailableState> classify_unavailable(
        const std::string& backend, const std::string& install_error,
        const std::string& default_install_command) const override;

protected:
    virtual const ProfileNaming& profile_naming() const = 0;
    virtual HostEnv host_env(const std::string& backend) const = 0;
    // Backends for which this is false have the state of an archive install.
    virtual bool installs_env(const std::string& backend) const { return backend == "rocm"; }

private:
    HostEnv host_or_error(const std::string& backend) const;
};

}  // namespace python_env
}  // namespace backends
}  // namespace lemon
