#pragma once

#include <filesystem>
#include <system_error>

namespace lemon::hip_probe_detail {

// Match the backend's lookup priority, not this probe executable's directory.
// Return the first present candidate even if it is unusable: loading a
// different runtime would report a potentially different device order.
inline std::filesystem::path find_runtime_dll(
        const std::filesystem::path& backend_dir, const std::filesystem::path& system_dir,
        const std::filesystem::path::string_type& path_env) {
    namespace fs = std::filesystem;
    const auto candidate_in = [](const fs::path& dir) -> fs::path {
        if (!dir.is_absolute()) return {};
        const auto candidate = dir / "amdhip64_7.dll";
        std::error_code error;
        const auto status = fs::symlink_status(candidate, error);
        if (status.type() == fs::file_type::not_found ||
            error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory) {
            return {};
        }
        return candidate;
    };

    if (auto candidate = candidate_in(backend_dir); !candidate.empty()) return candidate;
    if (auto candidate = candidate_in(system_dir); !candidate.empty()) return candidate;

    fs::path::string_type entry;
    bool quoted = false;
    const auto try_entry = [&] { return candidate_in(fs::path(entry)); };
    for (const auto ch : path_env) {
        if (ch == '"') {
            quoted = !quoted;
        } else if (ch == ';' && !quoted) {
            if (auto candidate = try_entry(); !candidate.empty()) return candidate;
            entry.clear();
        } else {
            entry += ch;
        }
    }
    return try_entry();
}

}  // namespace lemon::hip_probe_detail
