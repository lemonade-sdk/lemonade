#include "lemon/backends/locked_profile.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <system_error>

#ifdef __GLIBC__
#include <gnu/libc-version.h>
#endif

#include "lemon/error_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/path_utils.h"
#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::utils;

namespace lemon {
namespace backends {
namespace python_env {

namespace {

constexpr int kInstallSteps = 4;
constexpr int kProbeTimeoutSeconds = 900;

void require_glibc(const ProfileNaming& naming, const LockedProfile& profile) {
    if (profile.min_glibc.empty()) return;
#ifdef __GLIBC__
    const std::string host = gnu_get_libc_version();
    if (version_at_least(host, profile.min_glibc)) return;
    throw std::runtime_error("This " + naming.product + " build needs glibc " + profile.min_glibc +
                             " or newer; the system has " + host);
#else
    throw std::runtime_error("This " + naming.product + " build needs glibc " + profile.min_glibc);
#endif
}

// Whether `host` has an environment to build; false when the active one serves
// on. Throws when neither is possible, before anything is downloaded.
bool needs_install(const ProfileNaming& naming, const HostEnv& host, bool force) {
    if (host.target == "gfx1151" && needs_gfx1151_cwsr_fix()) {
        throw std::runtime_error(naming.backend + " needs a Linux kernel with the gfx1151 CWSR fix; see " +
                                 kGfx1151CwsrGuideUrl);
    }
    const auto active = usable_env(host);
    if (!host.choice.profile) {
        if (force || !active) throw std::runtime_error(host.choice.unavailable_reason);
        LOG(WARNING, naming.product) << "Using installed environment " << active->id << "; "
                                     << host.choice.unavailable_reason << std::endl;
        return false;
    }
    require_glibc(naming, *host.choice.profile);

    const auto* cfg = RuntimeConfig::global();
    if (!cfg || !(cfg->offline() || cfg->no_fetch_executables())) return true;
    if (!force && active && active->id.rfind(host.pin + "-" + host.target + "-", 0) == 0) {
        const std::string id = installed_id(host.pin, *host.choice.profile);
        if (active->id != id) {
            LOG(WARNING, naming.product) << "Using installed environment " << active->id
                                         << " instead of " << id << ": fetching is disabled" << std::endl;
        }
        return false;
    }
    throw std::runtime_error(cfg->offline()
                                 ? "Cannot install " + naming.backend + ": offline mode"
                                 : "Fetching executable artifacts is disabled for " + naming.backend);
}

}  // namespace

// ---------------------------------------------------------------------------
// Profiles

void fail_profile(const ProfileNaming& naming, const std::string& message) {
    throw std::invalid_argument(naming.product + " profile: " + message);
}

std::string profile_string(const ProfileNaming& naming, const json& object, const char* key,
                           const std::string& where) {
    if (!object.contains(key) || !object[key].is_string() || object[key].get<std::string>().empty()) {
        fail_profile(naming, where + " needs a non-empty string '" + key + "'");
    }
    return object[key].get<std::string>();
}

const LockedWheel& require_wheel(const ProfileNaming& naming, const LockedProfile& profile,
                                 const std::string& name, const std::string& expected) {
    const LockedWheel* wheel = find_wheel(profile.packages, name);
    if (!wheel) fail_profile(naming, "missing required package " + name);
    if (wheel->version != expected) {
        fail_profile(naming, name + " " + wheel->version + " does not match expect " + expected);
    }
    return *wheel;
}

void parse_locked_profile(const ProfileNaming& naming, const json& j, bool local,
                          const std::vector<std::string>& targets, LockedProfile& profile) {
    if (!j.is_object()) fail_profile(naming, "expected a JSON object");
    if (!j.contains("schema_version") || !j["schema_version"].is_number_integer() ||
        j["schema_version"] != 1) {
        fail_profile(naming, "schema_version must be 1");
    }

    profile.local = local;
    profile.label = profile_string(naming, j, "id", "profile");
    profile.target = profile_string(naming, j, "target", "profile");
    profile.python = profile_string(naming, j, "python", "profile");
    if (j.contains("min_glibc")) {
        static const std::regex glibc_re(R"(^\d+\.\d+$)");
        if (!j["min_glibc"].is_string() ||
            !std::regex_match(j["min_glibc"].get<std::string>(), glibc_re)) {
            fail_profile(naming, "min_glibc must be a version such as 2.39");
        }
        profile.min_glibc = j["min_glibc"].get<std::string>();
    }
    if (std::find(targets.begin(), targets.end(), profile.target) == targets.end()) {
        fail_profile(naming,
                     "target '" + profile.target + "' is not supported by this Lemonade release");
    }
    static const std::regex python_re(R"(^3\.\d+\.\d+$)");
    if (!std::regex_match(profile.python, python_re)) {
        fail_profile(naming, "python must be an exact CPython version such as 3.12.13");
    }

    if (!j.contains("expect") || !j["expect"].is_object()) {
        fail_profile(naming, "missing 'expect' object");
    }
    profile.torch_version = profile_string(naming, j["expect"], "torch", "expect");

    if (!j.contains("packages")) fail_profile(naming, "packages must be a non-empty array");
    profile.packages =
        parse_wheels(j["packages"], local, naming.product + " profile", require_rocm_wheel);
    require_wheel(naming, profile, "torch", profile.torch_version);

    profile.digest = sha256_hex(j.dump());
}

std::string installed_id(const std::string& pin, const LockedProfile& profile) {
    return pin + "-" + profile.target + "-" + (profile.local ? "local-" : "") +
           profile.digest.substr(0, 12);
}

std::string local_profile_path(const ProfileNaming& naming) {
    const char* value = std::getenv(naming.local_env.c_str());
    if (value && *value) return value;
    // Outside the install tree, so uninstalling the backend keeps it.
    std::error_code ec;
    const fs::path dir = path_from_utf8(get_cache_dir()) / naming.local_dir;
    return fs::is_regular_file(dir / kLocalProfileFile, ec) ? path_to_utf8(dir) : "";
}

ProfileSource find_profile(const ProfileNaming& naming, const json& resource,
                           const std::string& target, const std::string& local_path) {
    ProfileSource source;
    if (!local_path.empty()) {
        std::error_code ec;
        fs::path file = fs::absolute(path_from_utf8(local_path), ec);
        if (fs::is_directory(file, ec)) file /= kLocalProfileFile;
        source.dir = file.parent_path();
        source.origin = "Local " + naming.product + " profile " + path_to_utf8(file);
        source.json = read_json(file);
        if (!source.json) {
            source.unavailable_reason = "Local " + naming.product +
                                        " profile is not a readable JSON file: " + path_to_utf8(file);
        }
        return source;
    }

    source.origin = "Built-in " + naming.product + " profile";
    const json* entry = nullptr;
    if (resource.contains("targets") && resource["targets"].is_object() &&
        resource["targets"].contains(target)) {
        entry = &resource["targets"][target];
    }
    if (!entry) {
        source.unavailable_reason = naming.backend + " has no profile for " + target;
        source.unpublished = true;
        return source;
    }
    if (entry->contains("profile") && !(*entry)["profile"].is_null()) {
        source.json = (*entry)["profile"];
        return source;
    }

    source.unpublished = true;
    std::string reason =
        "No published " + naming.product + " ROCm build is pinned for " + target + " yet";
    if (entry->contains("missing") && (*entry)["missing"].is_array()) {
        std::string missing;
        for (const auto& item : (*entry)["missing"]) {
            if (!item.is_string()) continue;
            missing += (missing.empty() ? "" : "; ") + item.get<std::string>();
        }
        if (!missing.empty()) reason += ". Missing: " + missing;
    }
    source.unavailable_reason = reason + ". To install " + naming.build_hint + ", copy it to the " +
                                naming.local_dir + " folder of the Lemonade cache or set " +
                                naming.local_env + " to it; see " + naming.guide_url;
    return source;
}

std::optional<ActiveEnv> usable_env(const HostEnv& host) {
    if (host.layout.root.empty()) return std::nullopt;
    auto active = read_active_env(host.layout);
    if (!active) return std::nullopt;
    const bool serves = host.choice.profile
                            ? active->id.find("-" + host.target + "-") != std::string::npos
                            : active_env_serves(host.choice, active->id, host.pin, host.target);
    return serves ? active : std::nullopt;
}

// ---------------------------------------------------------------------------
// Environment probe

std::string probe_script(const std::string& prefix, const std::string& checks) {
    static const std::string prelude = R"PY(import glob
import importlib.metadata as metadata
import json
import os
import re
import sys

result = {"python": sys.version.split()[0]}
dists = {}
for dist in metadata.distributions():
    name = dist.metadata["Name"]
    if name:
        dists[re.sub(r"[-_.]+", "-", name).lower()] = dist.version
result["cuda_dists"] = sorted(
    n for n in dists if n.startswith(("nvidia-", "cuda-", "cupy-cuda"))
)
import torch

result["torch"] = torch.__version__
result["hip"] = torch.version.hip
result["cuda"] = torch.version.cuda
)PY";
    static const std::string epilogue = R"PY(
# is_available() can return False without exposing the HIP initialization error.
result["gpu"] = None
try:
    torch.cuda.init()
    result["gpu"] = torch.cuda.get_device_properties(0).gcnArchName
except Exception as error:
    result["gpu_error"] = f"{type(error).__name__}: {error}"
    keys = ("ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES", "CUDA_VISIBLE_DEVICES",
            "GPU_DEVICE_ORDINAL", "HSA_OVERRIDE_GFX_VERSION")
    result["visibility"] = {key: os.environ[key] for key in keys if key in os.environ}
    nodes = ["/dev/kfd", *sorted(glob.glob("/dev/dri/renderD*"))]
    result["device_access"] = {}
    for node in nodes:
        try:
            fd = os.open(node, os.O_RDWR | os.O_CLOEXEC)
        except OSError as exc:
            result["device_access"][node] = str(exc)
        else:
            os.close(fd)
            result["device_access"][node] = "ok"
print(line_prefix + json.dumps(result), flush=True)
with open(sys.argv[1], "w", encoding="utf-8") as out:
    out.write(line_prefix + json.dumps(result) + "\n")
)PY";
    return prelude + "line_prefix = " + json(prefix).dump() + "\n" + checks + epilogue;
}

std::optional<json> parse_probe_line(const std::string& prefix, const std::string& line) {
    if (line.rfind(prefix, 0) != 0) return std::nullopt;
    try {
        json parsed = json::parse(line.substr(prefix.size()));
        if (parsed.is_object()) return parsed;
    } catch (const json::exception&) {
    }
    return std::nullopt;
}

std::string ProbeCheck::text(const char* key) const {
    return probe_.contains(key) && probe_[key].is_string() ? probe_[key].get<std::string>()
                                                           : std::string("(none)");
}

void ProbeCheck::require(bool ok, const std::string& message) const {
    if (!ok) {
        throw std::runtime_error(naming_.product + " environment check failed: " + message);
    }
}

void ProbeCheck::require_version(const char* key, const std::string& label,
                                 const std::string& expected) const {
    require(text(key) == expected, label + " " + text(key) + ", expected " + expected);
}

void ProbeCheck::require_rocm_torch(const LockedProfile& profile) const {
    require_version("python", "Python", profile.python);
    require_version("torch", "torch", profile.torch_version);
    require(probe_.value("cuda", json()).is_null(), "torch is a CUDA build (" + text("cuda") + ")");
    require(text("hip") != "(none)", "torch is not a ROCm build");
    require(probe_.contains("cuda_dists") && probe_["cuda_dists"].is_array() &&
                probe_["cuda_dists"].empty(),
            "CUDA packages installed: " + probe_.value("cuda_dists", json::array()).dump());
}

void ProbeCheck::require_gpu(const LockedProfile& profile, const std::string& probe_name) const {
    if (probe_.contains("gpu_error")) {
        throw std::runtime_error(naming_.product + " HIP initialization failed: " +
                                 text("gpu_error") + ". See " + probe_name +
                                 " for device access and visibility.");
    }
    const std::string gpu = text("gpu");
    require(SystemInfo::rocm_asset_family(gpu.substr(0, gpu.find(':'))) == profile.target,
            "torch sees GPU " + gpu + ", expected " + profile.target);
}

// ---------------------------------------------------------------------------
// Install and use

void require_supported_host(const ProfileNaming& naming) {
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
    (void)naming;
#else
    throw std::runtime_error(naming.backend + " runs on Linux x86_64 only");
#endif
}

InstallParams wheel_install_params(const HostEnv& host, const std::string& package) {
    if (!host.choice.profile) throw std::runtime_error(host.choice.unavailable_reason);
    const LockedWheel* wheel = find_wheel(host.choice.profile->packages, package);
    if (!wheel) throw std::runtime_error("The profile has no " + package + " wheel");
    InstallParams params;
    params.filename = wheel->url.substr(wheel->url.rfind('/') + 1);
    params.url = wheel->url;
    return params;
}

void install_profile(const ProfileNaming& naming, const HostEnv& host, const EnvProbe& env_probe,
                     bool force, DownloadProgressCallback progress_cb) {
    if (!needs_install(naming, host, force)) {
        InstallProgress(progress_cb, kInstallSteps, 0).complete(naming.backend);
        return;
    }
    const std::string& tag = naming.product;
    const LockedProfile& profile = *host.choice.profile;
    if (profile.local) {
        LOG(INFO, tag) << "Installing local " << tag << " profile " << profile.label << std::endl;
    }
    const std::string id = installed_id(host.pin, profile);
    const UvPin uv_pin = shipped_uv_pin();
    const SharedTools tools = shared_tools();
    InstallProgress progress(std::move(progress_cb), kInstallSteps, download_bytes(profile.packages));
    fs::path uv;

    InstallSteps steps;
    steps.create_env = [&](const fs::path& env_dir) {
        uv = ensure_uv(tools, uv_pin, progress, 1, tag);
        const std::string file = "Python " + profile.python;
        progress.step(2, file, 5);
        create_venv(uv, tools, env_dir, profile.python, progress.heartbeat(2, file, 5), tag);
    };
    steps.install_packages = [&](const fs::path& env_dir) {
        const std::string file =
            std::to_string(profile.packages.size()) + " wheels for " + profile.label;
        progress.step(3, file, 15);
        install_wheels(uv, tools, env_dir, profile.packages, progress.heartbeat(3, file, 15), tag);
    };
    steps.validate = [&](const fs::path& env_dir) {
        const std::string file = "Checking the " + tag + " environment";
        progress.step(4, file, 90);
        pip_check(uv, tools, env_dir, progress.heartbeat(4, file, 90), tag);

        const fs::path result = env_dir / "probe-result.txt";
        run_step(env_python(env_dir), {"-I", "-c", env_probe.script, path_to_utf8(result)},
                 env_probe.env(env_dir), env_dir, progress.heartbeat(4, file, 92),
                 tag + " environment probe", tag, kProbeTimeoutSeconds);
        std::optional<json> probe;
        std::ifstream result_file(result);
        for (std::string line; std::getline(result_file, line);) {
            if (auto parsed = parse_probe_line(env_probe.prefix, line)) probe = std::move(parsed);
        }
        if (!probe) {
            throw std::runtime_error(tag + " environment probe wrote no result");
        }
        env_probe.check(*probe);
        // The probe may exit between two heartbeats after a cancel.
        progress.step(4, file, 99);
        return json{{"profile", profile.label}, {"local", profile.local}, {"probe", *probe}};
    };

    const auto outcome = install_env(host.layout, id, force, steps);
    LOG(INFO, tag) << (outcome == InstallOutcome::Installed ? "Installed " : "Already installed: ")
                   << id << std::endl;
    progress.complete(naming.backend);
}

std::unique_ptr<FileLock> hold_env(const ProfileNaming& naming, const fs::path& env_dir) {
    std::unique_ptr<FileLock> lock;
    try {
        lock = FileLock::try_acquire(env_dir / kInUseLock, false);
    } catch (const std::runtime_error& e) {
        throw ConfigurationException(e.what());
    }
    if (!lock) {
        throw ConfigurationException("The " + naming.product + " environment " +
                                     path_to_utf8(env_dir) +
                                     " is being replaced; load the model again");
    }
    return lock;
}

void append_rocm_env(EnvVars& env, const fs::path& env_dir) {
    // The ROCm wheels resolve libraries through RUNPATH, which LD_LIBRARY_PATH
    // overrides, and tools such as rocminfo are found through PATH, ROCM_PATH and
    // then /opt/rocm. Pin all of them to the environment's SDK.
#ifdef _WIN32
    constexpr const char* kPathSeparator = ";";
#else
    constexpr const char* kPathSeparator = ":";
#endif
    std::string path = path_to_utf8(env_python(env_dir).parent_path());
    if (const char* inherited = std::getenv("PATH"); inherited && *inherited) {
        path += std::string(kPathSeparator) + inherited;
    }
    env.emplace_back("PATH", path);
    env.emplace_back("LD_LIBRARY_PATH", "");
    if (const auto core = rocm_sdk_core_root(env_dir)) {
        env.emplace_back("ROCM_PATH", path_to_utf8(*core));
        env.emplace_back("ROCM_HOME", path_to_utf8(*core));
    }
}

// ---------------------------------------------------------------------------
// State

HostEnv LockedEnvOps::host_or_error(const std::string& backend) const {
    try {
        return host_env(backend);
    } catch (const std::exception& e) {
        HostEnv host;
        host.choice.unavailable_reason = e.what();
        return host;
    }
}

BackendOps::InstallCheck LockedEnvOps::check_install(const std::string& backend,
                                                     bool binary_found) const {
    if (!installs_env(backend)) return BackendOps::check_install(backend, binary_found);
    const HostEnv host = host_or_error(backend);
    if (usable_env(host)) return {true, ""};
    return {false, host.choice.unavailable_reason};
}

std::string LockedEnvOps::resolve_version(const std::string& backend,
                                          const std::string& file_version) const {
    if (!installs_env(backend)) return BackendOps::resolve_version(backend, file_version);
    const auto active = usable_env(host_or_error(backend));
    return active ? active->id : file_version;
}

std::optional<std::string> LockedEnvOps::expected_install_version(const std::string& backend) const {
    if (!installs_env(backend)) return std::nullopt;
    const HostEnv host = host_or_error(backend);
    const auto& profile = host.choice.profile ? host.choice.profile : host.choice.unresolved;
    if (!profile) return std::nullopt;
    return installed_id(host.pin, *profile);
}

// Keeps a backend that cannot be installed yet listed, with the reason and a
// guide, instead of disappearing as unsupported.
std::optional<BackendOps::UnavailableState> LockedEnvOps::classify_unavailable(
    const std::string& backend, const std::string& install_error,
    const std::string& default_install_command) const {
    if (!installs_env(backend)) {
        return BackendOps::classify_unavailable(backend, install_error, default_install_command);
    }
    if (!install_error.empty() && needs_gfx1151_cwsr_fix()) {
        return UnavailableState{"action_required", install_error, kGfx1151CwsrGuideUrl, false};
    }
    const HostEnv host = host_or_error(backend);
    if (host.choice.profile) return std::nullopt;
    return UnavailableState{"action_required", host.choice.unavailable_reason,
                            profile_naming().guide_url, false};
}

}  // namespace python_env
}  // namespace backends
}  // namespace lemon
