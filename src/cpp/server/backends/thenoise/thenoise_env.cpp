#include "lemon/backends/thenoise/thenoise_env.h"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_source.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/thenoise/thenoise.h"
#include "lemon/backends/thenoise/thenoise_bundle.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/long_path.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/url_utils.h"
#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace lemon::utils;

namespace lemon {
namespace backends {
namespace thenoise {

namespace {

constexpr const char* kTag = "TheNoise";
constexpr const char* kLocalManifestVar = "LEMONADE_THENOISE_MANIFEST";
constexpr const char* kLocalDir = "thenoise-local";
constexpr long kManifestTimeoutSeconds = 60;
constexpr size_t kMaxManifestBytes = 16 * 1024 * 1024;

bool contains(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

// The manifest devices `gpu` stands for: itself, or the members of the family it names.
std::vector<std::string> matching_devices(const std::vector<std::string>& devices,
                                          const std::string& gpu) {
    if (contains(devices, gpu)) return {gpu};
    std::vector<std::string> members;
    for (const auto& device : devices) {
        if (SystemInfo::rocm_asset_family(device) == gpu) members.push_back(device);
    }
    return members;
}

bool is_supported_family(const std::string& backend, const std::string& family) {
    for (const auto& row : descriptor.support) {
        if (row.backend != backend) continue;
        for (const auto& [device, families] : row.devices) {
            if (families.count(family)) return true;
        }
    }
    return false;
}

std::string build_name(const std::string& backend) {
    const std::string platform = python_env::host_platform();
    if (platform.empty()) {
        throw std::runtime_error("thenoise:" + backend + " runs on Linux and Windows x86_64 only");
    }
    return backend + "-" + platform;
}

// A manifest file that replaces the release, for testing a build before it is
// published. It is outside the install tree, so uninstalling the backend keeps it.
fs::path local_manifest() {
    std::error_code ec;
    if (const std::string value = get_environment_variable_utf8(kLocalManifestVar); !value.empty()) {
        const fs::path path = fs::absolute(path_from_utf8(value), ec);
        return fs::is_directory(path, ec) ? path / kManifestFile : path;
    }
    const fs::path file = path_from_utf8(get_cache_dir()) / kLocalDir / kManifestFile;
    return fs::is_regular_file(file, ec) ? file : fs::path();
}

struct LocalBuild {
    std::string id;
    Build build;
    fs::path dir;
};

LocalBuild read_local_build(const fs::path& manifest, const std::string& backend,
                            const std::vector<std::string>& gpus) {
    const auto parsed = python_env::read_json(manifest);
    if (!parsed) {
        throw std::runtime_error("Local TheNoise manifest is not a readable JSON file: " +
                                 path_to_utf8(manifest));
    }
    LocalBuild local;
    local.build = parse_manifest(*parsed, build_name(backend), gpus, "");
    local.dir = manifest.parent_path();
    // "<pin>-..." counts as the pinned version, so the backend shows as up to date.
    local.id = BackendUtils::get_backend_version(descriptor.recipe, backend) + "-local-" +
               local.build.digest.substr(0, 12);
    return local;
}

Build fetch_build(const std::string& backend, const std::string& tag,
                  const std::vector<std::string>& gpus) {
    const auto asset_url = [&](const std::string& file) {
        return backend_source::release_asset_url(backend_source::kGitHub, "", kRepo, tag, file);
    };
    const auto response =
        HttpClient::get(asset_url(kManifestFile), {}, kManifestTimeoutSeconds,
                        HttpSecurityPolicy::ExternalHttpsOnly, kMaxManifestBytes);
    if (response.status_code == 404) {
        throw std::runtime_error("TheNoise release " + tag + " has no " + kManifestFile +
                                 ", which this Lemonade needs to install it; choose a newer release");
    }
    if (response.status_code != 200) {
        throw std::runtime_error("Could not download " + asset_url(kManifestFile) + ": HTTP " +
                                 std::to_string(response.status_code));
    }
    const std::string pinned =
        BackendUtils::pinned_asset_sha256(descriptor.recipe, backend, tag, kRepo, kManifestFile);
    if (!pinned.empty() && python_env::sha256_hex(response.body) != pinned) {
        throw std::runtime_error("The manifest of TheNoise release " + tag +
                                 " does not match its SHA-256 in backend_versions.json");
    }
    const json manifest = json::parse(response.body, nullptr, /*allow_exceptions=*/false);
    return parse_manifest(manifest, build_name(backend), gpus, asset_url(""));
}

// The release to install: the pinned one, or the one thenoise.<backend>_bin names.
std::string release_tag(const std::string& backend) {
    auto* manager = BackendManager::global();
    return manager ? manager->get_install_params(descriptor.recipe, backend).version
                   : BackendUtils::get_backend_version(descriptor.recipe, backend);
}

std::vector<std::string> string_list(const json& record, const char* key) {
    return record.value(key, std::vector<std::string>());
}

bool is_up_to_date(const python_env::ActiveEnv& env, const std::string& id,
                   const std::vector<std::string>& gpus) {
    const auto known = string_list(env.record, "gpus");
    return env.id == id && std::all_of(gpus.begin(), gpus.end(), [&](const std::string& gpu) {
               return contains(known, gpu);
           });
}

// The probe runs on the GPU a load selects by default. A sole GPU needs no
// selection, and a ROCr filter by its reported UUID can hide an iGPU.
python_env::EnvVars probe_device_env(const std::string& backend,
                                     const std::vector<std::string>& gpus) {
    python_env::EnvVars env;
    if (backend == "cuda") {
        BackendUtils::apply_accelerator_device_env_vars(env, kTag, backend, "");
        return env;
    }
    const auto available =
        BackendUtils::available_rocm_gpus(SystemInfoCache::get_system_info_with_cache());
    if (available.size() < 2) return env;
    for (const auto& gpu : available) {
        if (gpu.hip_index >= 0 && gpu.family == gpus.front()) {
            return BackendUtils::select_rocm_gpu("rocm" + std::to_string(gpu.hip_index), available).env;
        }
    }
    return env;
}

const std::string& probe_script() {
    static const std::string script = std::string(R"PY(import glob
import json
import os
import sys
import tempfile

# An empty cache, so that Triton's native helper has to load or compile now.
# Windows cannot delete it while it is loaded.
cache = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
os.environ["TRITON_CACHE_DIR"] = cache.name

import torch
import thenoise.api

result = {"python": sys.version.split()[0], "torch": torch.__version__,
          "hip": torch.version.hip, "cuda": torch.version.cuda}
)PY") + python_env::gpu_probe() + R"PY(
if "gpu_error" not in result:
    ones = torch.ones(64, 64, device="cuda")
    assert (ones @ ones)[0, 0].item() == 64
    from triton.runtime.driver import driver

    result["triton_target"] = str(driver.active.get_current_target())
    # Triton creates the helper's directory either way.
    built = any(files for _, _, files in os.walk(cache.name))
    result["triton_helper"] = "compiled" if built else "prebuilt"
line = json.dumps(result)
print("TheNoise environment:", line, flush=True)
with open(sys.argv[1], "w", encoding="utf-8") as out:
    out.write(line + "\n")
)PY";
    return script;
}

void check_probe(const json& probe, const Build& build) {
    if (!probe.is_object()) throw std::runtime_error("TheNoise environment probe wrote no result");
    if (probe.contains("gpu_error")) {
        throw std::runtime_error("PyTorch cannot use the GPU: " + probe.value("gpu_error", "") +
                                 ". See 'TheNoise environment' in the server log for device access.");
    }
    const std::string gpu = probe.value("gpu", "");
    if (!build.devices.empty() && !contains(build.devices, gpu.substr(0, gpu.find(':')))) {
        throw std::runtime_error("PyTorch runs on " + gpu +
                                 ", for which no wheels are installed; another GPU hides the intended one");
    }
}

void build_env(const std::string& backend, const std::string& id, const Build& build,
               const std::vector<std::string>& gpus, DownloadProgressCallback progress_cb) {
    python_env::EnvPlan plan;
    plan.product = kTag;
    plan.id = id;
    plan.label = "thenoise:" + backend;
    plan.python = build.python;
    plan.min_glibc = build.min_glibc;
    plan.packages = build.packages;
    plan.probe_script = probe_script();
    plan.probe_env = [&](const fs::path& env_dir) {
        auto env = runtime_env(backend, env_dir, build.launch);
        const auto device = probe_device_env(backend, gpus);
        env.insert(env.end(), device.begin(), device.end());
        return env;
    };
    plan.check_probe = [&](const std::string& line) {
        const json probe = json::parse(line, nullptr, /*allow_exceptions=*/false);
        check_probe(probe, build);
        return json{{"gpus", gpus}, {"devices", build.devices}, {"launch", build.launch},
                    {"probe", probe}};
    };
    python_env::InstallProgress progress(std::move(progress_cb), python_env::kBuildSteps,
                                         python_env::download_bytes(build.packages));
    // The caller has already found the active environment, if any, to be stale.
    python_env::build_env(env_layout(backend), plan, /*force=*/true, progress);
}

void remove_old_bundle(const std::string& backend) {
    if (old_bundle_launcher(backend).empty()) return;
    LOG(INFO, kTag) << "Removing the release bundle of an older Lemonade" << std::endl;
    const python_env::Layout layout = env_layout(backend);
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(layout.root, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        if (path != layout.envs() && path != layout.active_file() && path != layout.version_file() &&
            path != layout.lock_file()) {
            files.push_back(path);
        }
    }
    for (const auto& path : files) {
        remove_all_retrying(path, ec);
        if (ec) {
            LOG(WARNING, kTag) << "Could not remove " << path_to_utf8(path) << ": " << ec.message()
                               << std::endl;
        }
    }
}

}  // namespace

Build parse_manifest(const json& manifest, const std::string& name,
                     const std::vector<std::string>& gpus, const std::string& base_url) {
    static const std::string what = "TheNoise manifest";
    if (!manifest.is_object()) throw std::invalid_argument(what + ": not a JSON object");
    try {
        if (const auto& version = manifest.at("schema_version"); version != 1) {
            throw std::invalid_argument(what + ": has format " + version.dump() +
                                        ", which needs a newer Lemonade");
        }
        const auto found = manifest.at("builds").find(name);
        if (found == manifest.at("builds").end()) {
            throw std::invalid_argument(what + ": has no build " + name);
        }
        const json& source = *found;

        Build build;
        build.python = source.at("python").get<std::string>();
        build.min_glibc = source.value("min_glibc", "");
        build.launch = {{"env", source.at("env").get<std::map<std::string, std::string>>()},
                        {"library_dirs", string_list(source, "library_dirs")}};

        json packages = source.at("packages");
        if (!gpus.empty()) {
            const json& devices = source.at("devices");
            std::vector<std::string> published;
            for (const auto& [device, unused] : devices.items()) published.push_back(device);
            for (const auto& gpu : gpus) {
                const auto matches = matching_devices(published, gpu);
                if (matches.empty() && build.devices.empty()) {
                    throw std::invalid_argument(what + ": has no wheels for " + gpu);
                }
                for (const auto& device : matches) {
                    if (contains(build.devices, device)) continue;
                    build.devices.push_back(device);
                    for (const auto& package : devices.at(device)) {
                        // Devices share the wheels of their family.
                        if (std::find(packages.begin(), packages.end(), package) == packages.end()) {
                            packages.push_back(package);
                        }
                    }
                }
            }
        }
        // The order of the host's GPUs does not change the environment.
        std::sort(build.devices.begin(), build.devices.end());
        std::sort(packages.begin(), packages.end());
        build.digest = python_env::sha256_hex(
            json{build.python, build.launch, build.devices, packages}.dump());
        if (!base_url.empty()) {
            for (auto& package : packages) {
                const auto url = package.at("url").get<std::string>();
                if (url.find(':') == std::string::npos) package["url"] = base_url + url_encode(url);
            }
        }
        build.packages = python_env::parse_wheels(packages, base_url.empty(), what);
        if (!python_env::find_wheel(build.packages, "thenoise")) {
            throw std::invalid_argument(what + ": names no thenoise wheel");
        }
        return build;
    } catch (const json::exception& e) {
        throw std::invalid_argument(what + ": " + e.what());
    }
}

std::vector<std::string> host_gpus(const std::string& backend) {
    if (backend != "rocm") return {};
    // The GPU a load selects by default comes first.
    std::vector<std::string> gpus = {SystemInfo::get_rocm_arch()};
    if (!is_supported_family(backend, SystemInfo::rocm_asset_family(gpus.front()))) {
        throw std::runtime_error("thenoise:rocm needs a supported AMD GPU");
    }
    for (const auto& gpu :
         BackendUtils::available_rocm_gpus(SystemInfoCache::get_system_info_with_cache())) {
        if (is_supported_family(backend, SystemInfo::rocm_asset_family(gpu.family)) &&
            !contains(gpus, gpu.family)) {
            gpus.push_back(gpu.family);
        }
    }
    return gpus;
}

bool uses_own_build(const std::string& backend) {
    return looks_like_path(BackendUtils::get_bin_config_value(descriptor.recipe, backend));
}

python_env::Layout env_layout(const std::string& backend) {
    return {path_from_utf8(BackendUtils::get_install_directory(descriptor.recipe, backend))};
}

std::optional<python_env::ActiveEnv> usable_env(const std::string& backend) {
    auto active = python_env::read_active_env(env_layout(backend));
    if (!active || backend != "rocm") return active;
    const auto devices = string_list(active->record, "devices");
    return matching_devices(devices, SystemInfo::get_rocm_arch()).empty() ? std::nullopt : active;
}

fs::path old_bundle_launcher(const std::string& backend) {
    const fs::path root = env_layout(backend).root;
#ifdef _WIN32
    const fs::path launcher = root / descriptor.binary;
#else
    const fs::path launcher = root / "bin" / descriptor.binary;
#endif
    std::error_code ec;
    return fs::is_regular_file(launcher, ec) ? launcher : fs::path();
}

std::optional<std::string> local_env_id(const std::string& backend) {
    const fs::path manifest = local_manifest();
    if (manifest.empty()) return std::nullopt;
    return read_local_build(manifest, backend, host_gpus(backend)).id;
}

python_env::EnvVars runtime_env(const std::string& backend, const fs::path& env_dir,
                                const json& launch) {
    python_env::EnvVars env;
    for (const auto& [name, value] : launch.at("env").items()) {
        env.emplace_back(name, value.get<std::string>());
    }
#ifdef _WIN32
    (void)backend;
    std::vector<std::string> path;
    if (const auto site = python_env::site_packages(env_dir)) {
        for (const auto& dir : string_list(launch, "library_dirs")) {
            path.push_back(path_to_utf8(normalized_absolute(*site / path_from_utf8(dir))));
        }
    }
    path.push_back(path_to_utf8(python_env::env_python(env_dir).parent_path()));
    path.push_back(get_environment_variable_utf8("PATH"));
    env.emplace_back("PATH", thenoise_bundle::join_path_list(path));
#else
    if (backend == "rocm") python_env::append_rocm_env(env, env_dir);
#endif
    return env;
}

void install_env(const std::string& backend, bool force, DownloadProgressCallback progress_cb) {
    const auto report_ready = [&] {
        python_env::InstallProgress(progress_cb, python_env::kBuildSteps, 0)
            .complete("thenoise:" + backend);
    };
    if (uses_own_build(backend)) {
        report_ready();
        return;
    }
    (void)build_name(backend);
    if (backend == "rocm" && needs_gfx1151_cwsr_fix()) {
        throw std::runtime_error(std::string("thenoise:rocm needs a Linux kernel with the gfx1151 "
                                             "CWSR fix; see ") + kGfx1151CwsrGuideUrl);
    }

    const auto current = usable_env(backend);
    try {
        const auto gpus = host_gpus(backend);
        const fs::path manifest = local_manifest();
        std::optional<LocalBuild> local;
        if (!manifest.empty()) local = read_local_build(manifest, backend, gpus);
        const std::string id = local ? local->id : release_tag(backend);

        if (force || !current || !is_up_to_date(*current, id, gpus)) {
            if (const auto* cfg = RuntimeConfig::global(); cfg && cfg->offline()) {
                throw std::runtime_error("Cannot install thenoise:" + backend + ": offline mode");
            } else if (cfg && cfg->no_fetch_executables()) {
                throw std::runtime_error("Fetching executable artifacts is disabled for thenoise:" +
                                         backend);
            }
            if (local) python_env::resolve_local_wheels(local->build.packages, local->dir);
            build_env(backend, id, local ? local->build : fetch_build(backend, id, gpus), gpus,
                      progress_cb);
        }
        remove_old_bundle(backend);
    } catch (const python_env::InstallCancelled&) {
        throw;
    } catch (const std::exception& e) {
        if (force || (!current && old_bundle_launcher(backend).empty())) throw;
        LOG(WARNING, kTag) << "Using the installed thenoise:" << backend << ": " << e.what()
                           << std::endl;
    }
    report_ready();
}

}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
