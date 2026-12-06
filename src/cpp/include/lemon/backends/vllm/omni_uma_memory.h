#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

namespace lemon::backends {

struct OmniUmaBudget {
    uint64_t total_ram = 0;
    uint64_t available_ram = 0;
    uint64_t max_gpu_bytes = 0;
    double gpu_fraction = 0.0;
};

inline OmniUmaBudget calculate_omni_uma_budget(uint64_t total_ram,
                                             uint64_t available_ram,
                                             uint64_t device_total) {
    constexpr uint64_t GiB = 1ULL << 30;
    if (total_ram < 16 * GiB || available_ram > total_ram || device_total == 0) {
        throw std::runtime_error("Cannot safely budget gfx1151 Omni: invalid system RAM reading");
    }
    const uint64_t reserve = std::max(8 * GiB, total_ram / 10);
    if (available_ram <= reserve + 6 * GiB) {
        throw std::runtime_error("Not enough available system RAM for gfx1151 Omni (including host reserve)");
    }
    // Limit all colocated stages together by actual host/cgroup headroom and
    // the HIP pool. A fixed percentage of total host RAM can starve the
    // thinker even when enough RAM is available for all stages and the reserve.
    // Keep the 32 GiB ceiling, 35% of post-reserve headroom, and at least 10%
    // of the HIP pool outside the stage budget.
    const uint64_t cap = std::min({32 * GiB,
                                   ((available_ram - reserve) / 100) * 65,
                                   (device_total / 10) * 9});
    if (cap < 6 * GiB) {
        throw std::runtime_error("Not enough available system RAM for gfx1151 Omni stages");
    }
    const double fraction = std::floor(
        (static_cast<double>(cap) / static_cast<double>(device_total)) * 10000.0) / 10000.0;
    if (fraction <= 0.0 || fraction > 0.9) {
        throw std::runtime_error("Invalid gfx1151 Omni memory fraction");
    }
    return {total_ram, available_ram, cap, fraction};
}

// mountinfo escapes whitespace and backslashes as octal byte sequences.
inline std::string omni_mount_path(const std::string& value) {
    std::string path;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 3 < value.size() &&
            value[i + 1] >= '0' && value[i + 1] <= '3' &&
            value[i + 2] >= '0' && value[i + 2] <= '7' &&
            value[i + 3] >= '0' && value[i + 3] <= '7') {
            path += static_cast<char>((value[i + 1] - '0') * 64 +
                (value[i + 2] - '0') * 8 + value[i + 3] - '0');
            i += 3;
        } else {
            path += value[i];
        }
    }
    return path;
}

inline uint64_t read_omni_cgroup_free(
    const std::filesystem::path& membership = "/proc/self/cgroup",
    const std::filesystem::path& mountinfo = "/proc/self/mountinfo") {
    namespace fs = std::filesystem;
    auto parse = [](const fs::path& path, uint64_t& value) -> bool {
        std::ifstream in(path);
        std::string word;
        if (!(in >> word) || word.empty() ||
            word.find_first_not_of("0123456789") != std::string::npos) return false;
        try {
            size_t end = 0;
            const auto parsed = std::stoull(word, &end);
            if (end != word.size()) return false;
            value = parsed;
            return true;
        } catch (...) {
            return false;
        }
    };
    auto has_memory = [](const std::string& controllers) {
        return ("," + controllers + ",").find(",memory,") != std::string::npos;
    };
    std::ifstream memberships(membership);
    std::string line, v1, v2;
    while (std::getline(memberships, line)) {
        const auto first = line.find(':');
        if (first == std::string::npos) continue;
        const auto second = line.find(':', first + 1);
        if (second == std::string::npos) continue;
        const auto controllers = line.substr(first + 1, second - first - 1);
        const auto path = line.substr(second + 1);
        if (controllers.empty()) v2 = path;
        else if (has_memory(controllers)) v1 = path;
    }
    uint64_t free = std::numeric_limits<uint64_t>::max();
    auto account = [&](const fs::path& dir, bool unified) {
        uint64_t limit = 0, current = 0;
        if (parse(dir / (unified ? "memory.max" : "memory.limit_in_bytes"), limit) &&
            limit < (1ULL << 60) &&
            parse(dir / (unified ? "memory.current" : "memory.usage_in_bytes"), current)) {
            free = std::min(free, limit > current ? limit - current : 0);
        }
    };
    auto safe_relative = [](const fs::path& path) {
        if (path.empty() || path.is_absolute()) return false;
        for (const auto& part : path) if (part == "..") return false;
        return true;
    };
    std::ifstream mounts(mountinfo);
    bool found_mount = false;
    while (std::getline(mounts, line)) {
        const auto separator = line.find(" - ");
        if (separator == std::string::npos) continue;
        std::istringstream left(line.substr(0, separator)), right(line.substr(separator + 3));
        std::string id, parent, dev, mount_root, mount_point, type, source, options;
        if (!(left >> id >> parent >> dev >> mount_root >> mount_point) ||
            !(right >> type >> source >> options)) continue;
        const bool unified = type == "cgroup2";
        if (!unified && (type != "cgroup" || !has_memory(options))) continue;
        const fs::path member = unified ? v2 : v1;
        if (!member.is_absolute()) continue;
        const fs::path root = omni_mount_path(mount_root);
        const fs::path mount = fs::path(omni_mount_path(mount_point)).lexically_normal();
        auto relative = member.lexically_relative(root);
        if (!safe_relative(relative)) {
            // A cgroup namespace can report a path relative to its own root.
            relative = member == "/" ? fs::path(".") : member.relative_path();
            if (!safe_relative(relative)) continue;
        }
        auto dir = relative == "." ? mount : (mount / relative).lexically_normal();
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        found_mount = true;
        // Both the child and its ancestors can impose a tighter limit.
        for (;;) {
            account(dir, unified);
            if (dir == mount || dir == dir.parent_path()) break;
            dir = dir.parent_path();
        }
    }
    if (!found_mount) {
        // Preserve the root probes for environments without visible mountinfo.
        account("/sys/fs/cgroup", true);
        account("/sys/fs/cgroup/memory", false);
    }
    return free;
}

inline OmniUmaBudget detect_omni_uma_budget(uint64_t device_total) {
    std::ifstream in("/proc/meminfo");
    std::string line;
    uint64_t total = 0, available = 0;
    while (std::getline(in, line)) {
        std::istringstream entry(line);
        std::string key, unit;
        uint64_t kib = 0;
        if (!(entry >> key >> kib >> unit) || unit != "kB") continue;
        if (key == "MemTotal:") total = kib * 1024;
        if (key == "MemAvailable:") available = kib * 1024;
    }
    if (total == 0 || available == 0) {
        throw std::runtime_error("Cannot read /proc/meminfo; refusing unbounded gfx1151 Omni start");
    }
    return calculate_omni_uma_budget(total, std::min(available, read_omni_cgroup_free()), device_total);
}

} // namespace lemon::backends
