#include "lemon/backend_manager.h"
#include "lemon/backend_version_policy.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_source.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/configured/backend_catalog.h"
#include "lemon/backends/configured/backend_spec_utils.h"
#include "lemon/backends/configured/container_execution.h"
#include "lemon/runtime_config.h"
#include "lemon/server/download_manager.h"
#include "lemon/system_info.h"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/github_api.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <lemon/utils/aixlog.hpp>
#include <map>
#include <optional>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace lemon {

namespace {

backends::PlatformInfo install_platform(const backends::BackendSpec& spec, const std::string& backend) {
    return backends::install_platform(spec, backend, {[] { return backends::native_platform().os; }, SystemInfo::get_rocm_arch});
}

std::string normalize_backend_name(const std::string& recipe, const std::string& backend) {
    if (backends::recipe_has_rocm_channels(recipe) && backend == "rocm") {
        // Map "rocm" to the appropriate channel based on config
        std::string channel = "stable";  // default to stable for now
        if (auto* cfg = RuntimeConfig::global()) {
            channel = cfg->rocm_channel_for_recipe(recipe);
        }
        return "rocm-" + channel;
    }
    return backend;
}

std::string get_backend_runtime_version(const json& backend_versions,
                                        const std::string& recipe,
                                        const std::string& backend_type) {
    const std::string runtime_key = backend_type + "-runtime";

    if (backend_versions.contains(runtime_key) &&
        backend_versions[runtime_key].is_string()) {
        return backend_versions[runtime_key].get<std::string>();
    }

    if (backend_versions.contains(recipe) &&
        backend_versions[recipe].is_object() &&
        backend_versions[recipe].contains(runtime_key) &&
        backend_versions[recipe][runtime_key].is_string()) {
        return backend_versions[recipe][runtime_key].get<std::string>();
    }

    throw std::runtime_error("backend_versions.json is missing runtime version for: " + recipe + ":" + runtime_key);
}

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return "";
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string normalize_runtime_version(const std::string& version) {
    std::string normalized = trim(version);
    if (!normalized.empty() && normalized[0] == 'v') {
        normalized.erase(0, 1);
    }
    return normalized;
}

bool runtime_version_matches_expected(const std::string& discovered_version,
                                      const std::string& expected_version) {
    const std::string discovered = normalize_runtime_version(discovered_version);
    const std::string expected = normalize_runtime_version(expected_version);

    if (discovered.empty() || expected.empty()) {
        return false;
    }

    if (discovered == expected) {
        return true;
    }

    return discovered.rfind(expected + ".", 0) == 0;
}

std::string runtime_version_major_minor(const std::string& version) {
    const std::string normalized = normalize_runtime_version(version);
    const auto first_dot = normalized.find('.');
    if (first_dot == std::string::npos) {
        return normalized;
    }
    const auto second_dot = normalized.find('.', first_dot + 1);
    if (second_dot == std::string::npos) {
        return normalized;
    }
    return normalized.substr(0, second_dot);
}

std::string read_version_file(const fs::path& version_file) {
    if (!fs::exists(version_file)) {
        return "";
    }

    std::ifstream file(version_file);
    if (!file.is_open()) {
        return "";
    }

    std::string version;
    std::getline(file, version);
    return trim(version);
}

std::string installed_backend_binary_path(const backends::BackendSpec& spec,
                                          const std::string& resolved_backend) {
    std::string external_binary = backends::BackendUtils::find_external_backend_binary(
        spec.recipe, resolved_backend);
    if (!external_binary.empty()) {
        return external_binary;
    }

    const std::string install_dir = backends::BackendUtils::get_install_directory(
        spec.recipe, resolved_backend);
    return backends::BackendUtils::find_executable_in_install_dir(
        install_dir, spec.binary);
}

void report_backend_ready(const std::string& recipe,
                          const std::string& resolved_backend,
                          DownloadProgressCallback progress_cb) {
    if (!progress_cb) {
        return;
    }

    DownloadProgress p;
    p.file = recipe + ":" + resolved_backend;
    p.file_index = 1;
    p.total_files = 1;
    p.bytes_downloaded = 0;
    p.bytes_total = 0;
    p.total_download_size = 0;
    p.percent = 100;
    p.complete = true;
    progress_cb(p);
}

std::string latest_unavailable_on_modelscope(const std::string& repo) {
    return "Cannot resolve 'latest' release for " + repo +
           ": backend_source=modelscope mirrors only pinned versions. "
           "Set the backend's *_bin to 'builtin' or a pinned version tag.";
}

// `direct_url` is set for a backend published outside GitHub. The probe is a GET,
// so it targets that host's root rather than the artifact itself.
bool backend_download_service_reachable(const std::string& direct_url) {
    const std::string source = backends::BackendUtils::effective_backend_source();
    const char* endpoint = std::getenv("MODELSCOPE_ENDPOINT");
    const std::string probe_url = direct_url.empty()
        ? backend_source::reachability_probe_url(source, endpoint ? endpoint : "")
        : backend_source::url_origin(direct_url);
    // The ModelScope site root answers with a redirect.
    return utils::HttpClient::is_reachable(
        probe_url, 2, utils::HttpSecurityPolicy::ExternalHttpsOnly, /*accept_redirect=*/true);
}

bool has_matching_system_rocm_runtime(const fs::path& rocm_root, bool resolved_explicitly,
                                      const std::string& expected_runtime_version) {
    const std::string system_version =
        backends::BackendUtils::read_rocm_version_from_root(rocm_root);

    if (resolved_explicitly) {
        // The user deliberately installed this ROCm (via ROCM_PATH or rocm-sdk).
        // Don't re-download TheRock over a patch-level difference: accept a
        // major.minor match, and accept outright when no version file is present.
        if (system_version.empty()) {
            LOG(INFO, "BackendManager")
                << "Using explicitly-selected system ROCm at " << rocm_root.string()
                << " (no version file; skipping version gate)" << std::endl;
            return true;
        }
        const bool matches =
            runtime_version_matches_expected(system_version, expected_runtime_version) ||
            runtime_version_major_minor(system_version) ==
                runtime_version_major_minor(expected_runtime_version);
        LOG(matches ? DEBUG : INFO, "BackendManager")
            << "Explicitly-selected system ROCm at " << rocm_root.string()
            << " version '" << system_version << "' vs expected '"
            << expected_runtime_version << "' -> "
            << (matches ? "match" : "mismatch") << std::endl;
        return matches;
    }

    const bool matches =
        runtime_version_matches_expected(system_version, expected_runtime_version);
    LOG(DEBUG, "BackendManager")
        << "System ROCm at " << rocm_root.string() << " version '" << system_version
        << "' vs expected '" << expected_runtime_version << "' -> "
        << (matches ? "match" : "mismatch") << std::endl;
    return matches;
}


bool backend_update_required(const std::string& recipe, const std::string& backend) {
    for (const auto& recipe_status : SystemInfo::get_all_recipe_statuses()) {
        if (recipe_status.name != recipe) {
            continue;
        }
        for (const auto& backend_status : recipe_status.backends) {
            if (backend_status.name == backend) {
                return backend_status.state == "update_required";
            }
        }
    }
    return false;
}

bool will_install_therock(const std::string& os, const json& backend_versions) {
    // TheRock is needed on Linux and Windows for ROCm stable channel.
    if (os != "linux" && os != "windows") {
        return false;
    }

    // Get TheRock version from backend_versions.json
    if (!backend_versions.contains("therock") || !backend_versions["therock"].contains("version")) {
        return false;
    }
    std::string therock_version = backend_versions["therock"]["version"].get<std::string>();
    std::string expected_rocm_version = normalize_runtime_version(therock_version);

    // Check if system ROCm matches TheRock version - if so, don't need TheRock.
    // Resolve once here and thread it through, avoiding a second rocm-sdk spawn.
    bool resolved_explicitly = false;
    const auto rocm_root = backends::BackendUtils::resolve_rocm_root(&resolved_explicitly);
    if (rocm_root &&
        has_matching_system_rocm_runtime(*rocm_root, resolved_explicitly, expected_rocm_version)) {
        LOG(DEBUG, "BackendManager")
            << "System ROCm " << expected_rocm_version
            << " matches TheRock version, skipping TheRock installation" << std::endl;
        return false;
    }

    // Get ROCm architecture
    std::string rocm_arch = SystemInfo::get_rocm_arch();
    if (rocm_arch.empty()) {
        return false;
    }

    // Check if this architecture is supported
    if (backend_versions["therock"].contains("architectures") &&
        backend_versions["therock"]["architectures"].is_array()) {
        bool arch_supported = false;
        for (const auto& arch : backend_versions["therock"]["architectures"]) {
            if (arch.is_string() && arch.get<std::string>() == rocm_arch) {
                arch_supported = true;
                break;
            }
        }
        if (!arch_supported) {
            return false;
        }
    }

    return true;
}

bool is_therock_installed_for_current_arch(const json& backend_versions) {
    if (!backend_versions.contains("therock") ||
        !backend_versions["therock"].contains("version")) {
        return false;
    }

    const std::string version = backend_versions["therock"]["version"].get<std::string>();
    const std::string rocm_arch = SystemInfo::get_rocm_arch();
    if (rocm_arch.empty()) {
        return false;
    }

    {
        auto* cfg = RuntimeConfig::global();
        std::string requested = cfg ? cfg->rocm_install_method() : "auto";
        if (requested != "auto") {
            const fs::path wheel_method =
                fs::path(backends::BackendUtils::get_therock_wheel_dir(rocm_arch, version)) / "method.txt";
            {
                std::ifstream mf(wheel_method);
                if (mf.is_open()) {
                    std::string stored;
                    std::getline(mf, stored);
                    if (stored == "wheel" && requested == "tarball") {
                        LOG(INFO, "BackendManager")
                            << "Installed ROCm runtime method (wheel) differs from "
                            << "requested method (" << requested << "); reinstall required" << std::endl;
                        return false;
                    }
                }
            }
            const fs::path tarball_method =
                fs::path(backends::BackendUtils::get_therock_install_dir(rocm_arch, version)) / "method.txt";
            {
                std::ifstream mf(tarball_method);
                if (mf.is_open()) {
                    std::string stored;
                    std::getline(mf, stored);
                    if (stored == "tarball" && requested == "wheel") {
                        LOG(INFO, "BackendManager")
                            << "Installed ROCm runtime method (tarball) differs from "
                            << "requested method (" << requested << "); reinstall required" << std::endl;
                        return false;
                    }
                }
            }
        }
    }

    const fs::path tarball_version_file =
        fs::path(backends::BackendUtils::get_therock_install_dir(rocm_arch, version)) / "version.txt";
    if (read_version_file(tarball_version_file) == version) {
        return true;
    }

    // The pip-wheel install records its own version marker in a separate tree.
    // Also require its recorded runtime dirs to still exist, so a deleted venv or
    // moved cache reinstalls instead of leaving a dead LD_LIBRARY_PATH behind.
    // Use the wheel-specific liveness check, not get_therock_lib_path(): the
    // latter falls back to the tarball layout and would report the venv alive
    // when only a tarball is present.
    const fs::path wheel_version_file =
        fs::path(backends::BackendUtils::get_therock_wheel_dir(rocm_arch, version)) / "version.txt";
    if (read_version_file(wheel_version_file) != version) {
        return false;
    }
    return backends::BackendUtils::therock_wheel_runtime_alive(rocm_arch, version);
}

void install_therock_if_needed(const std::string& os, const json& backend_versions,
                               DownloadProgressCallback progress_cb = nullptr) {
    if (!will_install_therock(os, backend_versions)) {
        return;
    }

    std::string rocm_arch = SystemInfo::get_rocm_arch();
    std::string version = backend_versions["therock"]["version"].get<std::string>();

    backends::BackendUtils::install_rocm_runtime(rocm_arch, version, progress_cb);
}

} // namespace

std::string BackendManager::canonical_backend_name(const std::string& recipe,
                                                   const std::string& backend) {
    return normalize_backend_name(recipe, backend);
}

BackendManager::BackendManager(std::shared_ptr<utils::ContainerManager> containers)
    : containers_(containers ? std::move(containers) : std::make_shared<utils::ContainerManager>()) {
    try {
        std::string config_path = utils::get_resource_path("resources/backend_versions.json");
        backend_versions_ = utils::JsonUtils::load_from_file(config_path);
    } catch (const std::exception& e) {
        LOG(WARNING, "BackendManager") << "Could not load backend_versions.json: " << e.what() << std::endl;
        backend_versions_ = json::object();
    }
}

std::string BackendManager::container_pin(const ContainerPolicy& policy) const {
    return backends::effective_container_pin(policy, backend_versions_,
        backends::BackendUtils::get_bin_config_value(policy.pin.recipe, policy.pin.backend));
}

bool BackendManager::has_container_image(const std::string& image) const { return containers_->has_image(image); }

void BackendManager::install_container_image(const std::string& image, bool force, DownloadProgressCallback progress) {
    if (!force && containers_->has_image(image)) return;
    if (auto* config = RuntimeConfig::global()) {
        if (config->offline() || config->no_fetch_executables()) throw std::runtime_error("OCI image fetch is disabled");
    }
    const auto failures = containers_->check_host();
    if (!failures.empty()) throw std::runtime_error(utils::SetupReport{failures}.text());
    containers_->pull(image, progress);
}

// Global accessor — mirrors RuntimeConfig::global(). Set once from Server's
// constructor; null when invoked from CLI tools that don't run a server.
static std::atomic<BackendManager*> s_global_backend_manager{nullptr};

void BackendManager::set_global(BackendManager* instance) {
    s_global_backend_manager.store(instance, std::memory_order_release);
}

BackendManager* BackendManager::global() {
    return s_global_backend_manager.load(std::memory_order_acquire);
}

std::string BackendManager::get_version_from_config(const std::string& recipe, const std::string& backend) {
    std::string resolved_backend = normalize_backend_name(recipe, backend);

    // The "system" backend doesn't have a version in backend_versions.json
    // because it uses a pre-installed binary from the system PATH
    if (resolved_backend == "system") {
        return "";
    }

    if (!backend_versions_.contains(recipe) || !backend_versions_[recipe].contains(resolved_backend)) {
        const auto fallback = backends::external_default_version(recipe, resolved_backend, backend_versions_);
        if (!fallback.empty()) return fallback;
    }
    if (!backend_versions_.contains(recipe) || !backend_versions_[recipe].is_object()) {
        throw std::runtime_error("backend_versions.json is missing '" + recipe + "' section");
    }
    const auto& recipe_config = backend_versions_[recipe];
    if (!recipe_config.contains(resolved_backend) || !recipe_config[resolved_backend].is_string()) {
        throw std::runtime_error("backend_versions.json is missing version for: " + recipe + ":" + resolved_backend);
    }
    return recipe_config[resolved_backend].get<std::string>();
}

// ============================================================================
// Core operations
// ============================================================================

// ============================================================================
// Install parameters
// ============================================================================

std::string BackendManager::fetch_latest_github_tag(const std::string& repo,
                                                     bool throw_on_failure) {
    if (backend_source::is_modelscope(backends::BackendUtils::effective_backend_source())) {
        // "latest" needs the GitHub API, and a tag cached from it may not be mirrored.
        if (throw_on_failure) {
            throw std::runtime_error(latest_unavailable_on_modelscope(repo));
        }
        return "";
    }
    {
        std::lock_guard<std::mutex> lock(latest_version_cache_mutex_);
        auto it = latest_version_cache_.find(repo);
        if (it != latest_version_cache_.end()) {
            return it->second;
        }
    }

    auto* cfg = RuntimeConfig::global();
    if (cfg && cfg->no_fetch_executables()) {
        if (throw_on_failure) {
            throw std::runtime_error(
                "Cannot resolve 'latest' release for " + repo
                + ": no_fetch_executables is true");
        }
        return "";
    }
    if (cfg && cfg->offline()) {
        if (throw_on_failure) {
            throw std::runtime_error(
                "Cannot resolve 'latest' release for " + repo + ": offline mode");
        }
        return "";
    }
    // Include pre-releases to handle the new release scheme of llama.cpp
    const std::string url = "https://api.github.com/repos/" + repo + "/releases?per_page=1";

    LOG(DEBUG, "BackendManager") << "Resolving 'latest' for " << repo << " via " << url << std::endl;
    utils::HttpResponse resp;
    try {
        resp = utils::github_api::get(url);
    } catch (const std::exception& e) {
        if (throw_on_failure) {
            throw std::runtime_error(
                "Failed to query GitHub for latest release of " + repo + ": " + e.what());
        }
        LOG(WARNING, "BackendManager") << "GitHub query for " << repo << " failed: " << e.what() << std::endl;
        return "";
    }
    if (resp.status_code < 200 || resp.status_code >= 300) {
        if (throw_on_failure) {
            throw std::runtime_error(
                "GitHub returned HTTP " + std::to_string(resp.status_code)
                + " when querying latest release of " + repo);
        }
        LOG(WARNING, "BackendManager") << "GitHub returned HTTP " << resp.status_code
                                       << " for " << repo << std::endl;
        return "";
    }

    std::string tag;
    try {
        auto releases = json::parse(resp.body);
        if (!releases.is_array() || releases.empty()) {
            throw std::runtime_error("expected a non-empty JSON array of releases");
        }
        tag = releases[0]["tag_name"].get<std::string>();
    } catch (const std::exception& e) {
        if (throw_on_failure) {
            throw std::runtime_error(
                "Failed to parse GitHub release response for " + repo + ": " + e.what());
        }
        LOG(WARNING, "BackendManager") << "Failed to parse GitHub response for " << repo
                                       << ": " << e.what() << std::endl;
        return "";
    }

    {
        std::lock_guard<std::mutex> lock(latest_version_cache_mutex_);
        latest_version_cache_[repo] = tag;
    }
    LOG(INFO, "BackendManager") << "Resolved 'latest' for " << repo << " -> " << tag << std::endl;
    return tag;
}

std::string BackendManager::resolve_user_version(const std::string& recipe,
                                                  const std::string& resolved_backend,
                                                  const std::string& pinned_version,
                                                  const std::string& repo) {
    auto* cfg = RuntimeConfig::global();
    if (!cfg) return pinned_version;

    std::string raw = backends::BackendUtils::get_bin_config_value(recipe, resolved_backend);

    // "" / "builtin" → use lemonade's pinned version.
    if (raw.empty() || raw == "builtin") return pinned_version;

    // Path overrides skip the install flow entirely (find_external_backend_binary
    // returns the path), so the version doesn't matter — fall back to pinned for
    // any UI/metadata callers that still touch this code path.
    if (utils::looks_like_path(raw)) return pinned_version;

    // "latest" → ask GitHub for the newest release. The lookup can be skipped
    // (offline) or fail (e.g. HTTP 504, network error); in either case fall back
    // to the binary already installed rather than refusing to load a model that
    // is otherwise ready. Only when nothing is installed do we surface an error.
    if (raw == "latest") {
        // The built-in pin of a backend published outside GitHub is already its
        // newest validated build, so honor a "latest" left over from older configs.
        if (repo.empty()) {
            LOG(WARNING, "BackendManager") << recipe << ":" << resolved_backend
                                           << " is not published on GitHub, so 'latest' uses the "
                                           << "built-in version " << pinned_version << std::endl;
            return pinned_version;
        }
        if (backend_source::is_modelscope(backends::BackendUtils::effective_backend_source())) {
            const std::string installed = read_version_file(
                fs::path(backends::BackendUtils::get_install_directory(recipe, resolved_backend)) /
                "version.txt");
            if (installed.empty()) {
                throw std::runtime_error(latest_unavailable_on_modelscope(repo));
            }
            LOG(WARNING, "BackendManager") << "backend_source=modelscope cannot resolve 'latest'; "
                                           << "reusing installed " << recipe << ":" << resolved_backend
                                           << " version " << installed << std::endl;
            return installed;
        }
        const bool offline = cfg->offline();
        // A non-throwing lookup so a transient GitHub failure becomes a fallback
        // rather than an exception. Skipped entirely when offline.
        std::string fetched = offline
            ? std::string()
            : fetch_latest_github_tag(repo, /*throw_on_failure=*/false);

        // The install directory is not version-scoped, so version.txt always
        // reflects the most recently installed binary for this (recipe, backend).
        std::string install_dir = backends::BackendUtils::get_install_directory(
            recipe, resolved_backend);
        std::string installed = read_version_file(fs::path(install_dir) / "version.txt");

        LatestPinResolution resolution =
            resolve_latest_pin(recipe, resolved_backend, offline, fetched, installed);
        if (!resolution.version.empty()) {
            if (resolution.used_installed_fallback && offline) {
                LOG(WARNING, "BackendManager") << "offline: reusing installed " << recipe
                                               << ":" << resolved_backend << " version "
                                               << resolution.version << " for 'latest'" << std::endl;
            } else if (resolution.used_installed_fallback) {
                LOG(WARNING, "BackendManager") << "could not resolve 'latest' for " << recipe
                                               << ":" << resolved_backend
                                               << "; falling back to installed version "
                                               << resolution.version << std::endl;
            }
            return resolution.version;
        }
        throw std::runtime_error(resolution.error);
    }

    // Otherwise: a bare upstream release tag (e.g. "b8664"). Pass through.
    return raw;
}

std::string BackendManager::get_or_resolve_latest_tag(const std::string& recipe,
                                                       const std::string& backend) {
    try {
        std::string resolved_backend = normalize_backend_name(recipe, backend);
        auto* spec = backends::try_get_spec_for_recipe(recipe, resolved_backend);
        if (!spec || !spec->install_params_fn) return "";
        const std::string pin_recipe = spec->pin_recipe.empty() ? recipe : spec->pin_recipe;
        std::string pinned = get_version_from_config(pin_recipe, resolved_backend);
        // First call extracts the repo for this (recipe, backend); filename
        // templating is discarded.
        auto pinned_params = spec->install_params_fn(backends::configured_install_context(*spec, resolved_backend,
            (spec->definition || spec->executable_definition) ? backends::BackendUtils::get_bin_config_value(recipe, resolved_backend) : "", pinned, install_platform(*spec, resolved_backend)));
        if (pinned_params.repo.empty()) return "";
        return fetch_latest_github_tag(pinned_params.repo, /*throw_on_failure=*/false);
    } catch (const std::exception& e) {
        LOG(WARNING, "BackendManager") << "get_or_resolve_latest_tag(" << recipe
                                       << ":" << backend << ") failed: " << e.what() << std::endl;
        return "";
    }
}

BackendManager::InstallParams BackendManager::get_install_params(const std::string& recipe, const std::string& backend) {
    std::string resolved_backend = normalize_backend_name(recipe, backend);
    backends::require_active_backend_selector(recipe, resolved_backend);

    auto* spec = backends::try_get_spec_for_recipe(recipe, resolved_backend);
    if (!spec) {
        throw std::runtime_error("[BackendManager] Unknown recipe: " + recipe);
    }
    const std::string pin_recipe = spec->pin_recipe.empty() ? recipe : spec->pin_recipe;
    std::string pinned = get_version_from_config(pin_recipe, resolved_backend);

    if (!spec->install_params_fn) {
        throw std::runtime_error("No install params function for recipe: " + recipe);
    }

    const auto resolved = backends::configured_install_params(*spec, resolved_backend,
        (spec->definition || spec->executable_definition) ? backends::BackendUtils::get_bin_config_value(recipe, resolved_backend) : "", pinned,
        install_platform(*spec, resolved_backend), [&](const std::string& repo) { return resolve_user_version(recipe, resolved_backend, pinned, repo); });
    return {resolved.asset.repo, resolved.asset.filename, resolved.version, resolved.asset.archive_subdir, resolved.asset.url, resolved.asset.sha256};
}

void BackendManager::install_backend(const std::string& recipe, const std::string& backend,
                                     bool force,
                                     DownloadProgressCallback progress_cb,
                                     std::atomic<bool>* cancel) {
    std::string resolved_backend = normalize_backend_name(recipe, backend);
    LOG(DEBUG, "BackendManager") << "Installing " << recipe << ":" << resolved_backend << std::endl;
    backends::require_active_backend_selector(recipe, resolved_backend);

    if (!progress_cb && download_manager_ && resolved_backend != "system") {
        const std::string name = recipe + ":" + resolved_backend;
        download_manager_->run_tracked("backend:" + name, "backend", name,
            backend_source::carry_to_worker(
                [this, recipe, resolved_backend, force](DownloadProgressCallback report,
                                                        utils::CancelToken) {
                    install_backend(recipe, resolved_backend, force, report);
                }),
            cancel);
        return;
    }

    // System backend uses a pre-installed binary from PATH - nothing to install
    if (resolved_backend == "system") {
        return;
    }

    std::mutex* install_lock;
    {
        std::lock_guard<std::mutex> guard(install_locks_mutex_);
        install_lock = &install_locks_[recipe + ":" + resolved_backend];
    }
    std::lock_guard<std::mutex> serialized_install(*install_lock);

    struct InvalidateBackendStatusOnExit {
        ~InvalidateBackendStatusOnExit() { SystemInfoCache::invalidate_recipes(); }
    } invalidate_backend_status_on_exit;

    auto* spec = backends::try_get_spec_for_recipe(recipe, resolved_backend);
    if (!spec) {
        throw std::runtime_error("[BackendManager] Unknown recipe: " + recipe);
    }

    if (const auto policy = backends::configured_container_policy(*spec, resolved_backend)) {
        install_container_image(utils::container_image(policy->repository, container_pin(*policy)), force, std::move(progress_cb));
        return;
    }
    if (backends::configured_external_only(*spec)) throw std::runtime_error("External-only backend cannot be downloaded");

    const std::string existing_backend_binary =
        installed_backend_binary_path(*spec, resolved_backend);
    const bool has_existing_backend = !existing_backend_binary.empty();

    if (auto* cfg = RuntimeConfig::global()) {
        const bool offline = cfg->offline();
        const bool no_fetch = cfg->no_fetch_executables();
        if (offline || no_fetch) {
            if (!force && has_existing_backend) {
                LOG(WARNING, "BackendManager")
                    << (offline ? "offline mode" : "Fetching executable artifacts is disabled")
                    << "; using installed " << recipe << ":" << resolved_backend
                    << " backend at " << existing_backend_binary << std::endl;
                report_backend_ready(recipe, resolved_backend, progress_cb);
                return;
            }

            throw std::runtime_error(
                (offline ? "Cannot install " : "Fetching executable artifacts is disabled for ") +
                recipe + ":" + resolved_backend +
                (offline ? ": offline mode" : ""));
        }
    }

    std::string direct_url;
    if (!force && has_existing_backend && spec->install_params_fn) {
        try {
            const std::string pin_recipe = spec->effective_pin_recipe();
            direct_url = spec->install_params_fn(backends::configured_install_context(
                *spec, resolved_backend,
                (spec->definition || spec->executable_definition)
                    ? backends::BackendUtils::get_bin_config_value(recipe, resolved_backend) : "",
                get_version_from_config(pin_recipe, resolved_backend),
                install_platform(*spec, resolved_backend))).url;
        } catch (const std::exception&) {
            // get_install_params below reports the same failure.
        }
    }
    if (!force && has_existing_backend && !backend_download_service_reachable(direct_url)) {
        // enter install_from_github() when GitHub is reachable, so available
        // backend updates are applied before the model starts. Only skip the
        // update path when the machine is effectively offline and a usable
        // backend binary is already present.
        LOG(WARNING, "BackendManager")
            << "The backend download service is not reachable; using installed " << recipe << ":"
            << resolved_backend << " backend at " << existing_backend_binary
            << " and deferring update" << std::endl;
        report_backend_ready(recipe, resolved_backend, progress_cb);
        return;
    }

    auto params = get_install_params(recipe, resolved_backend);

    // Check if we need to download additional runtime components after the main backend.
    // `will_install_therock` intentionally answers whether TheRock is applicable
    // for this OS/arch/config; it does not check Lemonade's local TheRock cache.
    // Do that here before inflating the install to a multi-file UX flow.
    const std::string os = get_current_os();
    const bool is_rocm_stable_backend =
        backends::recipe_has_rocm_channels(recipe) &&
        resolved_backend == "rocm-stable";
    const bool therock_applicable =
        is_rocm_stable_backend && will_install_therock(os, backend_versions_);
    const bool rocm_runtime_update_required =
        therock_applicable && backend_update_required(recipe, backend);

    // is_therock_installed_for_current_arch internally verifies method.txt
    // when rocm_install_method is explicitly set, so callers don't need to
    // check method mismatch separately.
    const bool needs_therock_download =
        therock_applicable &&
        (rocm_runtime_update_required ||
         !is_therock_installed_for_current_arch(backend_versions_));

    struct RuntimeInstallStep {
        std::string name;
        std::function<void(DownloadProgressCallback)> install;
    };

    std::vector<RuntimeInstallStep> runtime_steps;
    if (needs_therock_download) {
        runtime_steps.push_back({
            "TheRock runtime",
            [this, os, rocm_runtime_update_required](DownloadProgressCallback runtime_progress_cb) {
                if (rocm_runtime_update_required) {
                    const std::string rocm_arch = SystemInfo::get_rocm_arch();
                    if (rocm_arch.empty()) {
                        throw std::runtime_error("Cannot repair TheRock runtime: ROCm architecture could not be detected");
                    }

                    const std::string version = backend_versions_["therock"]["version"].get<std::string>();
                    const std::string install_dir =
                        backends::BackendUtils::get_therock_install_dir(rocm_arch, version);

                    std::error_code ec;
                    fs::remove_all(install_dir, ec);
                    if (ec) {
                        throw std::runtime_error("Failed to remove existing TheRock runtime '" +
                                                 install_dir + "': " + ec.message());
                    }
                }

                install_therock_if_needed(os, backend_versions_, runtime_progress_cb);
            }
        });
    }

    // Track known logical file sizes. total_download_size is only forwarded
    // once it is the real total across every logical file. This prevents a
    // runtime-follow-up install from inheriting a backend-only total size.
    std::map<int, size_t> logical_file_sizes;
    auto known_total_download_size = [&logical_file_sizes](int total_files) -> size_t {
        size_t total = 0;
        for (int index = 1; index <= total_files; ++index) {
            auto it = logical_file_sizes.find(index);
            if (it == logical_file_sizes.end() || it->second == 0) {
                return 0;
            }
            total += it->second;
        }
        return total;
    };

    auto normalize_progress = [&logical_file_sizes, &known_total_download_size](
                                  const DownloadProgress& p,
                                  int logical_file_index,
                                  int logical_total_files,
                                  bool allow_complete) -> DownloadProgress {
        DownloadProgress adjusted = p;
        adjusted.file_index = logical_file_index;
        adjusted.total_files = logical_total_files;

        if (adjusted.bytes_total > 0) {
            logical_file_sizes[logical_file_index] = adjusted.bytes_total;
        }

        // Only set total_download_size when it is the true full total.
        adjusted.total_download_size = known_total_download_size(logical_total_files);

        if (!allow_complete && adjusted.complete) {
            adjusted.complete = false;
        }

        return adjusted;
    };

    int backend_total_files = 1;
    DownloadProgressCallback backend_progress_cb = progress_cb;
    if (progress_cb && !runtime_steps.empty()) {
        const int runtime_file_count = static_cast<int>(runtime_steps.size());
        backend_progress_cb = [progress_cb,
                               runtime_file_count,
                               &backend_total_files,
                               &normalize_progress](const DownloadProgress& p) -> bool {
            backend_total_files = p.total_files > 0 ? p.total_files : 1;
            const int logical_file_index = p.file_index > 0 ? p.file_index : 1;
            const int logical_total_files = backend_total_files + runtime_file_count;
            return progress_cb(normalize_progress(
                p, logical_file_index, logical_total_files, /*allow_complete=*/false));
        };
    }

    const std::string backend_install_dir =
        backends::BackendUtils::get_install_directory(spec->recipe, resolved_backend);
    const bool backend_install_dir_existed_before = fs::exists(backend_install_dir);

    bool completion_reported = false;
    bool backend_committed = false;

    auto handle_install_failure = [&](const std::string& message) -> bool {
        if (backend_committed || !has_existing_backend || force) {
            if (!backend_install_dir_existed_before) {
                std::error_code cleanup_ec;
                fs::remove_all(backend_install_dir, cleanup_ec);
            }
            return false;
        }
        LOG(WARNING, "BackendManager")
            << "Backend update for " << recipe << ":" << resolved_backend
            << " failed (" << message << "); falling back to installed backend";
        report_backend_ready(recipe, resolved_backend, progress_cb);
        return true;
    };

    try {
        backends::BackendUtils::install_from_github(
            *spec, params.version, params.repo, params.filename, resolved_backend, backend_progress_cb,
            params.archive_subdir, params.url,
            params.sha256.empty() ? "" : "sha256:" + params.sha256);
        // install_from_github only returns after atomically swapping the new
        // backend into place; from here on the working install is the new one.
        backend_committed = true;

        const int logical_total_files = backend_total_files + static_cast<int>(runtime_steps.size());
        for (size_t i = 0; i < runtime_steps.size(); ++i) {
            const int logical_file_index = backend_total_files + static_cast<int>(i) + 1;
            const bool is_last_runtime_step = (i + 1 == runtime_steps.size());
            bool runtime_reported_progress = false;
            bool runtime_reported_completion = false;
            DownloadProgress last_runtime_progress;

            DownloadProgressCallback runtime_progress_cb;
            if (progress_cb) {
                runtime_progress_cb = [progress_cb,
                                       logical_file_index,
                                       logical_total_files,
                                       is_last_runtime_step,
                                       &completion_reported,
                                       &runtime_reported_progress,
                                       &runtime_reported_completion,
                                       &last_runtime_progress,
                                       &normalize_progress](const DownloadProgress& p) -> bool {
                    runtime_reported_progress = true;
                    DownloadProgress adjusted = normalize_progress(
                        p, logical_file_index, logical_total_files, is_last_runtime_step);
                    if (adjusted.complete) {
                        runtime_reported_completion = true;
                        completion_reported = true;
                    }
                    last_runtime_progress = adjusted;
                    return progress_cb(adjusted);
                };
            }

            runtime_steps[i].install(runtime_progress_cb);

            if (!progress_cb) {
                continue;
            }

            if (!runtime_reported_progress) {
                DownloadProgress skipped;
                skipped.file = runtime_steps[i].name;
                skipped.file_index = logical_file_index;
                skipped.total_files = logical_total_files;
                skipped.percent = 100;
                skipped.complete = is_last_runtime_step;
                completion_reported = completion_reported || skipped.complete;
                progress_cb(skipped);
            } else if (is_last_runtime_step && !runtime_reported_completion) {
                last_runtime_progress.file_index = logical_file_index;
                last_runtime_progress.total_files = logical_total_files;
                last_runtime_progress.percent = 100;
                last_runtime_progress.complete = true;
                completion_reported = true;
                progress_cb(last_runtime_progress);
            }
        }

        if (progress_cb && !runtime_steps.empty() && !completion_reported) {
            DownloadProgress complete_progress;
            complete_progress.file = runtime_steps.back().name;
            complete_progress.file_index = logical_total_files;
            complete_progress.total_files = logical_total_files;
            complete_progress.percent = 100;
            complete_progress.complete = true;
            progress_cb(complete_progress);
        }
    } catch (const std::exception& e) {
        if (handle_install_failure(e.what())) return;
        throw;
    } catch (...) {
        if (handle_install_failure("unknown")) return;
        throw;
    }
}

void BackendManager::uninstall_backend(const std::string& recipe, const std::string& backend) {
    std::string resolved_backend = normalize_backend_name(recipe, backend);
    LOG(DEBUG, "BackendManager") << "Uninstalling " << recipe << ":" << resolved_backend << std::endl;
    backends::require_active_backend_selector(recipe, resolved_backend);

    auto* spec = backends::try_get_spec_for_recipe(recipe, resolved_backend);
    if (!spec) {
        throw std::runtime_error("[BackendManager] Unknown recipe: " + recipe);
    }

    if (const auto policy = backends::configured_container_policy(*spec, resolved_backend)) {
        containers_->remove_image(utils::container_image(policy->repository, container_pin(*policy)));
        return;
    }
    std::string install_dir = backends::BackendUtils::get_install_directory(spec->recipe, resolved_backend);

    if (fs::exists(install_dir)) {
        // On Windows, antivirus scanning or indexing can briefly lock files after extraction.
        // Retry a few times with a short delay to handle transient locks.
        std::error_code ec;
        for (int attempt = 0; attempt < 5; ++attempt) {
            fs::remove_all(install_dir, ec);
            if (!ec || !fs::exists(install_dir)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        if (ec && fs::exists(install_dir)) {
            throw std::runtime_error("Failed to remove " + install_dir + ": " + ec.message());
        }
        LOG(DEBUG, "BackendManager") << "Removed: " << install_dir << std::endl;
    } else {
        LOG(DEBUG, "BackendManager") << "Nothing to uninstall at: " << install_dir << std::endl;
    }
}

// ============================================================================
// Query operations
// ============================================================================

std::string BackendManager::get_latest_version(const std::string& recipe, const std::string& backend) {
    try {
        const auto selected = normalize_backend_name(recipe, backend);
        if (const auto* spec = backends::try_get_spec_for_recipe(recipe, selected)) {
            if (const auto policy = backends::configured_container_policy(*spec, selected)) return container_pin(*policy);
        }
        return get_version_from_config(recipe, selected);
    } catch (...) {
        return "";
    }
}

json BackendManager::get_all_backends_status() {
    auto statuses = SystemInfo::get_all_recipe_statuses();
    json result = json::array();

    for (const auto& recipe : statuses) {
        json recipe_json;
        recipe_json["recipe"] = recipe.name;

        json backends_json = json::array();
        for (const auto& backend : recipe.backends) {
            json b;
            b["name"] = backend.name;
            b["state"] = backend.state;
            b["message"] = backend.message;
            b["action"] = backend.action;
            if (!backend.version.empty()) {
                b["version"] = backend.version;
            }

            // Add release URL
            std::string release_url = get_release_url(recipe.name, backend.name);
            if (!release_url.empty()) {
                b["release_url"] = release_url;
            }

            backends_json.push_back(b);
        }
        recipe_json["backends"] = backends_json;
        result.push_back(recipe_json);
    }

    return result;
}

std::string BackendManager::get_release_url(const std::string& recipe, const std::string& backend) {
    try {
        std::string resolved_backend = normalize_backend_name(recipe, backend);
        auto params = get_install_params(recipe, resolved_backend);
        if (!params.url.empty()) return params.url;
        return "https://github.com/" + params.repo + "/releases/tag/" + params.version;
    } catch (...) {
        return "";
    }
}

std::string BackendManager::get_download_filename(const std::string& recipe, const std::string& backend) {
    try {
        std::string resolved_backend = normalize_backend_name(recipe, backend);
        auto params = get_install_params(recipe, resolved_backend);
        return params.filename;
    } catch (...) {
        return "";
    }
}

BackendManager::BackendEnrichment BackendManager::get_backend_enrichment(const std::string& recipe, const std::string& backend) {
    BackendEnrichment result;
    try {
        std::string resolved_backend = normalize_backend_name(recipe, backend);
        // All standard recipes (including ryzenai-llm): one get_install_params() call gives us everything
        auto params = get_install_params(recipe, resolved_backend);
        result.release_url = params.url.empty()
            ? "https://github.com/" + params.repo + "/releases/tag/" + params.version
            : params.url;
        result.download_filename = params.filename;
        result.version = params.version;
    } catch (...) {}
    return result;
}

} // namespace lemon
