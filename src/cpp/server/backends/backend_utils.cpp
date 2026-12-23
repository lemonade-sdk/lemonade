#include "lemon/backends/backend_utils.h"
#include "lemon/backend_version_policy.h"
#include "lemon/backends/install_staging.h"
#include "lemon/error_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "../system_info_utils.h"
#include "lemon/backends/backend_registry.h"  // spec_for() — descriptor->install spec, no server includes
#include "lemon/backends/backend_source.h"
#include "lemon/models/download_progress.h"

#include "lemon/utils/archive_platform.h"
#include "lemon/utils/container_registry.h"
#include "lemon/utils/github_api.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/long_path.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/safe_fs.h"
#include "lemon/utils/version_utils.h"
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <lemon/utils/aixlog.hpp>
#include <algorithm>
#include <system_error>
#include <vector>
#include <nlohmann/json.hpp>

#ifdef _WIN32
    #include <windows.h>
    #include <winver.h>
    #pragma comment(lib, "version.lib")
#else
    #include <fcntl.h>
    #include <sys/file.h>
    #include <unistd.h>
    #include <sys/stat.h>
#endif

using json = nlohmann::json;

namespace lemon::backends {

    const BackendSpec* try_get_spec_for_recipe(const std::string& recipe) {
        // Each backend exposes its install/download spec through the registry.
        return spec_for(recipe);
    }

    static std::string hash_string_from_json(const json& node) {
        if (node.is_string()) {
            return node.get<std::string>();
        }
        if (!node.is_object()) {
            return "";
        }
        if (node.contains("digest") && node["digest"].is_string()) {
            return node["digest"].get<std::string>();
        }
        if (node.contains("sha256") && node["sha256"].is_string()) {
            return "sha256:" + node["sha256"].get<std::string>();
        }
        if (node.contains("algorithm") && node["algorithm"].is_string() &&
            node.contains("value") && node["value"].is_string()) {
            return node["algorithm"].get<std::string>() + ":" + node["value"].get<std::string>();
        }
        return "";
    }

    static std::string lookup_hash_path(const json& root, const std::vector<std::string>& path) {
        const json* current = &root;
        for (const auto& part : path) {
            if (!current->is_object() || !current->contains(part)) {
                return "";
            }
            current = &((*current)[part]);
        }
        return hash_string_from_json(*current);
    }

    static std::string lookup_expected_asset_hash(const std::string& source,
                                                  const std::string& recipe,
                                                  const std::string& backend,
                                                  const std::string& version,
                                                  const std::string& repo,
                                                  const std::string& filename) {
        try {
            const std::string config_path = utils::get_resource_path("resources/backend_versions.json");
            const json config = utils::JsonUtils::load_from_file(config_path);

            std::vector<std::vector<std::string>> candidate_paths;
            if (backend_source::is_modelscope(source)) {
                // Generated for every mirrored file; GitHub downloads ignore it.
                candidate_paths.push_back({"checksums", "modelscope", "github", repo, version, filename});
                candidate_paths.push_back({"checksums", "modelscope", "therock", version, filename});
            }
            candidate_paths.insert(candidate_paths.end(), {
                {"checksums", "github", repo, version, filename},
                {"checksums", repo, version, filename},
                {"checksums", recipe, backend, version, filename},
                {"checksums", recipe, version, filename},
                {"checksums", recipe, filename},
                {"artifact_hashes", "github", repo, version, filename},
                {"artifact_hashes", repo, version, filename},
                {"artifact_hashes", recipe, backend, version, filename},
                {"artifact_hashes", recipe, version, filename},
                {"artifact_hashes", filename}
            });

            for (const auto& path : candidate_paths) {
                // Skip repo-keyed shapes when no repo is available (e.g. TheRock).
                if (std::find(path.begin(), path.end(), std::string()) != path.end()) {
                    continue;
                }
                std::string hash = lookup_hash_path(config, path);
                if (!hash.empty()) {
                    return hash;
                }
            }
        } catch (const std::exception& e) {
            LOG(DEBUG, "BackendUtils") << "Could not load backend artifact checksums: "
                                       << e.what() << std::endl;
        }
        return "";
    }

    bool BackendUtils::extract_zip(const std::string& zip_path, const std::string& dest_dir, const std::string& backend_name) {
        auto archive_platform = utils::create_archive_platform();
        return archive_platform->extract_zip(zip_path, dest_dir, backend_name);
    }

    bool BackendUtils::extract_tarball(const std::string& tarball_path, const std::string& dest_dir, const std::string& backend_name) {
        auto archive_platform = utils::create_archive_platform();
        return archive_platform->extract_tarball(tarball_path, dest_dir, backend_name);
    }

    static bool ends_with(const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
            s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    static bool is_tarball(const std::string& filename) {
        // Any tar variant we know how to feed to `tar -xf`.
        return ends_with(filename, ".tar.gz") ||
               ends_with(filename, ".tgz") ||
               ends_with(filename, ".tar.xz") ||
               ends_with(filename, ".txz") ||
               ends_with(filename, ".tar.bz2") ||
               ends_with(filename, ".tbz2");
    }

    static bool is_seven_zip(const std::string& filename) {
        return ends_with(filename, ".7z");
    }

    static bool is_zip(const std::string& filename) {
        return ends_with(filename, ".zip");
    }

    // Greedy glob match where '*' matches any (possibly empty) run of
    // characters. No '?' support — release asset names only need '*'.
    static bool wildcard_match(const std::string& pattern, const std::string& text) {
        size_t p = 0, t = 0, star = std::string::npos, mark = 0;
        while (t < text.size()) {
            if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                mark = t;
            } else if (p < pattern.size() && pattern[p] == text[t]) {
                ++p;
                ++t;
            } else if (star != std::string::npos) {
                p = star + 1;
                t = ++mark;
            } else {
                return false;
            }
        }
        while (p < pattern.size() && pattern[p] == '*') {
            ++p;
        }
        return p == pattern.size();
    }

    std::string BackendUtils::effective_backend_source() {
        if (!backend_source::request_override.empty()) {
            return backend_source::request_override;
        }
        if (auto* cfg = RuntimeConfig::global()) {
            return cfg->backend_source();
        }
        return backend_source::kGitHub;
    }

    static std::string modelscope_endpoint() {
        return utils::get_environment_variable_utf8("MODELSCOPE_ENDPOINT");
    }

    // The mirror has no copy of AMD's wheel index, so "auto" installs the tarball.
    std::string BackendUtils::effective_rocm_install_method() {
        std::string method = "auto";
        if (auto* cfg = RuntimeConfig::global()) {
            method = cfg->rocm_install_method();
        }
        if (method == "auto" && backend_source::is_modelscope(BackendUtils::effective_backend_source())) {
            return "tarball";
        }
        return method;
    }

    static std::string release_file_digest(const json& body, bool mirror, const std::string& name) {
        const char* list = mirror ? "files" : "assets";
        const char* key = mirror ? "sha256" : "digest";
        if (!body.contains(list) || !body[list].is_array()) return "";
        for (const auto& file : body[list]) {
            if (!file.is_object() || file.value("name", "") != name) continue;
            if (!file.contains(key) || !file[key].is_string()) continue;
            const auto digest = (mirror ? "sha256:" : "") + file[key].get<std::string>();
            if (digest.size() == 71 && digest.rfind("sha256:", 0) == 0 &&
                digest.find_first_not_of("0123456789abcdefABCDEF", 7) == std::string::npos) {
                return digest;
            }
        }
        return "";
    }

    // The SHA-256 of a release file backend_versions.json does not pin: GitHub's
    // digest, or the one the mirror recorded from it in the release's assets.json.
    static std::string published_sha256(const std::string& source, const std::string& endpoint,
                                        const std::string& repo, const std::string& tag,
                                        const std::string& name) {
        const bool mirror = backend_source::is_modelscope(source);
        const auto response = mirror
            ? utils::HttpClient::get(backend_source::release_manifest_url(endpoint, repo, tag))
            : utils::github_api::get("https://api.github.com/repos/" + repo + "/releases/tags/" + tag);
        if (response.status_code == 200) {
            auto digest = release_file_digest(json::parse(response.body, nullptr, false), mirror, name);
            if (!digest.empty()) return digest;
        }
        throw std::runtime_error("No published SHA-256 for " + repo + "@" + tag + "/" + name + " on " +
                                 (mirror ? "the ModelScope mirror" : "GitHub") + " (HTTP " +
                                 std::to_string(response.status_code) + ")");
    }

    std::string BackendUtils::latest_loom_tag(const BackendSpec& spec, const std::string& source,
                                              const std::function<utils::HttpResponse(const std::string&)>& get) {
        if (const auto* cfg = RuntimeConfig::global(); cfg && (cfg->offline() || cfg->no_fetch_executables())) {
            throw std::runtime_error("Cannot resolve the latest Loom SDK with executable downloads disabled");
        }
        const auto repo = spec.install_params_fn("hrx", "").repo;
        const bool mirror = backend_source::is_modelscope(source);
        const auto endpoint = modelscope_endpoint();
        const std::string base = mirror
            ? backend_source::modelscope_base(endpoint) + "/api/v1/datasets/" + backend_source::kModelScopeDataset +
                "/repo/tree?Revision=master&Root=" + utils::url_encode("github/" + repo) + "&PageSize=100&PageNumber="
            : "https://api.github.com/repos/" + repo + "/releases?per_page=100&page=";
        static const std::regex stable_tag(R"(v?[0-9]+\.[0-9]+\.[0-9]+)");
        std::vector<std::string> mirror_tags;
        size_t seen = 0;
        for (size_t page = 1; ; ++page) {
            const auto url = base + std::to_string(page);
            const auto response = get(url);
            if (response.status_code != 200) {
                throw std::runtime_error("Cannot list Loom SDK releases on " + source + " (HTTP " +
                                         std::to_string(response.status_code) + ")");
            }
            const auto body = json::parse(response.body);
            const auto& entries = mirror ? body.at("Data").at("Files") : body;
            if (!entries.is_array()) throw std::runtime_error("Invalid Loom release listing on " + source);
            for (const auto& entry : entries) {
                const auto tag = entry.value(mirror ? "Name" : "tag_name", "");
                if (!std::regex_match(tag, stable_tag)) continue;
                if (mirror) {
                    if (entry.value("Type", "") == "tree") mirror_tags.push_back(tag);
                } else if (!entry.value("prerelease", false) && !entry.value("draft", false) &&
                           !release_file_digest(entry, false, spec.install_params_fn("hrx", tag).filename).empty()) {
                    return tag;
                }
            }
            seen += entries.size();
            if (entries.empty() || (mirror ? seen >= body.at("Data").at("TotalCount").get<size_t>()
                                          : entries.size() < 100)) break;
        }
        std::sort(mirror_tags.begin(), mirror_tags.end(), [](const auto& a, const auto& b) {
            return utils::Version::parse(b) < utils::Version::parse(a);
        });
        for (const auto& tag : mirror_tags) {
            const auto manifest = get(backend_source::release_manifest_url(endpoint, repo, tag));
            if (manifest.status_code == 404) continue;
            if (manifest.status_code != 200) {
                throw std::runtime_error("Cannot read ModelScope manifest for Loom " + tag + " (HTTP " +
                                         std::to_string(manifest.status_code) + ")");
            }
            const auto wheel = spec.install_params_fn("hrx", tag).filename;
            if (!release_file_digest(json::parse(manifest.body), true, wheel).empty()) return tag;
        }
        throw std::runtime_error("No stable Loom SDK with a checksummed wheel for this platform on " + source);
    }

    // Resolve a '*' wildcard in a release asset filename to the concrete asset
    // name published for `tag`. Some upstreams embed a component that changes
    // on every build (e.g. the macOS runner version in sd-cpp's Darwin asset:
    // sd-...-bin-Darwin-macOS-15.7.7-arm64.zip). Rather than hardcode and chase
    // that value on every bump, the backend spec carries a '*' placeholder and
    // we look up the real asset name here via the GitHub Releases API. Returns
    // the pattern unchanged when it contains no wildcard.
    static std::string resolve_asset_wildcard(const std::string& repo,
                                              const std::string& tag,
                                              const std::string& pattern,
                                              const BackendSpec& spec) {
        if (pattern.find('*') == std::string::npos) {
            return pattern;
        }

        const std::string source = BackendUtils::effective_backend_source();
        if (backend_source::is_modelscope(source)) {
            // The mirror's assets.json lists the release, so no GitHub API call.
            const std::string manifest_url =
                backend_source::release_manifest_url(modelscope_endpoint(), repo, tag);
            LOG(DEBUG, spec.log_name()) << "Resolving asset wildcard '" << pattern
                << "' for " << repo << "@" << tag << " via " << manifest_url << std::endl;
            utils::HttpResponse manifest_resp =
                utils::HttpClient::get(manifest_url);
            if (manifest_resp.status_code != 200) {
                throw std::runtime_error(
                    "ModelScope mirror returned HTTP " + std::to_string(manifest_resp.status_code) +
                    " for the file list of " + repo + "@" + tag +
                    ". The mirror only carries the versions Lemonade pins.");
            }
            json manifest;
            try {
                manifest = json::parse(manifest_resp.body);
            } catch (const std::exception& e) {
                throw std::runtime_error("Failed to parse the ModelScope file list for " + repo +
                                         "@" + tag + ": " + e.what());
            }
            if (manifest.contains("files") && manifest["files"].is_array()) {
                for (const auto& f : manifest["files"]) {
                    if (f.contains("name") && f["name"].is_string() &&
                        wildcard_match(pattern, f["name"].get<std::string>())) {
                        const std::string name = f["name"].get<std::string>();
                        LOG(INFO, spec.log_name()) << "Resolved asset wildcard '"
                            << pattern << "' to '" << name << "'" << std::endl;
                        return name;
                    }
                }
            }
            throw std::runtime_error("No mirrored asset matching '" + pattern + "' found for " +
                                     repo + "@" + tag);
        }

        const std::string url = "https://api.github.com/repos/" + repo +
                                "/releases/tags/" + tag;

        LOG(DEBUG, spec.log_name()) << "Resolving asset wildcard '" << pattern
            << "' for " << repo << "@" << tag << " via " << url << std::endl;

        utils::HttpResponse resp;
        try {
            resp = utils::github_api::get(url);
        } catch (const std::exception& e) {
            throw std::runtime_error(
                "Failed to query GitHub for release '" + tag + "' of " + repo +
                " to resolve asset '" + pattern + "': " + e.what());
        }
        if (resp.status_code < 200 || resp.status_code >= 300) {
            throw std::runtime_error(
                "GitHub returned HTTP " + std::to_string(resp.status_code) +
                " when resolving asset '" + pattern + "' for " + repo + "@" + tag);
        }

        json body;
        try {
            body = json::parse(resp.body);
        } catch (const std::exception& e) {
            throw std::runtime_error(
                "Failed to parse GitHub release response for " + repo + "@" +
                tag + ": " + e.what());
        }

        if (body.contains("assets") && body["assets"].is_array()) {
            for (const auto& asset : body["assets"]) {
                if (!asset.contains("name") || !asset["name"].is_string()) {
                    continue;
                }
                const std::string name = asset["name"].get<std::string>();
                if (wildcard_match(pattern, name)) {
                    LOG(INFO, spec.log_name()) << "Resolved asset wildcard '"
                        << pattern << "' to '" << name << "'" << std::endl;
                    return name;
                }
            }
        }

        throw std::runtime_error(
            "No release asset matching '" + pattern + "' found for " + repo +
            "@" + tag);
    }

    bool BackendUtils::extract_seven_zip(const std::string& archive_path, const std::string& dest_dir, const std::string& backend_name) {
        // CUDA Windows release assets are .7z and use the existing native tar.exe path.
        // Linux CUDA assets are .tar.xz, so Linux should not require bsdtar/7z/p7zip.
        fs::create_directories(dest_dir);
        LOG(DEBUG, backend_name) << "Extracting 7z to " << dest_dir << std::endl;
#ifdef _WIN32
        auto platform = lemon::utils::create_archive_platform();

        // Windows System32\tar.exe is bsdtar (libarchive) on Windows 11 22H2+,
        // which can read .7z. Probe with `--list` first to confirm .7z support;
        // older tar.exe (from Windows 10) will exit non-zero for .7z archives.
        if (!platform->is_native_tar_available()) {
            LOG(ERROR, backend_name) << "Error: 'tar' command not found. Windows 11 22H2+ required for .7z support." << std::endl;
            return false;
        }
        {
            std::string tar_path = platform->get_native_tar_path();
            int probe_result = lemon::utils::ProcessManager::run_process_with_output(
                tar_path,
                {"--list", "-f", archive_path},
                [](const std::string&) { return true; },
                "",
                10
            );
            if (probe_result != 0) {
                LOG(ERROR, backend_name) << "Error: tar.exe cannot read this .7z archive. Windows 11 22H2+ (bsdtar/libarchive) required." << std::endl;
                return false;
            }
        }
        // Note: do NOT use --strip-components=1 here. The CUDA .7z archives from
        // lemonade-sdk/llama.cpp have no top-level directory — files sit at the
        // archive root. Stripping would discard every entry and produce an empty dir.
        std::string output;
        int result = lemon::utils::ProcessManager::run_process_with_output(
            platform->get_native_tar_path(),
            {"-xf", archive_path, "-C", dest_dir},
            [&output](const std::string& line) {
                output += line + "\n";
                return true;
            },
            "",
            300
        );
        if (result != 0) {
            LOG(ERROR, backend_name) << "Extraction failed with code: " << result
                                     << (output.empty() ? "" : " - " + output) << std::endl;
            return false;
        }
        return true;
#else
        LOG(ERROR, backend_name) << "Error: .7z backend archives are only expected on Windows. Linux CUDA assets should be .tar.xz." << std::endl;
        return false;
#endif
    }

    static fs::path get_backend_download_cache_dir() {
        fs::path cache_dir = fs::path(utils::get_downloaded_bin_dir()) / ".downloads";
        fs::create_directories(cache_dir);
        return cache_dir;
    }

    // Helper to extract archive files based on extension
    bool BackendUtils::extract_archive(const std::string& archive_path, const std::string& dest_dir, const std::string& backend_name) {
        if (is_tarball(archive_path)) {
            return extract_tarball(archive_path, dest_dir, backend_name);
        }
        if (is_seven_zip(archive_path)) {
            return extract_seven_zip(archive_path, dest_dir, backend_name);
        }
        // Default to ZIP extraction
        return extract_zip(archive_path, dest_dir, backend_name);
    }

    void BackendUtils::keep_archive_subdir(const std::string& staging_dir, const std::string& subdir) {
        const fs::path root = fs::path(staging_dir);
        const fs::path relative = fs::path(subdir).lexically_normal();
        if (relative.empty() || relative.is_absolute() || relative.has_root_name() ||
            *relative.begin() == "..") {
            throw std::runtime_error("Archive subdirectory escapes the install tree: " + subdir);
        }
        const fs::path kept = root / relative;
        std::error_code ec;
        if (!fs::is_directory(kept, ec)) {
            throw std::runtime_error("Archive has no " + subdir + " directory");
        }
        const fs::path holding = root.string() + ".keep";
        fs::remove_all(holding, ec);
        fs::rename(kept, holding, ec);
        if (ec) {
            throw std::runtime_error("Failed to isolate " + subdir + ": " + ec.message());
        }
        fs::remove_all(root, ec);
        if (ec) {
            throw std::runtime_error("Failed to prune extracted archive: " + ec.message());
        }
        fs::rename(holding, root, ec);
        if (ec) {
            throw std::runtime_error("Failed to restore " + subdir + ": " + ec.message());
        }
    }

    std::string BackendUtils::get_install_directory(const std::string& dir_name, const std::string& backend) {
        // Use fs::path throughout to ensure consistent native separators
        fs::path ret = fs::path(utils::get_downloaded_bin_dir()) / dir_name;
        if (!backend.empty()) ret /= backend;
        return ret.make_preferred().string();
    }

    std::string BackendUtils::unchanneled_rocm_install_backend(
        const std::string& recipe_dir, const std::string& active_backend,
        const std::string& nightly_version_prefix) {
        std::ifstream file(utils::path_from_utf8(recipe_dir) / "rocm" / "version.txt");
        std::string version;
        std::getline(file, version);
        if (!nightly_version_prefix.empty() && version.rfind(nightly_version_prefix, 0) == 0) {
            return "rocm-nightly";
        }
        return active_backend;
    }

    void BackendUtils::adopt_unchanneled_rocm_install(const std::string& recipe_dir,
                                                      const std::string& channel_backend,
                                                      const std::string& configured_bin) {
        if (channel_backend.rfind("rocm-", 0) != 0) {
            return;
        }
        const fs::path root = utils::path_from_utf8(recipe_dir);
        const fs::path legacy = root / "rocm";
        const fs::path target = root / channel_backend;
        std::error_code ec;

        // Leftovers of an interrupted install into the old directory.
        fs::remove_all(root / "rocm.staging", ec);
        fs::remove_all(root / "rocm.old", ec);

        if (!fs::is_directory(legacy, ec)) {
            return;
        }
        if (utils::looks_like_path(configured_bin)) {
            const auto is_inside = [](const fs::path& path, const fs::path& dir) {
                if (path.empty() || dir.empty()) {
                    return false;
                }
                const fs::path relative = path.lexically_relative(dir);
                return !relative.empty() && *relative.begin() != "..";
            };
            // As written and with symlinks resolved: a link inside the old install
            // resolves out of it, and a linked cache directory resolves into it.
            const fs::path bin = utils::path_from_utf8(configured_bin);
            if (is_inside(fs::absolute(bin, ec).lexically_normal(),
                          fs::absolute(legacy, ec).lexically_normal()) ||
                is_inside(fs::weakly_canonical(bin, ec), fs::weakly_canonical(legacy, ec))) {
                LOG(INFO, "BackendUtils") << "Keeping " << utils::path_to_utf8(legacy)
                                          << ": the configured rocm_bin points into it"
                                          << std::endl;
                return;
            }
        }
        if (fs::exists(target, ec)) {
            fs::remove_all(legacy, ec);
            if (ec) {
                LOG(WARNING, "BackendUtils") << "Could not remove the unused install at "
                                             << utils::path_to_utf8(legacy) << ": " << ec.message()
                                             << std::endl;
            } else {
                LOG(INFO, "BackendUtils") << "Removed the unused install at "
                                          << utils::path_to_utf8(legacy) << std::endl;
            }
            return;
        }
        fs::rename(legacy, target, ec);
        if (ec) {
            LOG(WARNING, "BackendUtils") << "Could not move " << utils::path_to_utf8(legacy) << " to "
                                         << utils::path_to_utf8(target) << ": " << ec.message()
                                         << std::endl;
        } else {
            LOG(INFO, "BackendUtils") << "Moved " << utils::path_to_utf8(legacy) << " to "
                                      << utils::path_to_utf8(target) << std::endl;
        }
    }

    void BackendUtils::build_bin_config_key(const std::string& recipe,
                                              const std::string& backend,
                                              std::string& out_section,
                                              std::string& out_bin_key) {
        std::string config_backend = backend;
        if ((recipe_has_rocm_channels(recipe) &&
            (backend == "rocm-stable" || backend == "rocm-nightly"))) {
            config_backend = "rocm";
        }
        out_section = RuntimeConfig::recipe_to_config_section(recipe);
        out_bin_key = config_backend.empty() ? "server_bin" : (config_backend + "_bin");
    }

    std::string BackendUtils::find_external_backend_binary(const std::string& recipe, const std::string& backend) {
        std::string section, bin_key;
        build_bin_config_key(recipe, backend, section, bin_key);
        std::string bin_value = get_bin_config_value(recipe, backend);

        // Reserved keywords and bare version tags are handled by the install flow.
        if (bin_value.empty() || bin_value == "builtin" || bin_value == "latest") {
            return "";
        }
        if (!utils::looks_like_path(bin_value)) {
            return "";
        }

        RuntimeConfig::validate_bin_path(section, bin_key, bin_value);

        // A directory (the documented form, e.g. /home/me/llama.cpp/build/bin)
        // names where the backend binary lives, but callers exec the returned
        // path, so resolve the binary inside it. Only the top level is checked
        // so a broad directory is never walked recursively.
        std::error_code ec;
        const std::filesystem::path dir = utils::path_from_utf8(bin_value);
        if (std::filesystem::is_directory(dir, ec)) {
            const BackendSpec* spec = try_get_spec_for_recipe(recipe);
            if (spec && !spec->binary.empty()) {
                std::vector<std::string> names = {spec->binary};
#ifdef _WIN32
                names.push_back(spec->binary + ".exe");
#endif
                for (const auto& name : names) {
                    if (std::filesystem::is_regular_file(dir / name, ec)) {
                        return utils::path_to_utf8(dir / name);
                    }
                }
            }
        }
        return bin_value;
    }

    std::string BackendUtils::get_bin_config_value(const std::string& recipe, const std::string& backend) {
        std::string section, bin_key;
        build_bin_config_key(recipe, backend, section, bin_key);

        std::string env_name = "LEMONADE_" + section + "_" + bin_key;
        std::transform(env_name.begin(), env_name.end(), env_name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

        std::string bin_value = utils::get_environment_variable_utf8(env_name);
        if (!bin_value.empty()) return bin_value;

        auto* cfg = lemon::RuntimeConfig::global();
        if (!cfg) return "";
        return cfg->backend_string(section, bin_key);
    }

    std::string BackendUtils::find_executable_in_install_dir(const std::string& install_dir, const std::string& binary_name) {
        // Delegates to the header-only helper so the executable-lookup logic has
        // a single source of truth shared with commit_staged_install().
        return find_executable_in_dir(install_dir, binary_name);
    }

    // Loom installs one folder per SDK release; report the newest.
    static std::string installed_directory(const BackendSpec& spec, const std::string& backend) {
        const auto dir = BackendUtils::get_install_directory(spec.recipe, backend);
        if (spec.recipe != "loom" || backend != "hrx") return dir;
        std::string newest = dir;
        utils::Version newest_version = utils::Version::parse("");
        std::error_code ec;
        const auto releases = BackendUtils::get_install_directory("loom", "releases");
        for (fs::directory_iterator it(releases, ec), end; !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            std::string tag;
            std::ifstream(path / "version.txt") >> tag;
            const auto version = utils::Version::parse(tag);
            if (path.extension() != ".staging" && path.extension() != ".old" && !version.empty() &&
                (newest_version.empty() || newest_version < version) &&
                !find_executable_in_dir(path.string(), spec.binary).empty()) {
                newest = path.string();
                newest_version = version;
            }
        }
        return newest;
    }

    std::string BackendUtils::get_backend_binary_path(const BackendSpec& spec, const std::string& backend) {
        if (backend == "system") {
            // Check if binary exists in PATH
            std::string path = utils::find_executable_in_path(spec.binary);
            if (!path.empty()) {
                return spec.binary;
            }
            throw std::runtime_error(spec.binary + " not found in PATH");
        }

        // Resolve "rocm" to actual channel for backends that support ROCm channels
        std::string resolved_backend = backend;
        if (recipe_has_rocm_channels(spec.recipe) && backend == "rocm") {
            std::string channel = "stable";  // default to stable
            if (auto* cfg = RuntimeConfig::global()) {
                channel = cfg->rocm_channel_for_recipe(spec.recipe);
            }
            resolved_backend = "rocm-" + channel;
        }

        std::string exe_path = find_external_backend_binary(spec.recipe, resolved_backend);

        if (!exe_path.empty()) {
            return exe_path;
        }

        std::string install_dir = installed_directory(spec, resolved_backend);
        exe_path = find_executable_in_install_dir(install_dir, spec.binary);

        if (!exe_path.empty()) {
            return exe_path;
        }

        // If not found, throw error with helpful message
        throw std::runtime_error(spec.binary + " not found in install directory: " + install_dir);
    }

    static std::string get_version_file(std::string& install_dir) {
        return (fs::path(install_dir) / "version.txt").string();
    }

    std::string BackendUtils::get_installed_llamacpp_cuda_asset_arch() {
        // A user-managed binary has no trustworthy managed asset marker.
        if (!find_external_backend_binary("llamacpp", "cuda").empty()) return "";
        std::ifstream marker(fs::path(get_install_directory("llamacpp", "cuda")) /
                             "cuda_asset.txt");
        std::string filename;
        std::getline(marker, filename);
        return system_info_detail::llamacpp_cuda_asset_arch(filename);
    }

    std::string BackendUtils::get_installed_version_file(const BackendSpec& spec, const std::string& backend) {
        if (backend == "system") {
            return "";
        }

        // Normalize the public rocm backend name to the configured channel before
        // reading version.txt. get_backend_binary_path() already does this when
        // locating the executable; version detection must use the same install
        // directory or ROCm backends remain stuck in update_required after a
        // successful install.
        std::string resolved_backend = backend;
        if (recipe_has_rocm_channels(spec.recipe) && backend == "rocm") {
            std::string channel = "stable";
            if (auto* cfg = RuntimeConfig::global()) {
                channel = cfg->rocm_channel_for_recipe(spec.recipe);
            }
            resolved_backend = "rocm-" + channel;
        }

        std::string install_dir = installed_directory(spec, resolved_backend);
        return get_version_file(install_dir);
    }

    std::optional<ContainerPin> parse_container_pin(const std::string& pin) {
        const auto at = pin.find('@');
        if (at == std::string::npos || at == 0) {
            return std::nullopt;
        }
        ContainerPin parsed{pin.substr(0, at), pin.substr(at + 1)};
        const std::string prefix = "sha256:";
        if (parsed.digest.size() != prefix.size() + 64 ||
            parsed.digest.compare(0, prefix.size(), prefix) != 0 ||
            !std::all_of(parsed.digest.begin() + prefix.size(), parsed.digest.end(),
                         [](unsigned char c) { return std::isdigit(c) || (c >= 'a' && c <= 'f'); })) {
            return std::nullopt;
        }
        return parsed;
    }

    std::string short_container_pin(const std::string& pin) {
        const auto parsed = parse_container_pin(pin);
        return parsed ? parsed->tag + "@" + parsed->digest.substr(7, 12) : pin;
    }

    const ContainerPolicy* BackendUtils::get_container_policy(const std::string& recipe,
                                                              const std::string& backend) {
        const BackendDescriptor* descriptor = descriptor_for(recipe);
        return descriptor ? descriptor->container_for(backend) : nullptr;
    }

    namespace {

    // A custom container version is resolved once per lemond process, mirroring
    // how a native backend resolves "latest" once; restart to re-resolve.
    std::mutex custom_pin_cache_mutex;
    std::map<std::string, std::string> custom_pin_cache;  // "<image>|<selection>" -> pin

    std::string installed_container_pin(const std::string& recipe, const std::string& backend) {
        std::ifstream file(fs::path(BackendUtils::get_install_directory(recipe, backend)) /
                           "version.txt");
        std::string pin;
        std::getline(file, pin);
        return pin.substr(0, pin.find_last_not_of(" \t\r\n") + 1);
    }

    }  // namespace

    std::string BackendUtils::get_backend_image(const std::string& recipe, const std::string& backend) {
        const ContainerPolicy* policy = get_container_policy(recipe, backend);
        if (!policy) {
            throw std::runtime_error(recipe + ":" + backend + " is not a container backend");
        }
        // A launch runs the image its version marker records: a fresh registry
        // answer could name a newer tag whose image was never pulled. Only an
        // uninstalled backend asks what the chosen pin would fetch.
        std::string pin = installed_container_pin(recipe, backend);
        if (pin.empty() || !parse_container_pin(pin)) {
            pin = get_effective_container_pin(recipe, backend);
        }
        const auto parsed = parse_container_pin(pin);
        if (!parsed) {
            throw std::runtime_error("backend_versions.json pins " + recipe + ":" + backend +
                                     " to '" + pin + "', which is not <tag>@sha256:<digest>");
        }
        return policy->image + "@" + parsed->digest;
    }

    std::string BackendUtils::get_effective_container_pin(const std::string& recipe,
                                                          const std::string& backend) {
        const ContainerPolicy* policy = get_container_policy(recipe, backend);
        if (!policy) {
            throw std::runtime_error(recipe + ":" + backend + " is not a container backend");
        }
        const std::string builtin = get_backend_version(recipe, backend);
        auto* cfg = RuntimeConfig::global();
        const bool custom_allowed = cfg && cfg->custom_backend_versions();
        const std::string selection =
            custom_allowed ? get_bin_config_value(recipe, backend) : "";
        if (!custom_allowed || selection.empty() || selection == "builtin") {
            return builtin;  // The default pin: no registry round trip.
        }

        const bool is_path = utils::looks_like_path(selection);
        const std::string cache_key = policy->image + "|" + selection;
        if (!is_path) {
            std::lock_guard<std::mutex> lock(custom_pin_cache_mutex);
            const auto cached = custom_pin_cache.find(cache_key);
            if (cached != custom_pin_cache.end()) {
                return cached->second;
            }
        }

        // Gather what the registry says about the requested tag; a selection of
        // "latest" names the newest published tag.
        std::string resolved;
        std::string resolution_error;
        if (is_path) {
            // The policy reports the path error; nothing to resolve.
        } else if (cfg->offline() || cfg->no_fetch_executables()) {
            resolution_error = cfg->offline() ? "offline mode"
                                              : "fetching executable artifacts is disabled";
        } else {
            try {
                utils::ContainerRegistry registry;
                const auto image = utils::ContainerRegistry::parse_image(policy->image);
                if (!image) {
                    throw std::runtime_error(policy->image + " is not a <registry>/<repository> "
                                             "reference");
                }
                std::string tag = selection;
                if (tag == "latest") {
                    tag = utils::ContainerRegistry::newest_tag(registry.list_tags(*image));
                    if (tag.empty()) {
                        throw std::runtime_error("the registry publishes no tags for " +
                                                 policy->image);
                    }
                }
                resolved = tag + "@" + registry.digest(*image, tag);
            } catch (const std::exception& e) {
                resolution_error = e.what();
            }
        }

        const std::string installed = installed_container_pin(recipe, backend);
        const ContainerPinResolution resolution = resolve_container_pin(
            recipe, backend, custom_allowed, selection, is_path, builtin, installed, resolved,
            resolution_error);
        if (!resolution.error.empty()) {
            throw std::runtime_error(resolution.error);
        }
        if (resolution.used_installed_fallback) {
            LOG(WARNING, "BackendUtils") << "could not resolve " << recipe << ":" << backend
                                         << " version '" << selection << "' (" << resolution_error
                                         << "); using installed version "
                                         << container_pin_tag(installed) << std::endl;
        } else {
            // Only a live digest is cached, so a later run can retry a registry
            // that was briefly unreachable.
            std::lock_guard<std::mutex> lock(custom_pin_cache_mutex);
            custom_pin_cache[cache_key] = resolution.pin;
        }
        return resolution.pin;
    }

    std::vector<std::string> BackendUtils::list_container_versions(const std::string& recipe,
                                                                   const std::string& backend) {
        const ContainerPolicy* policy = get_container_policy(recipe, backend);
        if (!policy) {
            throw std::runtime_error(recipe + ":" + backend + " is not a container backend");
        }
        const auto image = utils::ContainerRegistry::parse_image(policy->image);
        if (!image) {
            throw std::runtime_error(policy->image + " is not a <registry>/<repository> reference");
        }
        return utils::ContainerRegistry().list_tags(*image);
    }

    std::string BackendUtils::get_installed_backend_image(const std::string& recipe,
                                                          const std::string& backend) {
        const ContainerPolicy* policy = get_container_policy(recipe, backend);
        if (!policy) {
            return "";
        }
        std::ifstream file(fs::path(get_install_directory(recipe, backend)) / "version.txt");
        std::string pin;
        std::getline(file, pin);
        const auto parsed = parse_container_pin(pin.substr(0, pin.find_last_not_of(" \t\r\n") + 1));
        return parsed ? policy->image + "@" + parsed->digest : "";
    }

    std::vector<std::string> BackendUtils::get_installed_backend_images(const std::string& recipe,
                                                                        const std::string& backend) {
        const std::string current = get_installed_backend_image(recipe, backend);
        if (current.empty()) {
            return {};
        }
        std::vector<std::string> images = {current};
        const std::string digest = current.substr(current.find('@'));
        for (const auto& former : get_container_policy(recipe, backend)->former_images) {
            images.push_back(former + digest);
        }
        return images;
    }

    std::vector<std::string> BackendUtils::get_present_installed_images(
        const utils::ContainerManager& manager, const std::string& recipe, const std::string& backend) {
        std::vector<std::string> present;
        for (const auto& image : get_installed_backend_images(recipe, backend)) {
            if (manager.has_image(image)) {
                present.push_back(image);
            }
        }
        return present;
    }

    std::string BackendUtils::get_backend_version(const std::string& recipe, const std::string& backend) {
        std::string resolved_backend = backend;
        if (recipe_has_rocm_channels(recipe) && backend == "rocm") {
            // Map "rocm" to the appropriate channel based on config
            std::string channel = "stable";  // default to stable for now
            if (auto* cfg = RuntimeConfig::global()) {
                channel = cfg->rocm_channel_for_recipe(recipe);
            }
            resolved_backend = "rocm-" + channel;
        }

        std::string config_path = utils::get_resource_path("resources/backend_versions.json");

        json config = utils::JsonUtils::load_from_file(config_path);

        if (!config.contains(recipe) || !config[recipe].is_object()) {
            throw std::runtime_error("backend_versions.json is missing '" + recipe + "' section");
        }

        const auto& recipe_config = config[recipe];
        const std::string backend_id = recipe + ":" + resolved_backend;

        if (!recipe_config.contains(resolved_backend) || !recipe_config[resolved_backend].is_string()) {
            throw std::runtime_error("backend_versions.json is missing version for backend: " + backend_id);
        }

        std::string version = recipe_config[resolved_backend].get<std::string>();
        return version;
    }

    void BackendUtils::install_from_github(const BackendSpec& spec,
                                           const std::string& expected_version,
                                           const std::string& repo,
                                           const std::string& asset_pattern,
                                           const std::string& backend,
                                           DownloadProgressCallback progress_cb,
                                           const std::string& archive_subdir,
                                           const std::string& url,
                                           const std::string& release_dir) {
        std::string install_dir;
        std::string version_file;
        std::string exe_path = find_external_backend_binary(spec.recipe, backend);
        bool needs_install = exe_path.empty();
        const bool track_cuda_asset = spec.recipe == "llamacpp" && backend == "cuda";

        if (needs_install) {
            install_dir = release_dir.empty() ? get_install_directory(spec.recipe, backend) : release_dir;
            version_file = get_version_file(install_dir);

            // Check if already installed with correct version
            exe_path = find_executable_in_install_dir(install_dir, spec.binary);
            needs_install = exe_path.empty();
            if (!needs_install && spec.additional_assets_fn) {
                for (const auto& asset : spec.additional_assets_fn(backend, expected_version)) {
                    if (!asset.is_complete(install_dir)) {
                        needs_install = true;
                        break;
                    }
                }
            }

            if (!needs_install && spec.build_matches && !spec.build_matches(install_dir, asset_pattern)) {
                needs_install = true;
            } else if (!needs_install && fs::exists(version_file)) {
                std::string installed_version;
                std::ifstream vf(version_file);
                std::getline(vf, installed_version);
                vf.close();

                if (installed_version != expected_version) {
                    LOG(INFO, spec.log_name()) << "Upgrading " << spec.binary << " from " << installed_version
                            << " to " << expected_version << std::endl;
                    needs_install = true;
                    // NOTE: do NOT remove install_dir here. The existing working
                    // binary is kept in place until the replacement has been
                    // downloaded, extracted, and verified; the atomic swap below
                    // (commit_staged_install) handles removal so an interrupted
                    // download cannot leave the backend with no usable binary.
                }
            } else if (!needs_install && !expected_version.empty()) {
                // If the executable exists but version.txt is missing, SystemInfo
                // reports update_required because it cannot prove the installed
                // binary matches the current Lemonade baseline. Treat this like a
                // version mismatch rather than a 0B no-op completion.
                LOG(INFO, spec.log_name()) << "Installed executable is missing version.txt; reinstalling "
                        << spec.binary << " version " << expected_version << std::endl;
                needs_install = true;
                // See note above: removal is deferred to the verified atomic swap.
            }

            if (!needs_install && track_cuda_asset) {
                std::ifstream marker(fs::path(install_dir) / "cuda_asset.txt");
                std::string installed_asset;
                std::getline(marker, installed_asset);
                if (!system_info_detail::llamacpp_cuda_asset_matches(installed_asset, asset_pattern)) {
                    LOG(INFO, spec.log_name()) << "CUDA asset changed or unrecorded; installing "
                                               << asset_pattern << std::endl;
                    needs_install = true;
                }
            }
        }

        if (needs_install) {
            const auto additional_assets = spec.additional_assets_fn
                ? spec.additional_assets_fn(backend, expected_version) : std::vector<BackendAsset>{};
            const int asset_count = 1 + static_cast<int>(additional_assets.size());
            LOG(INFO, spec.log_name()) << "Installing " << spec.binary << " (version: "
                    << expected_version << ")" << std::endl;

            // Resolve any '*' wildcard in the asset name (e.g. the macOS runner
            // version in sd-cpp's Darwin asset) to the concrete published name
            // before building any download URL. No-op when there is no wildcard.
            const std::string filename = url.empty()
                ? (spec.resolve_asset_fn
                       ? (asset_pattern.find('*') != std::string::npos
                              ? spec.resolve_asset_fn(backend, expected_version, asset_pattern)
                              : asset_pattern)
                       : resolve_asset_wildcard(repo, expected_version, asset_pattern, spec))
                : asset_pattern;

            // Stage the new install in a sibling directory so the currently
            // installed (working) binary is left untouched until the download is
            // complete, extracted, and verified. Only then is staging atomically
            // swapped into place (see commit_staged_install below), so a slow or
            // interrupted download never destroys a working binary.
            const std::string staging_dir = install_dir + ".staging";
            std::error_code staging_ec;
            utils::remove_all_long(staging_dir, staging_ec);  // a leftover from a prior attempt
            std::error_code backup_ec;
            utils::remove_all_long(install_dir + ".old", backup_ec);  // and an orphaned swap backup
            if (backup_ec) {
                // Best effort: the swap needs that name free either way.
                LOG(DEBUG, spec.log_name()) << "Could not clear " << install_dir
                                            << ".old: " << backup_ec.message() << std::endl;
            }
            // If a stale staging tree could not be cleared (e.g. a locked file on
            // Windows), fail rather than extracting into it — a leftover binary
            // could otherwise satisfy verification and get promoted as a stale or
            // mixed install over the working one.
            if (fs::exists(utils::long_path(staging_dir))) {
                throw std::runtime_error("Could not clear stale staging directory: " + staging_dir +
                                         (staging_ec ? " (" + staging_ec.message() + ")" : ""));
            }
            fs::create_directories(utils::long_path(staging_dir));

            // Remove the staging tree on any early exit (exception) before the
            // swap, so a failed download/extraction never leaves a half-built
            // tree behind for the next attempt to trip over.
            struct StagingGuard {
                const std::string& dir;
                bool active = true;
                ~StagingGuard() {
                    if (active) {
                        std::error_code ec;
                        utils::remove_all_long(dir, ec);
                    }
                }
            } staging_guard{staging_dir};

            // Download archive to cache directory.
            // Preserve the actual filename (sanitised for use in a path) so that
            // extract_archive() dispatches to the correct extractor based on extension,
            // and architecture-specific assets (e.g. sm_86 vs sm_89) don't collide.
            // /tmp is often RAM-backed tmpfs, too small for a multi-GB direct-URL
            // bundle, so that goes under the backend bin dir like TheRock's tarballs.
            fs::path cache_dir = url.empty() ? fs::temp_directory_path()
                                             : get_backend_download_cache_dir();
            fs::create_directories(cache_dir);
            std::string zip_name = backend.empty() ? spec.recipe : spec.recipe + "_" + backend;
            std::string safe_filename = filename;
            for (char& ch : safe_filename) {
                if (ch == '/' || ch == '\\' || ch == ':') ch = '_';
            }
            std::string zip_path = (cache_dir / (zip_name + "_" + expected_version + "_" + safe_filename)).string();

            LOG(DEBUG, spec.log_name()) << "Downloading to: " << zip_path << std::endl;

            // Remove the downloaded archive on ANY exit from here on — success
            // OR exception, including a throw from commit_staged_install() below
            // (a swap/rename failure) — so the cache archive is never leaked.
            struct ZipGuard {
                const std::string& path;
                ~ZipGuard() {
                    std::error_code ec;
                    fs::remove(path, ec);
                }
            } zip_guard{zip_path};

            const std::string source = BackendUtils::effective_backend_source();
            const std::string endpoint = modelscope_endpoint();
            auto asset_url = [&](const std::string& name) {
                return url.empty()
                    ? backend_source::release_asset_url(source, endpoint, repo, expected_version, name)
                    : url;
            };
            auto expected_hash_for = [&](const std::string& name) {
                std::string hash =
                    lookup_expected_asset_hash(source, spec.recipe, backend, expected_version, repo, name);
                if (hash.empty() && spec.asset_hash_fn) {
                    hash = spec.asset_hash_fn(expected_version, name);
                }
                if (!release_dir.empty() && hash.empty()) {
                    return published_sha256(source, endpoint, repo, expected_version, name);
                }
                return url.empty()
                    ? backend_source::require_pinned_hash(source, hash, repo + "@" + expected_version + "/" + name)
                    : backend_source::require_url_hash(hash, url);
            };
            if (!url.empty()) {
                LOG(INFO, spec.log_name()) << "Downloading " << url
                                           << (backend_source::is_modelscope(source)
                                                   ? " (published outside GitHub, so not on the ModelScope mirror)"
                                                   : "")
                                           << std::endl;
            } else if (backend_source::is_modelscope(source)) {
                LOG(INFO, spec.log_name()) << "Downloading " << repo << "@" << expected_version
                                           << " from the ModelScope mirror" << std::endl;
            }

            // Decide single-file vs. split-archive without hitting the GitHub
            // Releases API (which is rate-limited to 60 req/hr per IP, and
            // 5000/hr even with a token — both insufficient for shared CI
            // runners). For backends that opt in via supports_split_archive,
            // probe a tiny `{base}.partcount` manifest published alongside
            // the parts: HTTP 200 means split, with the body giving N; 404
            // falls through to the single-file path. Non-split backends skip
            // this entirely so their install logs stay quiet.
            std::string base;
            std::string ext;
            if (is_tarball(filename)) {
                base = filename.substr(0, filename.size() - 7);  // strip ".tar.gz"
                ext = ".tar.gz";
            } else if (is_zip(filename)) {
                base = filename.substr(0, filename.size() - 4);  // strip ".zip"
                ext = ".zip";
            }

            bool is_split = false;
            std::vector<std::string> part_assets;
            if (spec.supports_split_archive && url.empty()) {
                const std::string partcount_url = asset_url(base + ".partcount");
                auto resp = utils::HttpClient::get(partcount_url);
                if (resp.status_code == 200) {
                    int total_parts = 0;
                    try {
                        std::string body = resp.body;
                        while (!body.empty()
                               && std::isspace(static_cast<unsigned char>(body.back()))) {
                            body.pop_back();
                        }
                        total_parts = std::stoi(body);
                    } catch (const std::exception& e) {
                        throw std::runtime_error(
                            "Malformed partcount at " + partcount_url + ": " + e.what());
                    }
                    if (total_parts < 1 || total_parts > 99) {
                        throw std::runtime_error(
                            "partcount out of range (1..99) at " + partcount_url
                            + ": got " + std::to_string(total_parts));
                    }
                    auto two_digit = [](int n) {
                        std::string s = std::to_string(n);
                        return s.size() < 2 ? std::string(2 - s.size(), '0') + s : s;
                    };
                    const std::string total_padded = two_digit(total_parts);
                    for (int i = 1; i <= total_parts; ++i) {
                        part_assets.push_back(base + ".part" + two_digit(i)
                                              + "-of-" + total_padded + ext);
                    }
                    is_split = true;
                } else if (resp.status_code != 404) {
                    throw std::runtime_error(
                        "Unexpected HTTP " + std::to_string(resp.status_code)
                        + " when probing " + partcount_url);
                }
                // 404 = no manifest = single-file release; fall through.
            }
            if (!is_split) {
                const std::string download_url = asset_url(filename);
                LOG(DEBUG, spec.log_name()) << "Downloading from: " << download_url << std::endl;

                utils::ProgressCallback http_progress_cb;
                if (progress_cb) {
                    http_progress_cb = [&progress_cb, &filename, asset_count](size_t downloaded, size_t total) -> bool {
                        DownloadProgress p;
                        p.file = filename;
                        p.file_index = 1;
                        p.total_files = asset_count;
                        p.bytes_downloaded = downloaded;
                        p.bytes_total = total;
                        p.percent = total > 0 ? static_cast<int>((downloaded * 100) / total) : 0;
                        p.complete = false;  // Don't signal complete until extraction is done
                        return progress_cb(p);
                    };
                } else {
                    http_progress_cb = utils::create_throttled_progress_callback();
                }

                utils::DownloadOptions archive_download_opts;
                archive_download_opts.expected_hash = expected_hash_for(filename);
                archive_download_opts.resume_partial = false;
                // AMD's frameworks CDN intermittently answers a valid file with 403.
                archive_download_opts.retry_forbidden = !url.empty();

                auto download_result = utils::HttpClient::download_file(
                    download_url, zip_path, http_progress_cb, {}, archive_download_opts);

                if (!download_result.success) {
                    throw std::runtime_error("Failed to download " + spec.binary + " from: " + download_url +
                                             " - " + download_result.error_message);
                }
            } else {
                // Split-archive path. Part names are known up front, but the
                // total byte size is not. Report per-part bytes and let the
                // caller/frontend aggregate by file_index / total_files.
                LOG(INFO, spec.log_name()) << "Downloading " << part_assets.size()
                                           << " split parts from " << repo << "@"
                                           << expected_version << std::endl;

                std::ofstream combined(zip_path, std::ios::binary);
                int part_index = 0;
                const int total_parts = static_cast<int>(part_assets.size());
                for (const auto& part_filename : part_assets) {
                    ++part_index;
                    std::string part_url = asset_url(part_filename);
                    std::string part_path = zip_path + ".part" + std::to_string(part_index - 1);

                    LOG(DEBUG, spec.log_name()) << "Downloading part "
                                                << part_index << "/" << total_parts
                                                << ": " << part_filename << std::endl;

                    // Per-part progress wrapper. Keep byte fields scoped to
                    // the current part; do not synthesize total_download_size
                    // unless the true total across all parts is known.
                    utils::ProgressCallback part_http_cb;
                    if (progress_cb) {
                        int idx_snapshot = part_index;
                        std::string name_snapshot = part_filename;
                        part_http_cb = [&progress_cb, name_snapshot, idx_snapshot, total_parts]
                                      (size_t downloaded, size_t total) -> bool {
                            DownloadProgress p;
                            p.file = name_snapshot;
                            p.file_index = idx_snapshot;
                            p.total_files = total_parts;
                            p.bytes_downloaded = downloaded;
                            p.bytes_total = total;
                            p.percent = total > 0
                                ? static_cast<int>((downloaded * 100) / total)
                                : 0;
                            p.complete = false;
                            return progress_cb(p);
                        };
                    } else {
                        part_http_cb = utils::create_throttled_progress_callback();
                    }

                    utils::DownloadOptions part_download_opts;
                    part_download_opts.expected_hash = expected_hash_for(part_filename);
                    part_download_opts.resume_partial = false;

                    auto part_result = utils::HttpClient::download_file(
                        part_url, part_path, part_http_cb, {}, part_download_opts);

                    if (!part_result.success) {
                        combined.close();
                        fs::remove(part_path);
                        throw std::runtime_error("Failed to download " + part_filename + " from: " + part_url +
                                                 " - " + part_result.error_message);
                    }

                    // Append part to the combined archive
                    std::ifstream part_in(part_path, std::ios::binary);
                    combined << part_in.rdbuf();
                    part_in.close();
                    fs::remove(part_path);
                }
                combined.close();
            }

            LOG(DEBUG, spec.log_name()) << "Download complete!" << std::endl;

            // Verify the downloaded file
            if (!fs::exists(zip_path)) {
                throw std::runtime_error("Downloaded archive does not exist: " + zip_path);
            }

            std::uintmax_t file_size = fs::file_size(zip_path);
            LOG(DEBUG, spec.log_name()) << "Downloaded archive file size: "
                    << (file_size / 1024 / 1024) << " MB" << std::endl;

            // Extract into the staging directory (NOT install_dir) so a failed
            // extraction cannot destroy the currently-installed binary. The
            // staging guard removes the partial tree when we throw.
            if (!extract_archive(zip_path, staging_dir, spec.log_name())) {
                throw std::runtime_error("Failed to extract archive: " + zip_path);
            }
            if (!archive_subdir.empty()) {
                keep_archive_subdir(staging_dir, archive_subdir);
            }
            if (spec.build_matches && !spec.build_matches(staging_dir, filename)) {
                throw std::runtime_error("Downloaded archive does not contain the requested backend build: " + filename);
            }

            for (size_t i = 0; i < additional_assets.size(); ++i) {
                const auto& asset = additional_assets[i];
                if (!utils::is_safe_path_component(asset.directory)) {
                    throw std::runtime_error("Invalid backend asset directory: " + asset.directory);
                }
                const std::string name = resolve_asset_wildcard(
                    repo, expected_version, asset.filename, spec);
                const std::string path = (fs::path(staging_dir).parent_path() /
                    (spec.recipe + "_" + backend + "_" + name)).string();
                ZipGuard extra_guard{path};
                utils::ProgressCallback report;
                if (progress_cb) {
                    report = [&, i](size_t downloaded, size_t total) {
                        DownloadProgress p;
                        p.file = name;
                        p.file_index = static_cast<int>(i) + 2;
                        p.total_files = asset_count;
                        p.bytes_downloaded = downloaded;
                        p.bytes_total = total;
                        p.percent = total > 0 ? static_cast<int>(downloaded * 100 / total) : 0;
                        return progress_cb(p);
                    };
                }
                utils::DownloadOptions opts;
                opts.expected_hash = lookup_expected_asset_hash(
                    source, spec.recipe, backend, expected_version, repo, name);
                opts.expected_hash = backend_source::require_pinned_hash(
                    source, opts.expected_hash, repo + "@" + expected_version + "/" + name);
                if (opts.expected_hash.empty() && spec.asset_hash_fn) {
                    opts.expected_hash = spec.asset_hash_fn(expected_version, name);
                }
                const auto result = utils::HttpClient::download_file(
                    asset_url(name), path, report, {}, opts);
                if (!result.success) {
                    throw std::runtime_error("Failed to download " + name + ": " + result.error_message);
                }
                const std::string destination = (fs::path(staging_dir) / asset.directory).string();
                if (!extract_archive(path, destination, spec.log_name()) ||
                    !asset.is_complete(staging_dir)) {
                    throw std::runtime_error("Incomplete backend asset: " + name);
                }
            }

            // Save version info into the staging tree so it travels with the
            // atomic swap below. Fail cleanly on a write error rather than
            // promoting a backend with no version.txt (which would make the next
            // status check force an unnecessary reinstall).
            {
                const std::string staged_version_file = (fs::path(staging_dir) / "version.txt").string();
                std::ofstream vf(staged_version_file);
                vf << expected_version;
                vf.flush();
                if (!vf.good()) {
                    throw std::runtime_error("Failed to write version file: " + staged_version_file);
                }
            }

            if (track_cuda_asset) {
                const auto marker = fs::path(staging_dir) / "cuda_asset.txt";
                std::ofstream out(marker);
                out << filename;
                out.flush();
                if (!out.good()) {
                    throw std::runtime_error("Failed to write CUDA asset marker: " + marker.string());
                }
            }

            // Normalize executable permissions for every regular file in the
            // staging tree.  Archives may place binaries under bin/ or directly
            // in the tree root (the llama.cpp Vulkan tarball does the latter),
            // and tarballs may strip the execute bit.  Recurse over the whole
            // tree so no layout is missed.  Fixing in staging (not post-swap)
            // preserves rollback on chmod failure.  On Windows chmod is a no-op.
            #ifndef _WIN32
            {
                for (const auto& entry : fs::recursive_directory_iterator(staging_dir)) {
                    if (entry.is_regular_file()) {
                        if (chmod(entry.path().c_str(), 0755) != 0) {
                            std::error_code ec;
                            ec.assign(errno, std::generic_category());
                            throw std::runtime_error(
                                "Failed to set executable permission on staged file "
                                + entry.path().string() + ": " + ec.message());
                        }
                    }
                }
            }
            #endif

            // Verify the staged tree contains the executable, then atomically
            // swap it into place. commit_staged_install keeps a recoverable .old
            // backup across the swap: it removes the staging tree and leaves
            // install_dir untouched on verification failure (returns ""), and on
            // a swap (rename) failure it rolls the backup back and throws — so a
            // botched download/extraction/swap never destroys the working binary.
            exe_path = commit_staged_install(staging_dir, install_dir, spec.binary);
            if (exe_path.empty()) {
                LOG(ERROR, spec.log_name()) << "Extraction completed but executable not found" << std::endl;
                throw std::runtime_error("Extraction failed: executable not found");
            }
            // Swap succeeded: staging was consumed by the rename, so disarm the guard.
            staging_guard.active = false;

            LOG(DEBUG, spec.log_name()) << "Executable verified at: " << exe_path << std::endl;

            // (The downloaded archive is removed by zip_guard on scope exit.)

            // Send completion event now that installation is fully done.
            // For split archives the combined on-disk size is only known after
            // all parts have been downloaded, so intermediate progress events
            // intentionally do not claim a total_download_size.
            if (progress_cb) {
                const int archive_total_files = is_split ? static_cast<int>(part_assets.size()) : asset_count;
                DownloadProgress p;
                p.file = filename;
                p.file_index = archive_total_files;
                p.total_files = archive_total_files;
                if (!is_split && additional_assets.empty()) {
                    p.bytes_downloaded = static_cast<size_t>(file_size);
                    p.bytes_total = static_cast<size_t>(file_size);
                    p.total_download_size = static_cast<size_t>(file_size);
                }
                p.percent = 100;
                p.complete = true;
                progress_cb(p);
            }

            LOG(DEBUG, spec.log_name()) << "Installation complete!" << std::endl;
        } else {
            LOG(DEBUG, spec.log_name()) << "Found executable at: " << exe_path << std::endl;

            // Even if already installed, send a completion event so callers know it's done
            if (progress_cb) {
                DownloadProgress p;
                p.file = asset_pattern;
                p.file_index = 1;
                p.total_files = 1;
                p.bytes_downloaded = 0;
                p.bytes_total = 0;
                p.percent = 100;
                p.complete = true;
                progress_cb(p);
            }
        }
    }
    namespace {
        // Track whether the DownloadProgressCallback returned false (user
        // cancellation) during a wheel installation. This prevents
        // install_rocm_runtime from falling back to the tarball after a
        // user-initiated cancel.
        thread_local bool g_therock_wheels_cancelled = false;

        void reset_therock_wheels_cancelled() {
            g_therock_wheels_cancelled = false;
        }

        bool get_therock_wheels_cancelled() {
            return g_therock_wheels_cancelled;
        }

        // Non-throwing fs overloads so a bogus user-supplied path reports
        // "not a root" instead of throwing.
        std::optional<fs::path> validate_rocm_root(const fs::path& root) {
            std::error_code ec;
            if (root.empty() || !fs::exists(root, ec)) {
                return std::nullopt;
            }
#ifdef _WIN32
            // ROCm 5.x/6.x ship bin\amdhip64.dll; ROCm 7.x version-suffixes it
            // (bin\amdhip64_7.dll). Accept amdhip64.dll or amdhip64_<digits>.dll,
            // not arbitrary suffixes like amdhip64_backup.dll.
            const auto is_hip_runtime = [](const std::string& name) {
                if (name == "amdhip64.dll") {
                    return true;
                }
                static const std::string prefix = "amdhip64_";
                static const std::string suffix = ".dll";
                if (name.size() <= prefix.size() + suffix.size() ||
                    name.compare(0, prefix.size(), prefix) != 0 ||
                    name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) {
                    return false;
                }
                const auto digits = name.substr(
                    prefix.size(), name.size() - prefix.size() - suffix.size());
                return std::all_of(digits.begin(), digits.end(),
                                   [](unsigned char c) { return std::isdigit(c); });
            };
            for (const char* subdir : {"bin", "lib"}) {
                const fs::path dir = root / subdir;
                if (!fs::is_directory(dir, ec)) {
                    continue;
                }
                for (fs::directory_iterator it(dir, ec), end; it != end && !ec; it.increment(ec)) {
                    if (it->is_regular_file(ec) &&
                        is_hip_runtime(it->path().filename().string())) {
                        return root;
                    }
                }
            }
#else
            for (const char* lib_subdir : {"lib", "lib64"}) {
                if (fs::exists(root / lib_subdir / "libamdhip64.so", ec)) {
                    return root;
                }
            }
#endif
            return std::nullopt;
        }

        std::optional<fs::path> query_rocm_sdk_root() {
#ifdef _WIN32
            // SearchPathA (used by find_executable_in_path) does not append a
            // default extension, so the console-script shim must be named
            // explicitly. CreateProcess resolves the .exe for the spawn itself.
            const char* rocm_sdk_exe = "rocm-sdk.exe";
#else
            const char* rocm_sdk_exe = "rocm-sdk";
#endif
            if (utils::find_executable_in_path(rocm_sdk_exe).empty()) {
                return std::nullopt;
            }

            // run_process_with_output merges the child's stderr into stdout, and
            // rocm-sdk is a Python console script that may emit warnings there.
            // Collect every line and pick the first that validates, rather than
            // trusting the first line (which could be a warning).
            std::vector<std::string> lines;
            auto on_line = [&lines](const std::string& line) {
                lines.push_back(line);
                return true;
            };

            int rc = utils::ProcessManager::run_process_with_output(
                "rocm-sdk", {"path", "--root"}, on_line, /*working_dir=*/"",
                /*timeout_seconds=*/5);
            if (rc != 0) {
                LOG(DEBUG, "BackendUtils") << "rocm-sdk path --root exited with " << rc
                          << "; ignoring" << std::endl;
                return std::nullopt;
            }

            for (const auto& candidate : BackendUtils::pick_rocm_root_candidates(lines)) {
                if (auto root = validate_rocm_root(fs::path(candidate))) {
                    return root;
                }
            }
            return std::nullopt;
        }
    }  // namespace

    std::optional<fs::path> BackendUtils::resolve_rocm_root(bool* resolved_explicitly) {
        if (resolved_explicitly) {
            *resolved_explicitly = false;
        }

        if (const char* env = std::getenv("ROCM_PATH"); env && *env != '\0') {
            if (auto root = validate_rocm_root(fs::path(env))) {
                if (resolved_explicitly) {
                    *resolved_explicitly = true;
                }
                LOG(DEBUG, "BackendUtils") << "Resolved ROCm root from ROCM_PATH: "
                          << root->string() << std::endl;
                return root;
            }
            LOG(DEBUG, "BackendUtils") << "ROCM_PATH=" << env
                      << " has no HIP runtime; trying other sources" << std::endl;
        }

        if (auto sdk_root = query_rocm_sdk_root()) {
            if (resolved_explicitly) {
                *resolved_explicitly = true;
            }
            LOG(DEBUG, "BackendUtils") << "Resolved ROCm root from rocm-sdk: "
                      << sdk_root->string() << std::endl;
            return *sdk_root;
        }

#ifdef _WIN32
        // The AMD HIP SDK installer sets HIP_PATH; treat it as the platform
        // default (like /opt/rocm on Linux), not a user selection.
        if (const char* hip = std::getenv("HIP_PATH"); hip && *hip != '\0') {
            if (auto root = validate_rocm_root(fs::path(hip))) {
                LOG(DEBUG, "BackendUtils") << "Resolved ROCm root at default HIP_PATH: "
                          << root->string() << std::endl;
                return root;
            }
        }
#else
        if (auto root = validate_rocm_root("/opt/rocm")) {
            LOG(DEBUG, "BackendUtils") << "Resolved ROCm root at default /opt/rocm" << std::endl;
            return root;
        }
#endif

        return std::nullopt;
    }

    std::vector<std::string> BackendUtils::pick_rocm_root_candidates(
        const std::vector<std::string>& lines) {
        std::vector<std::string> candidates;
        for (const auto& line : lines) {
            const auto first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) {
                continue;
            }
            const auto last = line.find_last_not_of(" \t\r\n");
            std::string trimmed = line.substr(first, last - first + 1);
            if (fs::path(trimmed).is_absolute()) {
                candidates.push_back(std::move(trimmed));
            }
        }
        return candidates;
    }

    std::string BackendUtils::read_rocm_version_from_root(const fs::path& root) {
        const std::vector<fs::path> version_paths = {
            root / ".info" / "version",
            root / "share" / "rocm" / "version",
            root / "version"
        };
        for (const auto& version_path : version_paths) {
            std::error_code ec;
            if (!fs::exists(version_path, ec)) {
                continue;
            }
            std::ifstream file(version_path);
            if (!file.is_open()) {
                continue;
            }
            std::string line;
            std::getline(file, line);
            const auto first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) {
                continue;
            }
            const auto last = line.find_last_not_of(" \t\r\n");
            return line.substr(first, last - first + 1);
        }
        return "";
    }

    std::string BackendUtils::get_therock_install_dir(const std::string& arch, const std::string& version) {
        fs::path therock_base = fs::path(utils::get_downloaded_bin_dir()) / "therock";
        return (therock_base / (arch + "-" + version)).string();
    }

    std::string BackendUtils::get_therock_wheel_dir(const std::string& arch, const std::string& version) {
        fs::path base = fs::path(utils::get_downloaded_bin_dir()) / "therock-wheels";
        return (base / (arch + "-" + version)).string();
    }

    namespace {
        // backend_versions.json is a build resource. Parse once so the
        // thermrock install path can look up the URL mapping. Thread-safe:
        // C++11 guarantees a single, synchronized initialization of a
        // function-local static.
        const json& backend_versions_config() {
            static const json config = utils::JsonUtils::load_from_file(
                utils::get_resource_path("resources/backend_versions.json"));
            return config;
        }
    }  // namespace

    namespace {
        // Locate a Python interpreter that can create virtual environments.
        std::string find_python_for_venv() {
#ifdef _WIN32
            const std::vector<std::string> names = {"python.exe", "python3.exe"};
#else
            const std::vector<std::string> names = {"python3", "python"};
#endif
            for (const auto& name : names) {
                std::string path = utils::find_executable_in_path(name);
                if (path.empty()) {
                    continue;
                }
#ifdef _WIN32
                // Skip the Microsoft Store alias: it pops the Store UI and stalls
                // the probe ~30 s instead of running Python.
                std::string lower = path;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lower.find("windowsapps") != std::string::npos) {
                    continue;
                }
#endif
                // Confirm venv can actually build a working environment. On
                // Debian/Ubuntu `import venv` succeeds without python3-venv, but
                // `python -m venv` then fails on the missing ensurepip; probing
                // both up front makes the tarball fallback immediate.
                int rc = utils::ProcessManager::run_process_with_output(
                    path, {"-c", "import venv, ensurepip"}, nullptr, /*working_dir=*/"",
                    /*timeout_seconds=*/30);
                if (rc == 0) {
                    return path;
                }
            }
            return "";
        }

        // Ask the managed venv's Python where the ROCm runtime libraries landed.
        // The rocm-sdk-core/-libraries wheels expose them under
        // _rocm_sdk_core/{bin,lib} and _rocm_sdk_libraries/{bin,lib}; we print
        // every candidate and keep the directories that actually exist so the
        // logic is correct on both Windows (bin) and Linux (lib).
        std::vector<std::string> query_wheel_runtime_dirs(const std::string& venv_python) {
            // Print candidate {bin,lib,llvm} dirs for each rocm-sdk runtime package.
            // Keep it tolerant: a missing package or a namespace package (whose
            // __file__ is None in kpack-split mode) must not abort the probe, so
            // each import is guarded and __path__ is used as a fallback root.
            static const char* probe =
#ifdef _WIN32
                "import importlib,os\n"
                "for m in ('_rocm_sdk_core','_rocm_sdk_libraries'):\n"
                "    try:\n"
                "        mod=importlib.import_module(m)\n"
                "    except Exception:\n"
                "        continue\n"
                "    root=os.path.dirname(mod.__file__) if getattr(mod,'__file__',None) "
                "else (list(getattr(mod,'__path__',[]))[:1] or [''])[0]\n"
                "    if not root:\n"
                "        continue\n"
                "    for s in ('bin','lib',os.path.join('lib','llvm','bin')):\n"
                "        print(os.path.join(root,s))\n";
#else
                "import importlib,os\n"
                "for m in ('_rocm_sdk_core','_rocm_sdk_libraries'):\n"
                "    try:\n"
                "        mod=importlib.import_module(m)\n"
                "    except Exception:\n"
                "        continue\n"
                "    root=os.path.dirname(mod.__file__) if getattr(mod,'__file__',None) "
                "else (list(getattr(mod,'__path__',[]))[:1] or [''])[0]\n"
                "    if not root:\n"
                "        continue\n"
                "    for s in ('lib',os.path.join('lib','llvm','lib')):\n"
                "        print(os.path.join(root,s))\n";
#endif

            std::vector<std::string> lines;
            auto on_line = [&lines](const std::string& line) {
                lines.push_back(line);
                return true;
            };
            // -X utf8 so non-ASCII paths print as UTF-8 regardless of host locale.
            int rc = utils::ProcessManager::run_process_with_output(
                venv_python, {"-X", "utf8", "-c", probe}, on_line, /*working_dir=*/"",
                /*timeout_seconds=*/60);
            if (rc != 0) {
                return {};
            }

            std::vector<std::string> dirs;
            for (auto& line : lines) {
                std::string trimmed = line;
                while (!trimmed.empty() &&
                       (trimmed.back() == '\r' || trimmed.back() == '\n' ||
                        trimmed.back() == ' ' || trimmed.back() == '\t')) {
                    trimmed.pop_back();
                }
                std::error_code ec;
                if (!trimmed.empty() && fs::is_directory(utils::path_from_utf8(trimmed), ec)) {
                    dirs.push_back(trimmed);
                }
            }
            return dirs;
        }
    }  // namespace

    namespace {
        // OS-level lock keyed by TheRock version, held by every lemond for the
        // runtime it was built against. The kernel drops it when the process
        // exits, so a crash can never leave a runtime pinned forever.
        class RuntimeLock {
        public:
            // `contended` is set only when another process holds a conflicting lock,
            // so callers can tell that apart from the lock file being unopenable.
            static std::unique_ptr<RuntimeLock> try_acquire(const std::string& version, bool exclusive,
                                                            bool* contended = nullptr) {
                if (contended) {
                    *contended = false;
                }
                const fs::path dir = utils::path_from_utf8(utils::get_downloaded_bin_dir()) / "therock-locks";
                std::error_code ec;
                fs::create_directories(dir, ec);
                const fs::path file = dir / (version + ".lock");
#ifdef _WIN32
                HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    return nullptr;
                }
                OVERLAPPED ov = {};
                DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
                if (!LockFileEx(h, flags, 0, 1, 0, &ov)) {
                    if (contended) {
                        *contended = GetLastError() == ERROR_LOCK_VIOLATION;
                    }
                    CloseHandle(h);
                    return nullptr;
                }
                return std::unique_ptr<RuntimeLock>(new RuntimeLock(h));
#else
                // NFS emulates flock() with fcntl() byte-range locks, and an exclusive
                // one needs a descriptor opened for writing.
                int fd = open(file.c_str(), (exclusive ? O_RDWR : O_RDONLY) | O_CREAT | O_CLOEXEC, 0644);
                if (fd < 0) {
                    return nullptr;
                }
                if (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
                    if (contended) {
                        *contended = errno == EWOULDBLOCK;
                    }
                    close(fd);
                    return nullptr;
                }
                return std::unique_ptr<RuntimeLock>(new RuntimeLock(fd));
#endif
            }

            ~RuntimeLock() {
#ifdef _WIN32
                CloseHandle(handle_);
#else
                close(fd_);
#endif
            }

            RuntimeLock(const RuntimeLock&) = delete;
            RuntimeLock& operator=(const RuntimeLock&) = delete;

        private:
#ifdef _WIN32
            explicit RuntimeLock(HANDLE h) : handle_(h) {}
            HANDLE handle_;
#else
            explicit RuntimeLock(int fd) : fd_(fd) {}
            int fd_;
#endif
        };
    }  // namespace

    BackendUtils::RuntimePin BackendUtils::ensure_runtime_pin() {
        static std::mutex pin_mutex;
        static std::unique_ptr<RuntimeLock> pin_lock;
        std::lock_guard<std::mutex> guard(pin_mutex);
        if (pin_lock) {
            return RuntimePin::Held;
        }

        const json& config = backend_versions_config();
        if (!config.contains("therock") || !config["therock"].is_object() ||
            !config["therock"].contains("version") || !config["therock"]["version"].is_string()) {
            return RuntimePin::Held;
        }
        bool contended = false;
        pin_lock = RuntimeLock::try_acquire(config["therock"]["version"].get<std::string>(), false, &contended);
        if (pin_lock) {
            return RuntimePin::Held;
        }
        return contended ? RuntimePin::Contended : RuntimePin::Unavailable;
    }

    void BackendUtils::cleanup_old_therock_versions() {
        const json& config = backend_versions_config();

        if (!config.contains("therock") || !config["therock"].is_object() ||
            !config["therock"].contains("version") || !config["therock"]["version"].is_string()) {
            return;
        }

        std::string version = config["therock"]["version"].get<std::string>();

        if (ensure_runtime_pin() != RuntimePin::Held) {
            LOG(WARNING, "BackendUtils")
                << "Could not lock TheRock " << version
                << "; skipping cleanup of old runtimes" << std::endl;
            return;
        }

        for (const char* subdir : {"therock", "therock-wheels"}) {
            fs::path base = utils::path_from_utf8(utils::get_downloaded_bin_dir()) / subdir;

            try {
                if (!fs::exists(base)) {
                    continue;
                }
                std::vector<fs::path> candidates;
                for (const auto& dir_entry : fs::directory_iterator(base)) {
                    if (dir_entry.is_directory()) {
                        candidates.push_back(dir_entry.path());
                    }
                }
                for (const auto& entry_path : candidates) {
                    std::string dir_name = entry_path.filename().string();
                    const std::string suffix = "-" + version;
                    const bool has_dash = dir_name.find('-') != std::string::npos;
                    const bool is_current = dir_name.size() >= suffix.size() &&
                        dir_name.compare(dir_name.size() - suffix.size(), suffix.size(), suffix) == 0;
                    if (!has_dash || is_current) {
                        continue;
                    }

                    const std::string deleting_suffix = ".deleting";
                    const bool leftover = dir_name.size() >= deleting_suffix.size() &&
                        dir_name.compare(dir_name.size() - deleting_suffix.size(),
                                         deleting_suffix.size(), deleting_suffix) == 0;

                    std::unique_ptr<RuntimeLock> delete_lock;
                    if (!leftover) {
                        const std::string old_version = dir_name.substr(dir_name.find('-') + 1);
                        bool contended = false;
                        delete_lock = RuntimeLock::try_acquire(old_version, true, &contended);
                        if (!delete_lock) {
                            if (contended) {
                                LOG(DEBUG, "BackendUtils") << "Keeping TheRock " << subdir << "/" << dir_name
                                                           << ": in use by a running server" << std::endl;
                            } else {
                                LOG(WARNING, "BackendUtils") << "Keeping TheRock " << subdir << "/" << dir_name
                                                             << ": could not lock it for removal" << std::endl;
                            }
                            continue;
                        }
                    }

                    LOG(INFO, "BackendUtils") << "Cleaning up old TheRock version: "
                                              << subdir << "/" << dir_name << std::endl;

                    // Rename first so a partial delete (locked file on Windows) can
                    // never leave a tree whose version.txt still reads as installed.
                    // A leftover ".deleting" dir is swept on the next run.
                    fs::path target = entry_path;
                    std::error_code ec;
                    if (!leftover) {
                        fs::path renamed = entry_path;
                        renamed += ".deleting";
                        fs::remove_all(utils::long_path(renamed), ec);
                        ec.clear();
                        fs::rename(utils::long_path(entry_path), utils::long_path(renamed), ec);
                        if (ec) {
                            LOG(WARNING, "BackendUtils")
                                << "Could not rename old TheRock directory "
                                << utils::path_to_utf8(entry_path) << ", will retry next start: "
                                << ec.message() << std::endl;
                            continue;
                        }
                        target = renamed;
                    }

                    utils::remove_all_long(target, ec);
                    if (ec) {
                        LOG(WARNING, "BackendUtils")
                            << "Failed to remove old TheRock directory "
                            << utils::path_to_utf8(target) << ": " << ec.message() << std::endl;
                    }
                }
            } catch (const std::exception& e) {
                LOG(WARNING, "BackendUtils")
                    << "Failed to cleanup old TheRock versions in " << subdir << ": " << e.what() << std::endl;
            }
        }
    }

    namespace {
#ifdef _WIN32
        // Windows resolves a full path against MAX_PATH (260) including the
        // terminator, so 259 usable characters.
        constexpr size_t kMaxPathChars = 259;

        // Depth of the longest rocBLAS path below the ROCm install directory.
        // Stored relative, not absolute.
        constexpr const char* kRocblasDepthFile = "rocblas_path_depth.txt";
#endif

#ifdef _WIN32
        std::string resolved_cache_dir(const std::string& cache_dir) {
            const std::string raw = cache_dir.empty() ? utils::get_cache_dir() : cache_dir;
            return utils::path_to_utf8(utils::normalized_absolute(utils::path_from_utf8(raw)));
        }
#endif

        // Normalized here rather than at each use: the depth measured below is
        // relative to this root, so both sides of that subtraction have to agree
        // on the spelling.
        fs::path therock_root(const std::string& arch, const std::string& version,
                              bool wheel_layout) {
            return utils::normalized_absolute(utils::path_from_utf8(
                wheel_layout ? BackendUtils::get_therock_wheel_dir(arch, version)
                             : BackendUtils::get_therock_install_dir(arch, version)));
        }

#ifdef _WIN32
        // Staged through a temp file: a half-written number reads back smaller
        // than it is, which is the one way this marker can wave through an
        // install that is actually too deep.
        void write_rocblas_depth(const fs::path& root, size_t depth) {
            const fs::path tmp = root / (std::string(kRocblasDepthFile) + ".tmp");
            std::ofstream f(utils::long_path(tmp), std::ios::trunc);
            f << depth;
            f.close();
            if (!f) {
                return;
            }
            std::error_code ec;
            if (!utils::atomic_replace_file(utils::long_path(tmp), utils::long_path(root / kRocblasDepthFile),
                                            ec)) {
                LOG(WARNING, "BackendUtils")
                    << "Could not record the rocBLAS path depth (" << ec.message()
                    << "); it will be measured again on the next load" << std::endl;
                std::error_code rm_ec;
                fs::remove(utils::long_path(tmp), rm_ec);
            }
        }
#endif

        // A rocBLAS Tensile solution file is a TensileLibrary* file under a directory named "rocblas".
        // Locating them by shape rather than by a fixed path keeps the check working if upstream moves them.
        // This also keeps hipBLASLt out, which also ships TensileLibrary* files, but under "hipblaslt".
        bool is_rocblas_tensile_file(const fs::path& p) {
            if (utils::path_to_utf8(p.filename()).rfind("TensileLibrary", 0) != 0) {
                return false;
            }
            for (const fs::path& part : p.parent_path()) {
                if (part == "rocblas") {
                    return true;
                }
            }
            return false;
        }

        // Longest rocBLAS Tensile path below root, measured relative to root.
        // nullopt means the tree could not be read, which callers must not treat
        // as a pass: a directory past MAX_PATH aborts the walk, and that is
        // exactly when the answer would have been "too long".
        //
        // Deliberately does not stat each entry: a status query on a path past
        // MAX_PATH fails, which would skip the very entries this exists to find.
        // path() is built from enumeration data and needs no filesystem access.
        std::optional<size_t> scan_rocblas_tensile_depth(const fs::path& root,
                                                         std::error_code& out_ec) {
            out_ec.clear();
            // Prefixed before the existence check as well: an install directory
            // that is itself past MAX_PATH would otherwise look absent, and
            // "absent" reads as a pass.
            const fs::path scan_root = utils::long_path(root);
            std::error_code ec;
            const fs::file_status root_status = fs::status(scan_root, ec);
            if (root_status.type() == fs::file_type::not_found ||
                ec == std::errc::no_such_file_or_directory) {
                return size_t{0};  // Nothing installed.
            }
            if (ec) {
                // Anything else means the root exists but could not be read, and
                // that must not be reported as a pass.
                out_ec = ec;
                LOG(WARNING, "BackendUtils")
                    << "Could not stat " << utils::path_to_utf8(root) << " (" << ec.message()
                    << "); ROCm path lengths could not be verified" << std::endl;
                return std::nullopt;
            }
            if (!fs::is_directory(root_status)) {
                return size_t{0};
            }

            const size_t base = scan_root.native().size();
            size_t deepest = 0;
            for (fs::recursive_directory_iterator it(scan_root, ec), end; it != end && !ec;
                 it.increment(ec)) {
                if (is_rocblas_tensile_file(it->path())) {
                    const size_t len = it->path().native().size();
                    deepest = std::max(deepest, len > base ? len - base : size_t{0});
                }
            }
            if (ec) {
                out_ec = ec;
                LOG(WARNING, "BackendUtils")
                    << "Could not fully scan " << utils::path_to_utf8(root) << " (" << ec.message()
                    << "); ROCm path lengths could not be verified" << std::endl;
                return std::nullopt;
            }
            return deepest;
        }

        std::mutex g_rocblas_measure_mutex;
        // Depth per arch|version|layout. Only successful scans are cached, so a
        // transient read failure is retried rather than remembered.
        std::map<std::string, size_t> g_rocblas_measure_cache;

        std::string rocblas_measure_key(const std::string& arch, const std::string& version,
                                        bool wheel_layout) {
            return arch + "|" + version + "|" + (wheel_layout ? "wheel" : "tarball");
        }

#ifdef _WIN32
        void forget_rocblas_measure(const std::string& key) {
            std::lock_guard<std::mutex> lock(g_rocblas_measure_mutex);
            g_rocblas_measure_cache.erase(key);
        }
#endif
    }

    std::string BackendUtils::rocm_path_budget_message(const std::string& cache_dir,
                                                       size_t cache_dir_len,
                                                       size_t budget,
                                                       bool suggest_tarball) {
        std::string msg = "ROCm cannot run from this cache directory: \"" + cache_dir + "\" is " +
                          std::to_string(cache_dir_len) +
                          " characters, but this ROCm install needs it to be " +
                          std::to_string(budget) + " or fewer.";
        if (suggest_tarball) {
            msg += " Run 'lemonade config set rocm_install_method=tarball' to use the ROCm layout"
                   " that fits here, then reinstall the ROCm backend.";
        } else {
            msg += " Point LEMONADE_CACHE_DIR at a shorter path and restart Lemonade Server."
                   " Downloaded models live in the Hugging Face cache and are not affected, but"
                   " backends will be re-downloaded.";
        }
        return msg;
    }

    std::optional<size_t> BackendUtils::measure_rocblas_max_path(const std::string& arch,
                                                                 const std::string& version,
                                                                 bool wheel_layout,
                                                                 std::error_code* scan_error) {
        if (scan_error) {
            scan_error->clear();
        }
        const std::string key = rocblas_measure_key(arch, version, wheel_layout);
        {
            std::lock_guard<std::mutex> lock(g_rocblas_measure_mutex);
            auto cached = g_rocblas_measure_cache.find(key);
            if (cached != g_rocblas_measure_cache.end()) {
                return cached->second;
            }
        }

        const fs::path root = therock_root(arch, version, wheel_layout);
        std::error_code scan_ec;
        const std::optional<size_t> depth = scan_rocblas_tensile_depth(root, scan_ec);
        if (!depth.has_value()) {
            if (scan_error) {
                *scan_error = scan_ec;
            }
            return std::nullopt;
        }
        if (*depth == 0) {
            std::error_code ec;
            if (fs::is_directory(utils::long_path(root), ec)) {
                // Not fatal: rocBLAS finds its own files relative to its module,
                // so inference may well work. We just cannot vouch for the
                // lengths. CI fails on this condition so the layout gets fixed.
                LOG(WARNING, "BackendUtils")
                    << "ROCm is installed for " << arch << "/" << version
                    << " but no rocBLAS Tensile files were found inside it; its path lengths "
                    << "were not verified" << std::endl;
            }
        }

        std::lock_guard<std::mutex> lock(g_rocblas_measure_mutex);
        g_rocblas_measure_cache[key] = *depth;
        return depth;
    }

    void BackendUtils::record_rocblas_max_path(const std::string& arch, const std::string& version,
                                               bool wheel_layout) {
#ifdef _WIN32
        // The tree just changed underneath us. A cached measurement taken before
        // the install -- in particular a 0 from a half-extracted tree -- would
        // otherwise stick for the life of the process and silence the check.
        forget_rocblas_measure(rocblas_measure_key(arch, version, wheel_layout));
        const std::optional<size_t> depth = measure_rocblas_max_path(arch, version, wheel_layout);
        if (!depth.has_value() || *depth == 0) {
            return;
        }
        write_rocblas_depth(therock_root(arch, version, wheel_layout), *depth);
#else
        // Only ensure_rocm_tensile_reachable() reads this, and that is a no-op
        // off Windows. Measuring here would walk the whole wheel tree for nothing.
        (void)arch;
        (void)version;
        (void)wheel_layout;
#endif
    }

    void BackendUtils::ensure_rocm_tensile_reachable(const std::string& arch,
                                                     const std::string& version,
                                                     bool wheel_layout) {
#ifdef _WIN32
        const fs::path root = therock_root(arch, version, wheel_layout);

        // Unsynchronised on purpose: measure_rocblas_max_path() holds the lock
        // for the scan, and two threads racing here just write the same value.
        size_t depth = 0;
        std::ifstream f(utils::long_path(root / kRocblasDepthFile));
        if (!(f >> depth) || depth == 0) {
            std::error_code scan_ec;
            const std::optional<size_t> measured =
                measure_rocblas_max_path(arch, version, wheel_layout, &scan_ec);
            if (!measured.has_value()) {
                // Refusing beats permitting: a tree we cannot read is a tree we
                // cannot vouch for, and letting it through costs an access violation
                // inside rocBLAS plus the router evicting every resident model.
                // Report what the OS said rather than guessing at a cause.
                throw ConfigurationException(
                    "ROCm's install directory \"" + utils::path_to_utf8(root) +
                    "\" could not be read, so its rocBLAS path lengths could not be verified: " +
                    scan_ec.message());
            }
            depth = *measured;
            if (depth > 0) {
                write_rocblas_depth(root, depth);
            }
        }

        if (depth == 0) {
            return;  // Nothing installed, or rocBLAS is not where we look.
        }

        // Recomposed from the install directory as it stands now, so moving the
        // cache re-derives the answer instead of trusting a stale absolute.
        const size_t longest = root.native().size() + depth;
        if (longest <= kMaxPathChars) {
            return;
        }

        const fs::path cache_root = utils::path_from_utf8(resolved_cache_dir(""));
        const size_t cache_len = cache_root.native().size();
        const size_t below_cache = longest > cache_len ? longest - cache_len : longest;
        const size_t budget = kMaxPathChars > below_cache ? kMaxPathChars - below_cache : 0;
        throw ConfigurationException(rocm_path_budget_message(utils::path_to_utf8(cache_root),
                                                              cache_len, budget, wheel_layout));
#else
        // MAX_PATH is a Windows limit; Linux allows far longer paths.
        (void)arch;
        (void)version;
        (void)wheel_layout;
#endif
    }

    void BackendUtils::install_rocm_runtime(const std::string& arch, const std::string& version,
                                            DownloadProgressCallback progress_cb) {
        // rocm_install_method lets Python-averse environments (ISV/OEM images,
        // air-gapped or pip-restricted hosts) opt out of the wheel path:
        //   auto    - pip wheels, TheRock tarball fallback (default)
        //   wheel   - pip wheels only (no tarball)
        //   tarball - TheRock tarball only (no Python/pip)
        // method.txt records "wheel" or "tarball" at install time; when methods
        // disagree (e.g. user switched knobs), backend_manager triggers reinstall.
        switch (ensure_runtime_pin()) {
            case RuntimePin::Contended:
                throw std::runtime_error("TheRock runtime " + version +
                                         " is being removed by another Lemonade process; retry shortly");
            case RuntimePin::Unavailable:
                LOG(WARNING, "BackendUtils")
                    << "Could not create the TheRock runtime lock; installing without protection" << std::endl;
                break;
            case RuntimePin::Held:
                break;
        }

        const std::string method = effective_rocm_install_method();

        reset_therock_wheels_cancelled();

        // Path lengths are checked against the installed tree rather than
        // predicted from it. The wheel layout is the deeper of the two, so under
        // "auto" a cache dir that defeats it can still be fine for the tarball.
        bool wheels_fit = true;
        if (method != "tarball") {
            if (install_therock_wheels(arch, version, progress_cb)) {
                record_rocblas_max_path(arch, version, /*wheel_layout=*/true);
                try {
                    ensure_rocm_tensile_reachable(arch, version, /*wheel_layout=*/true);
                } catch (const ConfigurationException&) {
                    if (method == "wheel") {
                        throw;
                    }
                    wheels_fit = false;
                    LOG(INFO, "BackendUtils")
                        << "Cache directory is too long for the ROCm wheel layout; "
                        << "installing the TheRock tarball instead." << std::endl;
                }
                if (wheels_fit) {
                    // Drop the other tree so its method.txt can't re-trigger the
                    // mismatch reinstall on every load.
                    if (method == "wheel") {
                        std::error_code ec;
                        utils::remove_all_long(
                            utils::path_from_utf8(get_therock_install_dir(arch, version)), ec);
                    }
                    return;
                }
            } else {
                if (get_therock_wheels_cancelled()) {
                    // Throw rather than return: a silent return lets the caller
                    // report the runtime step as complete ("successfully installed")
                    // and would also fall through to the tarball the user cancelled.
                    LOG(INFO, "BackendUtils") << "ROCm install cancelled by user" << std::endl;
                    throw std::runtime_error("ROCm runtime installation cancelled");
                }
                if (method == "wheel") {
                    throw std::runtime_error(
                        "ROCm wheel install failed and rocm_install_method=wheel "
                        "disables the TheRock tarball fallback");
                }
            }
        }

        install_therock(arch, version, progress_cb);
        record_rocblas_max_path(arch, version, /*wheel_layout=*/false);
        // Dropped before the check so a refusal doesn't leave the over-long
        // wheel runtime behind for get_therock_lib_paths() to keep preferring.
        if (method == "tarball" || !wheels_fit) {
            std::error_code ec;
            const fs::path wheel_dir = utils::path_from_utf8(get_therock_wheel_dir(arch, version));
            utils::remove_all_long(wheel_dir, ec);
            if (ec) {
                LOG(WARNING, "BackendUtils")
                    << "Could not remove the superseded ROCm wheel runtime at "
                    << utils::path_to_utf8(wheel_dir) << " (" << ec.message()
                    << "); delete it manually to free the space" << std::endl;
            }
        }
        ensure_rocm_tensile_reachable(arch, version, /*wheel_layout=*/false);
    }

    bool BackendUtils::is_concrete_gfx_arch(const std::string& arch) {
        if (arch.rfind("gfx", 0) != 0 || arch.size() <= 3) {
            return false;
        }
        for (size_t i = 3; i < arch.size(); ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(arch[i]))) {
                return false;
            }
        }
        return true;
    }

    bool BackendUtils::parse_pip_download_line(const std::string& line,
                                               std::string& filename,
                                               size_t& bytes_total) {
        filename.clear();
        bytes_total = 0;

        static const std::string dl_marker = "Downloading ";
        const size_t dl_pos = line.find(dl_marker);
        if (dl_pos == std::string::npos) {
            return false;
        }

        const std::string rest = line.substr(dl_pos + dl_marker.size());
        // Filename is the first whitespace-delimited token.
        const size_t sp = rest.find_first_of(" \t");
        const std::string token = sp == std::string::npos ? rest : rest.substr(0, sp);
        const size_t slash = token.find_last_of("/\\");
        filename = slash == std::string::npos ? token : token.substr(slash + 1);

        // Search the full remainder, not the whitespace-cut token: pip prints
        // "Downloading <name> (414.0 MB)", so the parens follow the filename.
        const size_t lparen = rest.rfind('(');
        const size_t rparen = rest.rfind(')');
        if (lparen == std::string::npos || rparen == std::string::npos || rparen <= lparen + 1) {
            return true;
        }

        const std::string size_part = rest.substr(lparen + 1, rparen - lparen - 1);
        // pip prints units uppercase (kB/MB/GB), hence the case-insensitive match.
        double multiplier = 1.0;
        size_t unit_pos = std::string::npos;
        for (size_t i = 0; i < size_part.size(); ++i) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(size_part[i])));
            if (c == 'k') { multiplier = 1024.0; unit_pos = i; break; }
            if (c == 'm') { multiplier = 1048576.0; unit_pos = i; break; }
            if (c == 'g') { multiplier = 1073741824.0; unit_pos = i; break; }
        }

        std::string num_str = unit_pos == std::string::npos ? size_part : size_part.substr(0, unit_pos);
        while (!num_str.empty() && (num_str.back() == ' ' || num_str.back() == '\t')) {
            num_str.pop_back();
        }
        try {
            bytes_total = static_cast<size_t>(std::stod(num_str) * multiplier);
        } catch (const std::exception&) {
            bytes_total = 0;
        }
        return true;
    }

    bool BackendUtils::install_therock_wheels(const std::string& arch, const std::string& version,
                                              DownloadProgressCallback progress_cb) {
#if !defined(__linux__) && !defined(_WIN32)
        (void)arch; (void)version; (void)progress_cb;
        return false;
#else
        if (!is_concrete_gfx_arch(arch)) {
            LOG(DEBUG, "BackendUtils")
                << "No rocm-sdk device wheel for '" << arch
                << "'; using TheRock tarball" << std::endl;
            return false;
        }

        std::string python = find_python_for_venv();
        if (python.empty()) {
            LOG(INFO, "BackendUtils")
                << "Python with venv support not found; using TheRock tarball" << std::endl;
            return false;
        }

        const std::string wheel_dir = get_therock_wheel_dir(arch, version);
        const fs::path venv_dir = fs::path(wheel_dir) / "venv";
        const fs::path paths_file = fs::path(wheel_dir) / "runtime_paths.txt";
        const fs::path version_file = fs::path(wheel_dir) / "version.txt";

        // Idempotent: skip when the same version is already installed AND its
        // recorded runtime dirs still exist. A version marker whose runtime was
        // deleted or moved (stale absolute paths) must fall through to a fresh
        // reinstall below, not short-circuit into a dead loader path.
        if (fs::exists(version_file) && fs::exists(paths_file)) {
            std::ifstream vf(version_file);
            std::string installed;
            std::getline(vf, installed);
            if (installed == version && therock_wheel_runtime_alive(arch, version)) {
                LOG(DEBUG, "BackendUtils")
                    << "ROCm wheels " << arch << "-" << version
                    << " already installed" << std::endl;
                cleanup_old_therock_versions();
                return true;
            }
        }

        LOG(INFO, "BackendUtils") << "Installing ROCm " << version
            << " via pip wheels for " << arch << " (this may take several minutes)" << std::endl;

        std::error_code ec;
        fs::remove_all(wheel_dir, ec);
        fs::create_directories(wheel_dir, ec);

        int downloads_seen = 0;
        size_t bytes_total = 0;
        size_t bytes_downloaded = 0;
        bool install_phase_started = false;

        // Emit an initial 0% event so the download manager identifies this
        // row immediately (otherwise it sits with no name while venv + pip
        // resolve phases take several seconds with zero output).
        if (progress_cb) {
            DownloadProgress p;
            p.file = "ROCm runtime (preparing venv)";
            p.file_index = 0;
            p.total_files = 2;
            p.percent = 0;
            p.complete = false;
            progress_cb(p);
        }

        auto log_line = [&progress_cb, &downloads_seen,
                         &bytes_total, &bytes_downloaded, &install_phase_started](const std::string& line) {
            LOG(INFO, "BackendUtils") << "(pip) " << line << std::endl;
            if (!progress_cb) {
                return true;
            }

            // pip (non-interactive) prints one "Downloading <name> (<size>)" line
            // per wheel. Surface it so the UI shows movement across the ~730 MB
            // install, parse the size for a real progress bar, and honour the
            // callback's cancellation return by killing pip.
            std::string fname;
            size_t this_size = 0;
            if (parse_pip_download_line(line, fname, this_size)) {
                bytes_total += this_size;
                DownloadProgress p;
                p.file = fname;
                p.bytes_total = bytes_total;
                p.bytes_downloaded = bytes_downloaded;
                p.file_index = ++downloads_seen;
                p.total_files = 2;
                p.complete = false;
                p.percent = bytes_total > 0
                    ? static_cast<int>((bytes_downloaded * 100) / bytes_total)
                    : 0;
                bool keep = progress_cb(p);
                if (!keep) {
                    g_therock_wheels_cancelled = true;
                }
                bytes_downloaded += this_size;
                // Emit updated byte progress for this wheel. This is NOT a
                // completion event: pip downloads many wheels and the whole
                // runtime is only done once install_therock_wheels succeeds, so
                // complete stays false here to keep the download manager from
                // reporting the entire install finished after the first wheel.
                if (keep) {
                    DownloadProgress done;
                    done.file = fname;
                    done.file_index = downloads_seen;
                    done.total_files = 2;
                    done.bytes_total = bytes_total;
                    done.bytes_downloaded = bytes_downloaded;
                    done.percent = bytes_total > 0
                        ? static_cast<int>((bytes_downloaded * 100) / bytes_total)
                        : 0;
                    done.complete = false;
                    progress_cb(done);
                }
                return keep;
            }

            // Detect pip's install phase; emit a coarse progress bump so the
            // long unpack / hash / link phase doesn't stall at a static value.
            static const std::string install_markers[] = {
                "Installing collected packages",
                "Processing ",
            };
            for (const auto& marker : install_markers) {
                if (line.find(marker) != std::string::npos) {
                    install_phase_started = true;
                    DownloadProgress p;
                    p.file = "ROCm runtime (installing)";
                    p.file_index = downloads_seen > 0 ? downloads_seen : 1;
                    p.total_files = 2;
                    p.bytes_total = bytes_total;
                    p.bytes_downloaded = bytes_downloaded;
                    p.percent = bytes_total > 0
                        ? static_cast<int>((bytes_downloaded * 100) / bytes_total)
                        : 95;
                    p.complete = false;
                    bool keep = progress_cb(p);
                    if (!keep) {
                        g_therock_wheels_cancelled = true;
                    }
                    return keep;
                }
            }

            return true;
        };

        int rc = utils::ProcessManager::run_process_with_output(
            python, {"-m", "venv", utils::path_to_utf8(venv_dir)}, log_line,
            /*working_dir=*/"", /*timeout_seconds=*/300);
        if (rc != 0) {
            LOG(WARNING, "BackendUtils")
                << "Failed to create venv (exit " << rc
                << "); using TheRock tarball" << std::endl;
            fs::remove_all(wheel_dir, ec);
            return false;
        }

#ifdef _WIN32
        const std::string venv_python =
            utils::path_to_utf8(venv_dir / "Scripts" / "python.exe");
#else
        const std::string venv_python =
            utils::path_to_utf8(venv_dir / "bin" / "python");
#endif

        const std::string index_url = "https://stable.repo.amd.com/rocm/whl-next/";
        const std::string spec =
            "rocm[libraries,device-" + arch + "]==" + version;

        rc = utils::ProcessManager::run_process_with_output(
            venv_python,
            // --isolated ignores user/host pip config and PIP_EXTRA_INDEX_URL so a
            // machine-level extra index can't shadow rocm-sdk-*. Note: `rocm` is an
            // sdist, so pip build-isolates it and fetches setuptools from this same
            // index — an implicit dependency on AMD's index contents.
            // --no-cache-dir: the wheels land in the venv, so a ~730 MB pip cache
            // that nothing reuses only wastes disk.
            {"-m", "pip", "install", "--isolated", "--no-cache-dir", "--no-input",
             "--index-url", index_url, spec},
            log_line, /*working_dir=*/"", /*timeout_seconds=*/1800);
        if (rc != 0) {
            LOG(WARNING, "BackendUtils")
                << "pip install of ROCm wheels failed (exit " << rc
                << "); using TheRock tarball" << std::endl;
            fs::remove_all(wheel_dir, ec);
            return false;
        }

        // pip treats an unknown "device-<arch>" extra as a warning and still exits
        // 0, installing rocm-sdk-libraries (which provides libamdhip64) but NO
        // device code objects. Confirm the device package actually resolved;
        // otherwise fall back to the tarball rather than caching a runtime that
        // can't run kernels for this GPU.
        {
            const std::string device_pkg = "rocm-sdk-device-" + arch;
            int show_rc = utils::ProcessManager::run_process_with_output(
                venv_python, {"-m", "pip", "show", device_pkg}, nullptr,
                /*working_dir=*/"", /*timeout_seconds=*/60);
            if (show_rc != 0) {
                LOG(WARNING, "BackendUtils")
                    << "ROCm device wheel '" << device_pkg << "' did not resolve (no "
                    << "code objects for " << arch << "); using TheRock tarball" << std::endl;
                fs::remove_all(wheel_dir, ec);
                return false;
            }
        }

        std::vector<std::string> runtime_dirs = query_wheel_runtime_dirs(venv_python);
        bool has_hip_runtime = false;
        for (const auto& dir : runtime_dirs) {
            for (fs::directory_iterator it(utils::path_from_utf8(dir), ec), end;
                 it != end && !ec; it.increment(ec)) {
                const std::string name = it->path().filename().string();
#ifdef _WIN32
                if (name.rfind("amdhip64", 0) == 0) {
#else
                if (name.rfind("libamdhip64.so", 0) == 0) {
#endif
                    has_hip_runtime = true;
                    break;
                }
            }
            if (has_hip_runtime) {
                break;
            }
        }
        if (runtime_dirs.empty() || !has_hip_runtime) {
            LOG(WARNING, "BackendUtils")
                << "ROCm wheels installed but the HIP runtime could not be located; "
                << "using TheRock tarball" << std::endl;
            fs::remove_all(wheel_dir, ec);
            return false;
        }

        {
            std::ofstream pf(paths_file);
            for (const auto& dir : runtime_dirs) {
                pf << dir << "\n";
            }
        }
        {
            std::ofstream mf(fs::path(wheel_dir) / "method.txt");
            mf << "wheel";
        }
        // version.txt is written last: both the idempotency check above and
        // is_therock_installed_for_current_arch key off it, so once it exists the
        // other markers (runtime_paths.txt, method.txt) are guaranteed present.
        {
            std::ofstream vf(version_file);
            vf << version;
        }

        cleanup_old_therock_versions();

        if (progress_cb) {
            DownloadProgress p;
            p.file = "ROCm runtime";
            p.file_index = 1;
            p.total_files = 1;
            p.percent = 100;
            p.complete = true;
            progress_cb(p);
        }

        LOG(INFO, "BackendUtils") << "ROCm wheel installation complete" << std::endl;
        return true;
#endif
    }

    void BackendUtils::install_therock(const std::string& arch, const std::string& version,
                                       DownloadProgressCallback progress_cb) {
#if !defined(__linux__) && !defined(_WIN32)
        throw std::runtime_error("TheRock is only supported on Linux and Windows");
#else
        std::string install_dir = get_therock_install_dir(arch, version);
        std::string version_file = (fs::path(install_dir) / "version.txt").string();

        if (fs::exists(install_dir) && fs::exists(version_file)) {
            std::string installed_version;
            std::ifstream vf(version_file);
            std::getline(vf, installed_version);
            vf.close();

            if (installed_version == version) {
                LOG(DEBUG, "BackendUtils") << "TheRock " << arch << "-" << version << " already installed" << std::endl;
                cleanup_old_therock_versions();
                return;
            }
        }

        LOG(INFO, "BackendUtils") << "Installing TheRock ROCm " << version << " for " << arch << std::endl;

        fs::create_directories(install_dir);

        const json& config = backend_versions_config();

        std::string url_variant = arch;
        if (config.contains("therock") && config["therock"].contains("url_mapping") &&
            config["therock"]["url_mapping"].contains(arch)) {
            url_variant = config["therock"]["url_mapping"][arch].get<std::string>();
        }

#ifdef _WIN32
        std::string platform = "windows";
#else
        std::string platform = "linux";
#endif
        std::string filename = "therock-dist-" + platform + "-" + url_variant + "-" + version + ".tar.gz";
        const std::string source = BackendUtils::effective_backend_source();
        std::string url = backend_source::therock_tarball_url(source, modelscope_endpoint(), version, filename);

        fs::path cache_dir = get_backend_download_cache_dir();
        std::string tarball_path = (cache_dir / filename).string();

        LOG(DEBUG, "BackendUtils") << "Downloading TheRock from: " << url << std::endl;
        LOG(DEBUG, "BackendUtils") << "Downloading to: " << tarball_path << std::endl;

        // Create progress callback for download
        utils::ProgressCallback http_progress_cb;
        if (progress_cb) {
            http_progress_cb = [&progress_cb, &filename](size_t downloaded, size_t total) -> bool {
                DownloadProgress p;
                p.file = filename;
                p.file_index = 1;
                p.total_files = 1;
                p.bytes_downloaded = downloaded;
                p.bytes_total = total;
                p.percent = total > 0 ? static_cast<int>((downloaded * 100) / total) : 0;
                p.complete = false;
                return progress_cb(p);
            };
        } else {
            http_progress_cb = utils::create_throttled_progress_callback();
        }

        // AMD publishes no checksums; checksums.modelscope.therock was hashed when pinning.
        utils::DownloadOptions therock_download_opts;
        therock_download_opts.expected_hash = backend_source::require_pinned_hash(
            source, lookup_expected_asset_hash(source, "therock", arch, version, "", filename), filename);

        auto download_result = utils::HttpClient::download_file(
            url,
            tarball_path,
            http_progress_cb,
            {},
            therock_download_opts
        );

        if (!download_result.success) {
            throw std::runtime_error("Failed to download TheRock from: " + url +
                                    " - " + download_result.error_message);
        }

        LOG(DEBUG, "BackendUtils") << "TheRock download complete" << std::endl;

        if (!fs::exists(tarball_path)) {
            throw std::runtime_error("Downloaded TheRock tarball does not exist: " + tarball_path);
        }

        std::uintmax_t file_size = fs::file_size(tarball_path);
        LOG(DEBUG, "BackendUtils") << "Downloaded tarball size: "
                                    << (file_size / 1024 / 1024) << " MB" << std::endl;

        if (!extract_tarball(tarball_path, install_dir, "TheRock")) {
            fs::remove(tarball_path);
            fs::remove_all(install_dir);
            throw std::runtime_error("Failed to extract TheRock tarball: " + tarball_path);
        }

#ifdef _WIN32
        // On Windows, DLLs are in bin/ (lib/ contains only import .lib files)
        fs::path runtime_dir = fs::path(install_dir) / "bin";
        if (!fs::exists(runtime_dir)) {
            fs::remove(tarball_path);
            fs::remove_all(install_dir);
            throw std::runtime_error("TheRock extraction failed: bin directory not found");
        }
        LOG(DEBUG, "BackendUtils") << "TheRock bin directory verified at: " << runtime_dir << std::endl;
#else
        // On Linux, shared libraries are in lib/
        fs::path runtime_dir = fs::path(install_dir) / "lib";
        if (!fs::exists(runtime_dir)) {
            fs::remove(tarball_path);
            fs::remove_all(install_dir);
            throw std::runtime_error("TheRock extraction failed: lib directory not found");
        }
        LOG(DEBUG, "BackendUtils") << "TheRock lib directory verified at: " << runtime_dir << std::endl;
#endif

        {
            std::ofstream mf(fs::path(install_dir) / "method.txt");
            mf << "tarball";
        }

        // Write version.txt last for the same reason as the wheel path
        // (see install_therock_wheels()).
        std::ofstream vf(version_file);
        vf << version;
        vf.close();

        fs::remove(tarball_path);
        cleanup_old_therock_versions();

        // Send completion notification
        if (progress_cb) {
            DownloadProgress p;
            p.file = filename;
            p.file_index = 1;
            p.total_files = 1;
            p.bytes_downloaded = download_result.bytes_downloaded;
            p.bytes_total = download_result.total_bytes;
            p.percent = 100;
            p.complete = true;
            progress_cb(p);
        }

        LOG(INFO, "BackendUtils") << "TheRock installation complete" << std::endl;
#endif
    }

    std::vector<std::string> BackendUtils::get_therock_lib_paths(const std::string& rocm_arch) {
        const json& config = backend_versions_config();

        if (!config.contains("therock") || !config["therock"].contains("version")) {
            throw std::runtime_error("backend_versions.json is missing 'therock.version'");
        }

        std::string version = config["therock"]["version"].get<std::string>();

        std::string install_method = "auto";
        if (auto* cfg = RuntimeConfig::global()) {
            install_method = cfg->rocm_install_method();
        }

        // Prefer the lemonade-managed pip-wheel install when present (unless the
        // user pinned the tarball above). Its ROCm runtime is split across
        // multiple directories (_rocm_sdk_core/bin, _rocm_sdk_core/lib,
        // _rocm_sdk_libraries/bin), recorded in runtime_paths.txt at install
        // time. ALL of them must be on the loader path: amdhip64/amd_comgr/
        // rocm_kpack live in _rocm_sdk_core/bin while rocblas/hipblas/hipblaslt
        // live in _rocm_sdk_libraries/bin, and a consumer that loads only the
        // first directory fails to resolve the BLAS DLLs (STATUS_DLL_NOT_FOUND).
        if (install_method != "tarball") {
            fs::path paths_file =
                fs::path(get_therock_wheel_dir(rocm_arch, version)) / "runtime_paths.txt";
            std::error_code ec;
            if (fs::exists(paths_file, ec)) {
                std::ifstream pf(paths_file);
                std::string line;
                std::vector<std::string> lib_paths;
                auto add_dir = [&lib_paths](const std::string& dir) {
                    if (std::find(lib_paths.begin(), lib_paths.end(), dir) == lib_paths.end()) {
                        lib_paths.push_back(dir);
                    }
                };
                while (std::getline(pf, line)) {
                    if (!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }
                    if (line.empty()) {
                        continue;
                    }
                    std::error_code dir_ec;
                    // Decode UTF-8 so non-ASCII Windows profile paths aren't dropped.
                    const fs::path dir = utils::path_from_utf8(line);
                    if (fs::is_directory(dir, dir_ec)) {
                        add_dir(line);
                        // libomp lives in the LLVM runtime subdir, which older
                        // installs left out of runtime_paths.txt. Derive it from
                        // each recorded dir so a stale file still resolves OpenMP
                        // without a reinstall; the fixed probe records it too, so
                        // add_dir dedupes.
#ifdef _WIN32
                        const fs::path llvm = dir / "llvm" / "bin";
#else
                        const fs::path llvm = dir / "llvm" / "lib";
#endif
                        std::error_code llvm_ec;
                        if (fs::is_directory(llvm, llvm_ec) && !llvm_ec) {
                            add_dir(utils::path_to_utf8(llvm));
                        }
                    }
                }
                if (!lib_paths.empty()) {
                    // Catches a tree installed before the budget check existed:
                    // without this rocBLAS would access-violate mid-inference.
                    ensure_rocm_tensile_reachable(rocm_arch, version, /*wheel_layout=*/true);
                    LOG(DEBUG, "BackendUtils")
                        << "Returning " << lib_paths.size()
                        << " ROCm wheel runtime path(s); first: " << lib_paths.front() << std::endl;
                    return lib_paths;
                }
            }
        }

        // Tarball layout: a single runtime directory with a shared LLVM dir.
        std::string install_dir = get_therock_install_dir(rocm_arch, version);
        std::error_code ec;
        if (fs::exists(install_dir, ec)) {
            ensure_rocm_tensile_reachable(rocm_arch, version, /*wheel_layout=*/false);
            // On Windows, DLLs are in bin/ (lib/ contains only import .lib files)
            // On Linux, shared libraries are in lib/
            // Both are under the common tarball root which also keeps LLVM in lib/llvm/.
#ifdef _WIN32
            std::string lib_path = (fs::path(install_dir) / "bin").string();
#else
            std::string lib_path = (fs::path(install_dir) / "lib").string();
#endif
            // LLVM DLLs live in bin on Windows, .so files in lib on Linux.
#ifdef _WIN32
            fs::path llvm_path = fs::path(install_dir) / "lib" / "llvm" / "bin";
#else
            fs::path llvm_path = fs::path(install_dir) / "lib" / "llvm" / "lib";
#endif
            std::error_code llvm_ec;
            if (fs::is_directory(llvm_path, llvm_ec) && !llvm_ec) {
                LOG(DEBUG, "BackendUtils")
                    << "Returning TheRock runtime + LLVM paths: " << lib_path << ", "
                    << utils::path_to_utf8(llvm_path) << std::endl;
                return {lib_path, utils::path_to_utf8(fs::absolute(llvm_path, llvm_ec))};
            }
            LOG(DEBUG, "BackendUtils") << "Returning TheRock runtime path: " << lib_path << std::endl;
            return {lib_path};
        }

        return {};
    }

    std::string BackendUtils::get_therock_lib_path(const std::string& rocm_arch) {
        std::vector<std::string> paths = get_therock_lib_paths(rocm_arch);
        return paths.empty() ? std::string() : paths.front();
    }

    bool BackendUtils::therock_wheel_runtime_alive(const std::string& arch,
                                                   const std::string& version) {
        const fs::path paths_file =
            fs::path(get_therock_wheel_dir(arch, version)) / "runtime_paths.txt";
        std::error_code ec;
        if (!fs::exists(paths_file, ec)) {
            return false;
        }

        std::ifstream pf(paths_file);
        std::string line;
        while (std::getline(pf, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            std::error_code dir_ec;
            if (fs::is_directory(utils::path_from_utf8(line), dir_ec)) {
                return true;
            }
        }
        return false;
    }

    std::string BackendUtils::join_runtime_dirs(const std::vector<std::string>& dirs) {
#if !defined(__linux__) && !defined(_WIN32)
        (void)dirs;
        return "";
#else
#ifdef _WIN32
        const char sep = ';';
#else
        const char sep = ':';
#endif
        std::string out;
        auto add = [&](const fs::path& p) {
            if (p.empty()) {
                return;
            }
            std::error_code ec;
            std::string abs = utils::path_to_utf8(fs::absolute(p, ec));
            if (ec || abs.empty()) {
                return;
            }
            if (!out.empty()) {
                out += sep;
            }
            out += abs;
        };
        for (const auto& d : dirs) {
            if (d.empty()) {
                continue;
            }
            add(utils::path_from_utf8(d));
        }
        return out;
#endif
    }

#ifdef _WIN32
    // GetFileVersionInfoW can return stale cached data for system32 paths (it
    // reported 6.2 for a file that actually contains 10.0). Callers read
    // versions from plain paths (TheRock dir, staged copies) where it is
    // reliable.
    uint64_t BackendUtils::read_dll_version(const fs::path& dll) {
        const std::wstring wpath = dll.wstring();
        DWORD handle = 0;
        DWORD size = GetFileVersionInfoSizeW(wpath.c_str(), &handle);
        if (size == 0) {
            return 0;
        }
        std::vector<BYTE> data(size);
        if (!GetFileVersionInfoW(wpath.c_str(), handle, size, data.data())) {
            return 0;
        }
        VS_FIXEDFILEINFO* ffi = nullptr;
        UINT len = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&ffi), &len) || ffi == nullptr) {
            return 0;
        }
        return (static_cast<uint64_t>(ffi->dwFileVersionMS) << 32) | ffi->dwFileVersionLS;
    }
#else
    uint64_t BackendUtils::read_dll_version(const fs::path& dll) {
        (void)dll;
        return 0;
    }
#endif

#ifdef _WIN32
    static bool is_hip_runtime_dll(const std::string& name) {
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, ".dll") != 0) {
            return false;
        }
        return lower.rfind("amdhip64", 0) == 0 || lower.rfind("amd_comgr", 0) == 0;
    }
#endif

    bool BackendUtils::stage_therock_hip_runtime(const std::string& rocm_arch,
                                                 const fs::path& target_dir) {
#ifndef _WIN32
        (void)rocm_arch;
        (void)target_dir;
        return false;
#else
        if (rocm_arch.empty()) {
            return false;
        }

        std::vector<std::string> therock_dirs = get_therock_lib_paths(rocm_arch);
        if (therock_dirs.empty()) {
            return false;
        }
        const fs::path therock_bin = utils::path_from_utf8(therock_dirs.front());

        wchar_t sysdir[MAX_PATH] = {};
        if (GetSystemDirectoryW(sysdir, MAX_PATH) == 0) {
            return false;
        }
        const fs::path system_dir(sysdir);

        // amdhip64 loads amd_comgr through the ordinary loader search, which
        // reaches System32 before PATH. Staging one without the other pairs
        // TheRock's HIP with the display driver's comgr (or the reverse), and a
        // mixed pair fails device discovery: hipGetDeviceCount() returns 0.
        // Stage every member of the set that System32 would otherwise supply so
        // the exe directory holds one internally consistent runtime.
        bool staged_any = false;
        std::error_code iter_ec;
        for (const auto& entry : fs::directory_iterator(therock_bin, iter_ec)) {
            std::error_code stat_ec;
            if (!entry.is_regular_file(stat_ec) || stat_ec) {
                continue;
            }
            const fs::path name = entry.path().filename();
            if (!is_hip_runtime_dll(utils::path_to_utf8(name))) {
                continue;
            }
            std::error_code system_ec;
            const bool system_shadows = fs::exists(system_dir / name, system_ec) && !system_ec;

            const fs::path target = target_dir / name;
            std::error_code target_ec;
            const bool target_exists = fs::exists(target, target_ec) && !target_ec;

            // A copy an older build left here still outranks TheRock's on PATH,
            // so it has to be refreshed even when System32 has nothing to shadow it.
            if (!system_shadows && !target_exists) {
                continue;
            }
            if (target_exists && read_dll_version(target) == read_dll_version(entry.path())) {
                continue;
            }

            std::error_code copy_ec;
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, copy_ec);
            if (copy_ec) {
                LOG(WARNING, "BackendUtils")
                    << "Failed to stage " << utils::path_to_utf8(name) << " from TheRock: "
                    << copy_ec.message() << std::endl;
                continue;
            }
            staged_any = true;
            LOG(INFO, "BackendUtils")
                << "Staged TheRock " << utils::path_to_utf8(name) << " at "
                << utils::path_to_utf8(target) << std::endl;
        }

        if (iter_ec) {
            LOG(WARNING, "BackendUtils")
                << "Could not read TheRock runtime directory "
                << utils::path_to_utf8(therock_bin) << " (" << iter_ec.message()
                << "); no HIP runtime DLLs were staged and device discovery may fail"
                << std::endl;
        }

        return staged_any;
#endif
    }

    void BackendUtils::apply_cuda_env_vars(
            std::vector<std::pair<std::string, std::string>>& env_vars,
            const std::string& log_tag,
            bool skip_visible_devices,
            const std::string& installed_cuda_arch) {
        if (!skip_visible_devices) {
            std::string existing_visible_devices = utils::get_environment_variable_utf8("CUDA_VISIBLE_DEVICES");
            const bool has_visible_override = !existing_visible_devices.empty() ||
                                              std::getenv("CUDA_VISIBLE_DEVICES") != nullptr;

            if (has_visible_override) {
                LOG(INFO, log_tag) << "Respecting existing CUDA_VISIBLE_DEVICES="
                                   << existing_visible_devices << std::endl;
            } else {
                std::string cuda_arch = installed_cuda_arch.empty()
                    ? SystemInfo::get_cuda_arch() : installed_cuda_arch;
                std::string visible_devices = SystemInfo::get_cuda_visible_devices_for_arch(
                    cuda_arch, /*require_safe_mask=*/!installed_cuda_arch.empty());
                if (!cuda_arch.empty() && !visible_devices.empty()) {
                    env_vars.push_back({"CUDA_VISIBLE_DEVICES", visible_devices});
                    LOG(INFO, log_tag)
                        << "Restricting CUDA_VISIBLE_DEVICES to " << visible_devices
                        << " for " << cuda_arch
                        << " CUDA asset; compatible GPUs remain available for multi-GPU offload"
                        << std::endl;
                }
            }
        }

#ifdef __linux__
        const char* existing_prime = std::getenv("__NV_PRIME_RENDER_OFFLOAD");
        if (!existing_prime || existing_prime[0] == '\0') {
            env_vars.push_back({"__NV_PRIME_RENDER_OFFLOAD", "1"});
            LOG(INFO, log_tag) << "Setting __NV_PRIME_RENDER_OFFLOAD=1 for PRIME Offload compatibility"
                               << std::endl;
        }
#endif
    }

    int BackendUtils::parse_gpu_device_index(const std::string& selection,
                                              const std::string& prefix) {
        std::string normalized = selection;
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (normalized.size() <= prefix.size() || normalized.compare(0, prefix.size(), prefix) != 0 ||
            !std::all_of(normalized.begin() + prefix.size(), normalized.end(),
                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            throw std::invalid_argument("Invalid GPU selection '" + selection +
                                        "' (expected " + prefix + "0, " + prefix + "1, ...)");
        }
        try {
            return std::stoi(normalized.substr(prefix.size()));
        } catch (const std::exception&) {
            throw std::invalid_argument("GPU index out of range: " + selection);
        }
    }

    std::string BackendUtils::cuda_visible_device_for_selection(
            const std::string& selection,
            const std::vector<std::pair<int, std::string>>& detected_gpus) {
        const int index = parse_gpu_device_index(selection, "cuda");
        for (const auto& gpu : detected_gpus) {
            if (gpu.first != index) continue;
            // A sole CUDA GPU can always be addressed as 0. Avoid UUID filtering
            // here: some RTX 50 drivers reject single-GPU UUID masks.
            if (detected_gpus.size() == 1 && index == 0) return "0";
            if (!gpu.second.empty()) return gpu.second;
            throw std::invalid_argument("Cannot safely select " + selection +
                ": NVIDIA GPU UUID unavailable");
        }
        throw std::invalid_argument("Selected GPU " + selection + " is not available");
    }

    void BackendUtils::validate_cuda_device_arch_for_selection(
            const std::string& selection,
            const std::string& required_arch,
            const std::vector<std::pair<int, std::string>>& detected_archs) {
        if (required_arch.empty()) return;
        const int index = parse_gpu_device_index(selection, "cuda");
        for (const auto& gpu : detected_archs) {
            if (gpu.first != index) continue;
            if (gpu.second == required_arch) return;
            throw std::invalid_argument("Selected GPU " + selection + " (" +
                (gpu.second.empty() ? "unknown architecture" : gpu.second) +
                ") does not match the installed sd.cpp CUDA asset architecture " + required_arch);
        }
        throw std::invalid_argument("Selected GPU " + selection + " is not available");
    }

    std::vector<std::pair<std::string, std::string>> BackendUtils::rocm_device_env_for_selection(
            const std::string& selection,
            const std::vector<std::pair<int, std::string>>& hip_gpus,
            int available_gpu_count) {
        const int index = parse_gpu_device_index(selection, "rocm");
        for (const auto& gpu : hip_gpus) {
            if (gpu.first != index) continue;
            if (!gpu.second.empty()) {
                // ROCr applies its mask first; HIP then sees the one GPU as 0.
                return {{"ROCR_VISIBLE_DEVICES", gpu.second}, {"HIP_VISIBLE_DEVICES", "0"}};
            }
            return {{"HIP_VISIBLE_DEVICES", std::to_string(index)}};
        }
        if (!hip_gpus.empty() || index >= available_gpu_count) {
            throw std::invalid_argument("Selected GPU " + selection + " is not available");
        }
        if (available_gpu_count > 1) {
            throw std::invalid_argument(
                "Cannot safely select " + selection + ": this host has " +
                std::to_string(available_gpu_count) +
                " AMD GPUs and their HIP device order is unknown. Use auto.");
        }
        return {{"HIP_VISIBLE_DEVICES", "0"}};
    }

    namespace {
        std::vector<std::pair<int, std::vector<std::string>>> rocm_gpu_ids(
                const std::vector<BackendUtils::RocmGpu>& gpus) {
            std::vector<std::pair<int, std::vector<std::string>>> ids;
            for (const auto& gpu : gpus) {
                if (gpu.hip_index >= 0) ids.push_back({gpu.hip_index, {gpu.uuid, gpu.pci_bus_id}});
            }
            return ids;
        }
    }  // namespace

    std::vector<BackendUtils::RocmGpu> BackendUtils::available_rocm_gpus(const json& system_info) {
        std::vector<RocmGpu> gpus;
        const auto devices = system_info.find("devices");
        if (devices == system_info.end() || !devices->is_object()) return gpus;
        const auto amd = devices->find("amd_gpu");
        if (amd == devices->end() || !amd->is_array()) return gpus;
        for (const auto& gpu : *amd) {
            if (!gpu.is_object() || !gpu.value("available", false)) continue;
            RocmGpu entry;
            entry.hip_index = gpu.value("hip_index", -1);
            entry.family = gpu.value("family", "");
            entry.uuid = gpu.value("uuid", "");
            entry.pci_bus_id = gpu.value("pci_bus_id", "");
            gpus.push_back(entry);
        }
        return gpus;
    }

    BackendUtils::RocmGpuSelection BackendUtils::select_rocm_gpu(
            const std::string& selection,
            const std::vector<RocmGpu>& gpus) {
        std::vector<std::pair<int, std::string>> hip_gpus;
        for (const auto& gpu : gpus) {
            if (gpu.hip_index >= 0) hip_gpus.emplace_back(gpu.hip_index, gpu.uuid);
        }
        const int index = parse_gpu_device_index(
            canonical_gpu_selection(selection, "rocm", rocm_gpu_ids(gpus)), "rocm");
        RocmGpuSelection chosen;
        chosen.selection = "rocm" + std::to_string(index);
        chosen.env = rocm_device_env_for_selection(chosen.selection, hip_gpus,
                                                   static_cast<int>(gpus.size()));
        for (const auto& gpu : gpus) {
            if (gpu.hip_index == index || (gpu.hip_index < 0 && gpus.size() == 1)) {
                chosen.gpu = gpu;
                return chosen;
            }
        }
        throw std::invalid_argument("Selected GPU " + selection + " is not available");
    }

    std::vector<std::string> BackendUtils::inherited_rocm_visibility(
            const std::vector<std::pair<std::string, std::string>>& env) {
        const auto sets = [&env](const std::string& name) {
            return std::any_of(env.begin(), env.end(),
                               [&name](const auto& entry) { return entry.first == name; });
        };
        std::vector<std::string> names;
        for (const char* name : {"ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES",
                                 "CUDA_VISIBLE_DEVICES", "GPU_DEVICE_ORDINAL"}) {
            const char* value = std::getenv(name);
            if (value == nullptr || *value == '\0' || sets(name)) continue;
            // HIP reads CUDA_VISIBLE_DEVICES only when HIP_VISIBLE_DEVICES is unset.
            if (std::string(name) == "CUDA_VISIBLE_DEVICES" && sets("HIP_VISIBLE_DEVICES")) continue;
            names.push_back(name);
        }
        return names;
    }

    void BackendUtils::warn_inherited_rocm_visibility(
            const std::string& log_tag,
            const std::vector<std::pair<std::string, std::string>>& env) {
        for (const auto& name : inherited_rocm_visibility(env)) {
            LOG(WARNING, log_tag) << name << "=" << std::getenv(name.c_str())
                                  << " is set and may hide the selected GPU" << std::endl;
        }
    }

    std::vector<std::pair<std::string, std::string>> BackendUtils::parse_ggml_device_list(
            const std::string& output) {
        std::vector<std::pair<std::string, std::string>> devices;
        std::istringstream lines(output);
        std::string line;
        while (std::getline(lines, line)) {
            const size_t tab = line.find('\t');
            if (tab == std::string::npos || tab == 0) continue;
            std::string description = line.substr(tab + 1);
            const size_t end = description.find_last_not_of(" \t\r\n");
            description = end == std::string::npos ? "" : description.substr(0, end + 1);
            devices.emplace_back(line.substr(0, tab), description);
        }
        return devices;
    }

    std::string BackendUtils::ggml_device_for_selection(
            const std::string& selection,
            const std::string& prefix,
            const std::vector<std::pair<std::string, std::string>>& devices) {
        const std::string wanted = prefix + std::to_string(parse_gpu_device_index(selection, prefix));
        std::string found;
        for (const auto& device : devices) {
            std::string name = device.first;
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (name == wanted) return device.first;
            if (name.compare(0, prefix.size(), prefix) == 0) {
                found += (found.empty() ? "" : ", ") + device.first +
                         (device.second.empty() ? "" : " (" + device.second + ")");
            }
        }
        throw std::invalid_argument("Selected GPU " + selection + " is not available" +
            (found.empty() ? std::string(": the backend reported no ") + prefix + " devices"
                           : ". The backend reported: " + found));
    }

    std::string BackendUtils::canonical_gpu_selection(
            const std::string& selection,
            const std::string& prefix,
            const std::vector<std::pair<int, std::vector<std::string>>>& gpus) {
        // Index forms and backend names are plain words; every id has a '-' (UUID)
        // or ':' (PCI address).
        if (selection.find_first_of("-:") == std::string::npos) return selection;
        auto lower = [](std::string text) {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        };
        const std::string wanted = lower(selection);
        for (const auto& gpu : gpus) {
            for (const auto& id : gpu.second) {
                if (!id.empty() && lower(id) == wanted) return prefix + std::to_string(gpu.first);
            }
        }
        throw std::invalid_argument("Selected GPU " + selection + " is not on this server");
    }

    std::string BackendUtils::resolve_gpu_selection(const std::string& selection,
                                                    const std::string& backend) {
        const bool cuda = backend.rfind("cuda", 0) == 0;
        const bool rocm = backend == "rocm" || backend.rfind("rocm-", 0) == 0;
        if (!cuda && !rocm) return selection;

        const json system_info = SystemInfoCache::get_system_info_with_cache();
        if (rocm) {
            return canonical_gpu_selection(selection, "rocm", rocm_gpu_ids(available_rocm_gpus(system_info)));
        }
        std::vector<std::pair<int, std::vector<std::string>>> gpus;
        if (system_info.contains("devices") && system_info["devices"].contains("nvidia_gpu") &&
            system_info["devices"]["nvidia_gpu"].is_array()) {
            int ordinal = 0;
            for (const auto& gpu : system_info["devices"]["nvidia_gpu"]) {
                const int position = ordinal++;
                if (!gpu.value("available", false)) continue;
                const int index = gpu.value("index", position);
                if (index < 0) continue;
                gpus.push_back({index, {gpu.value("uuid", ""), gpu.value("pci_bus_id", "")}});
            }
        }
        return canonical_gpu_selection(selection, "cuda", gpus);
    }

    void BackendUtils::apply_accelerator_device_env_vars(
            std::vector<std::pair<std::string, std::string>>& env_vars,
            const std::string& log_tag,
            const std::string& backend,
            const std::string& requested,
            const std::string& required_cuda_arch) {
        const bool automatic = requested.empty() || requested == "auto";
        const std::string selection = automatic ? requested : resolve_gpu_selection(requested, backend);
        if (selection != requested) {
            LOG(INFO, log_tag) << "GPU " << requested << " is " << selection << std::endl;
        }
        if (backend == "cuda") {
            if (automatic) {
                apply_cuda_env_vars(env_vars, log_tag);
                return;
            }

            const json system_info = SystemInfoCache::get_system_info_with_cache();
            std::vector<std::pair<int, std::string>> gpus;
            std::vector<std::pair<int, std::string>> gpu_archs;
            if (system_info.contains("devices") && system_info["devices"].contains("nvidia_gpu") &&
                system_info["devices"]["nvidia_gpu"].is_array()) {
                int ordinal = 0;
                for (const auto& gpu : system_info["devices"]["nvidia_gpu"]) {
                    if (gpu.value("available", false)) {
                        const int index = gpu.value("index", ordinal);
                        gpus.emplace_back(index, gpu.value("uuid", ""));
                        gpu_archs.emplace_back(index, gpu.value("family", ""));
                    }
                    ++ordinal;
                }
            }
            validate_cuda_device_arch_for_selection(selection, required_cuda_arch, gpu_archs);
            const std::string visible = cuda_visible_device_for_selection(selection, gpus);
            env_vars.emplace_back("CUDA_VISIBLE_DEVICES", visible);
            LOG(INFO, log_tag) << "Selecting " << selection
                               << " via CUDA_VISIBLE_DEVICES=" << visible << std::endl;
            apply_cuda_env_vars(env_vars, log_tag, /*skip_visible_devices=*/true);
            return;
        }
        if (backend == "rocm" || backend == "rocm-stable") {
            if (!automatic) {
                const RocmGpuSelection chosen = select_rocm_gpu(
                    selection, available_rocm_gpus(SystemInfoCache::get_system_info_with_cache()));
                for (const auto& [name, value] : chosen.env) {
                    env_vars.emplace_back(name, value);
                    LOG(INFO, log_tag) << "Selecting " << selection << " via " << name << "=" << value << std::endl;
                }
                warn_inherited_rocm_visibility(log_tag, chosen.env);
            }
            return;
        }
        if (backend == "vulkan") {
            if (!automatic) {
                const int index = parse_gpu_device_index(selection, "vulkan");
                env_vars.emplace_back("GGML_VK_VISIBLE_DEVICES", std::to_string(index));
                LOG(INFO, log_tag) << "Selecting Vulkan device index " << index
                                   << " via GGML_VK_VISIBLE_DEVICES" << std::endl;
            }
            return;
        }
        if (!automatic) {
            throw std::invalid_argument("GPU selection '" + selection +
                                        "' is not supported by backend '" + backend + "'");
        }
    }

    void BackendUtils::validate_device_backend_match(
            const std::string& backend,
            const std::string& target_device) {
        if (backend.empty() || backend == "auto" || backend == "system" || target_device.empty()) {
            return;
        }

        std::string lower_device = target_device;
        for (char& c : lower_device) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        std::string lower_backend = backend;
        for (char& c : lower_backend) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }

        const bool is_rocm_device = (lower_device.rfind("rocm", 0) == 0);
        const bool is_cuda_device = (lower_device.rfind("cuda", 0) == 0);
        const bool is_vulkan_device = (lower_device.rfind("vulkan", 0) == 0);

        const bool is_rocm_backend = (lower_backend.rfind("rocm", 0) == 0);
        const bool is_cuda_backend = (lower_backend.rfind("cuda", 0) == 0);
        const bool is_vulkan_backend = (lower_backend.rfind("vulkan", 0) == 0);

        if (is_rocm_device && !is_rocm_backend) {
            throw std::invalid_argument(
                "Device selection '" + target_device + "' contradicts backend choice '" + backend +
                "'. Expected a " + backend + " device identifier (e.g. " +
                (is_vulkan_backend ? "Vulkan0" : is_cuda_backend ? "CUDA0" : "a matching device") + ").");
        }
        if (is_cuda_device && !is_cuda_backend) {
            throw std::invalid_argument(
                "Device selection '" + target_device + "' contradicts backend choice '" + backend +
                "'. Expected a " + backend + " device identifier.");
        }
        if (is_vulkan_device && !is_vulkan_backend) {
            throw std::invalid_argument(
                "Device selection '" + target_device + "' contradicts backend choice '" + backend +
                "'. Expected a " + backend + " device identifier.");
        }
    }
} // namespace lemon::backends
