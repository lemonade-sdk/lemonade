#pragma once

#include "lemon/models/model_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/safe_fs.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon::backends::strata::cache {

namespace fs = std::filesystem;

inline std::string key(const std::string& source) {
    const fs::path path = utils::path_from_utf8(source);
    std::string fingerprint = source;
    if (fs::is_regular_file(path)) {
        fingerprint += std::to_string(fs::file_size(path));
        fingerprint += std::to_string(static_cast<long long>(
            fs::last_write_time(path).time_since_epoch().count()));
    }
    return std::to_string(std::hash<std::string>{}(fingerprint));
}

inline bool real_directory(const fs::path& path) {
    return fs::is_directory(fs::symlink_status(path));
}

inline fs::path marker_for(const fs::path& pack) {
    // Keep ownership outside the pack so a partial recursive removal can be retried.
    return pack.parent_path() / (".lemonade-owner-" + utils::path_to_utf8(pack.filename()) + ".json");
}

inline fs::path shared_marker_for(const fs::path& asset) {
    return asset.parent_path() /
        (".lemonade-shared-" + utils::path_to_utf8(asset.filename()) + ".owned");
}

inline void write_marker(const fs::path& marker, const std::string& contents) {
    static std::atomic<unsigned long long> sequence{0};
    const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path temporary = marker.parent_path() /
        (utils::path_to_utf8(marker.filename()) + ".tmp-" + std::to_string(timestamp) + "-" +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
    try {
        std::ofstream out(temporary, std::ios::trunc);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out << contents;
        out.close();
        std::error_code ec;
        if (!utils::atomic_replace_file(temporary, marker, ec)) {
            throw std::runtime_error("Failed to replace Strata cache marker: " +
                                     utils::path_to_utf8(marker) + ": " + ec.message());
        }
    } catch (...) {
        std::error_code ec;
        fs::remove(temporary, ec);
        throw;
    }
}

inline void record_new_shared(const fs::path& asset, bool existed) {
    if (existed || !real_directory(asset.parent_path()) || !real_directory(asset)) return;
    const fs::path marker = shared_marker_for(asset);
    const auto status = fs::symlink_status(marker);
    if (fs::exists(status) && !fs::is_regular_file(status)) {
        throw std::runtime_error("Invalid Strata shared cache marker: " + utils::path_to_utf8(marker));
    }
    write_marker(marker, "lemonade");
}

inline void remove_shared(const fs::path& asset) {
    const fs::path marker = shared_marker_for(asset);
    if (!real_directory(asset.parent_path()) ||
        !fs::is_regular_file(fs::symlink_status(marker))) return;
    const auto status = fs::symlink_status(asset);
    if (fs::exists(status) && !fs::is_directory(status)) {
        LOG(WARNING, "Strata") << "Preserving unsafe shared cache path: "
                                << utils::path_to_utf8(asset) << std::endl;
        return;
    }
    if (fs::is_directory(status)) fs::remove_all(asset);
    fs::remove(marker);
}

inline void record(const fs::path& pack, const ModelInfo& info) {
    const fs::path cache_root = pack.parent_path().parent_path().parent_path().parent_path();
    for (fs::path path = pack;; path = path.parent_path()) {
        if (fs::is_symlink(fs::symlink_status(path))) {
            throw std::runtime_error("Strata cache contains a symbolic link: " + utils::path_to_utf8(path));
        }
        if (path == cache_root) break;
    }
    fs::create_directories(pack);
    const fs::path marker = marker_for(pack);
    json data = {{"source", info.resolved_path()}, {"owners", json::object()}};
    if (fs::exists(fs::symlink_status(marker))) {
        if (!fs::is_regular_file(fs::symlink_status(marker))) {
            throw std::runtime_error("Invalid Strata cache ownership marker: " +
                                     utils::path_to_utf8(marker));
        }
        std::ifstream in(marker);
        in >> data;
        if (!data.is_object() || !data.contains("owners") || !data["owners"].is_object() ||
            data.value("source", "") != info.resolved_path()) {
            throw std::runtime_error("Invalid Strata cache ownership marker: " +
                                     utils::path_to_utf8(marker));
        }
    }
    data["owners"][info.model_name] = info.checkpoint();
    write_marker(marker, data.dump(2));
}

inline bool has_other_packs(const fs::path& packs, const std::set<fs::path>& removing,
                            const std::set<fs::path>& orphan_markers) {
    const auto status = fs::symlink_status(packs);
    if (!fs::exists(status)) return false;
    if (!fs::is_directory(status)) return true;
    for (const auto& entry : fs::directory_iterator(packs)) {
        if (removing.count(entry.path()) || orphan_markers.count(entry.path())) continue;
        bool marker_of_removed = false;
        for (const auto& pack : removing) {
            if (marker_for(pack) == entry.path()) {
                marker_of_removed = true;
                break;
            }
        }
        if (!marker_of_removed) return true;
    }
    return false;
}

inline bool has_other_legacy_packs(const fs::path& version_dir, const std::set<fs::path>& removing) {
    for (const auto& entry : fs::directory_iterator(version_dir)) {
        const std::string name = utils::path_to_utf8(entry.path().filename());
        if (!name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isdigit(c) != 0;
            }) && !removing.count(entry.path())) {
            return true;
        }
    }
    return false;
}

inline void remove(const fs::path& root, const ModelInfo& info,
                   const std::vector<ModelInfo>& others) {
    if (!real_directory(root)) {
        if (fs::exists(fs::symlink_status(root))) {
            LOG(WARNING, "Strata") << "Preserving unsafe cache path: "
                                    << utils::path_to_utf8(root) << std::endl;
        }
        return;
    }
    const std::string source = info.resolved_path();
    const std::string legacy_key = !source.empty() && fs::exists(utils::path_from_utf8(source))
        ? key(source) : "";
    const std::vector<std::string> backends{"cuda", "rocm", "sycl", "metal"};
    std::set<std::string> touched_versions;
    std::set<fs::path> touched_backend_versions;
    std::set<fs::path> removing;
    std::set<fs::path> orphan_markers;

    for (const auto& backend : backends) {
        const fs::path backend_dir = root / backend;
        if (!real_directory(backend_dir)) {
            if (fs::exists(fs::symlink_status(backend_dir))) {
                LOG(WARNING, "Strata") << "Preserving unsafe cache path: "
                                        << utils::path_to_utf8(backend_dir) << std::endl;
            }
            continue;
        }
        for (const auto& version_entry : fs::directory_iterator(backend_dir)) {
            if (!real_directory(version_entry.path())) continue;
            const std::string version = utils::path_to_utf8(version_entry.path().filename());
            if (!utils::is_safe_path_component(version)) continue;
            for (const fs::path& entries_root : {version_entry.path() / "packs", version_entry.path()}) {
                if (!real_directory(entries_root)) continue;
                for (const auto& entry : fs::directory_iterator(entries_root)) {
                    if (entries_root == version_entry.path() && entry.path().filename() == "packs") continue;
                    if (!real_directory(entry.path())) {
                        if (entries_root != version_entry.path() / "packs") continue;
                        const std::string name = utils::path_to_utf8(entry.path().filename());
                        const std::string prefix = ".lemonade-owner-";
                        const std::string suffix = ".json";
                        if (!fs::is_regular_file(fs::symlink_status(entry.path())) ||
                            name.size() <= prefix.size() + suffix.size() ||
                            name.compare(0, prefix.size(), prefix) != 0 ||
                            name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
                        const std::string hash = name.substr(prefix.size(),
                                                             name.size() - prefix.size() - suffix.size());
                        if (!std::all_of(hash.begin(), hash.end(), [](unsigned char c) {
                                return std::isdigit(c) != 0;
                            }) || fs::exists(fs::symlink_status(entries_root / hash))) continue;
                        std::ifstream in(entry.path());
                        const json data = json::parse(in, nullptr, false);
                        if (data.is_object() && data.contains("owners") && data["owners"].is_object() &&
                            data["owners"].contains(info.model_name) &&
                            data["owners"][info.model_name].is_string() &&
                            data["owners"][info.model_name] == info.checkpoint()) {
                            orphan_markers.insert(entry.path());
                            touched_versions.insert(version);
                            touched_backend_versions.insert(version_entry.path());
                        }
                        continue;
                    }
                    const std::string entry_name = utils::path_to_utf8(entry.path().filename());
                    if (!utils::is_safe_path_component(entry_name)) continue;
                    const fs::path marker = marker_for(entry.path());
                    json data;
                    bool marked = false;
                    if (fs::exists(fs::symlink_status(marker)) &&
                        !fs::is_regular_file(fs::symlink_status(marker))) {
                        LOG(WARNING, "Strata") << "Preserving cache with unsafe ownership marker: "
                                                << utils::path_to_utf8(marker) << std::endl;
                        continue;
                    }
                    if (fs::is_regular_file(fs::symlink_status(marker))) {
                        std::ifstream in(marker);
                        data = json::parse(in, nullptr, false);
                        marked = data.is_object() && data.contains("source") &&
                            data["source"].is_string() && data.contains("owners") &&
                            data["owners"].is_object();
                        if (!marked) {
                            LOG(WARNING, "Strata") << "Preserving cache with invalid ownership marker: "
                                                    << utils::path_to_utf8(entry.path()) << std::endl;
                            continue;
                        }
                    }
                    const bool legacy_match = (!marked || data["source"] == source) &&
                        !legacy_key.empty() && entry_name == legacy_key;
                    const bool owner_match = marked && (source.empty() || data["source"] == source) &&
                        data["owners"].contains(info.model_name) &&
                        data["owners"][info.model_name].is_string() &&
                        data["owners"][info.model_name] == info.checkpoint();
                    if (!legacy_match && !owner_match) continue;

                    const std::string pack_source = marked ? data["source"].get<std::string>() : source;
                    bool shared = false;
                    for (const auto& other : others) {
                        if (other.downloaded && other.resolved_path() == pack_source && !pack_source.empty() &&
                            fs::exists(utils::path_from_utf8(pack_source))) {
                            record(entry.path(), other);
                            shared = true;
                            continue;
                        }
                        if (marked && other.downloaded && data["owners"].contains(other.model_name) &&
                            data["owners"][other.model_name].is_string() &&
                            data["owners"][other.model_name] == other.checkpoint()) {
                            shared = true;
                        }
                    }
                    if (shared) continue;
                    removing.insert(entry.path());
                    touched_versions.insert(version);
                    touched_backend_versions.insert(version_entry.path());
                }
            }
        }
    }

    // Shared assets go first, while their owning packs still identify a retry.
    const fs::path mtp_root = root / "mtp";
    for (const auto& version : touched_versions) {
        bool shared = false;
        for (const auto& backend : backends) {
            const fs::path backend_dir = root / backend;
            if (!real_directory(backend_dir)) {
                if (fs::exists(fs::symlink_status(backend_dir))) shared = true;
                continue;
            }
            const fs::path version_dir = backend_dir / utils::path_from_utf8(version);
            if (!real_directory(version_dir)) {
                if (fs::exists(fs::symlink_status(version_dir))) shared = true;
                continue;
            }
            if (has_other_packs(version_dir / "packs", removing, orphan_markers) ||
                has_other_legacy_packs(version_dir, removing)) {
                shared = true;
            } else if (touched_backend_versions.count(version_dir)) {
                const fs::path draft = version_dir / "dflash2";
                remove_shared(draft);
            }
        }
        const fs::path mtp = mtp_root / utils::path_from_utf8(version);
        if (!shared) remove_shared(mtp);
    }
    for (const auto& pack : removing) {
        LOG(INFO, "Strata") << "Removing model cache: " << utils::path_to_utf8(pack) << std::endl;
        fs::remove_all(pack);
        fs::remove(marker_for(pack));
    }
    for (const auto& marker : orphan_markers) fs::remove(marker);
}

}  // namespace lemon::backends::strata::cache
