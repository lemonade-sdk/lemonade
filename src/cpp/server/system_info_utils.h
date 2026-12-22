#pragma once

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lemon::system_info_detail {

inline const std::set<std::string>& cuda_supported_archs() {
    static const std::set<std::string> archs = {
        "sm_75",   // Turing       (RTX 20, GTX 16, T4, Quadro RTX)
        "sm_80",   // Ampere DC    (A100)
        "sm_86",   // Ampere       (RTX 30, A40, A6000, A4000)
        "sm_89",   // Ada Lovelace (RTX 40, L40, L4)
        "sm_90",   // Hopper       (H100, H200)
        "sm_100",  // Blackwell DC (B100, B200)
        "sm_120",  // Blackwell    (RTX 50)
        "sm_121",  // Blackwell    (GB10 / Thor SoC)
    };
    return archs;
}

// b12644 is the first shipped CUDA 13.2 release with sm_all assets.
inline int llamacpp_cuda_build_number(const std::string& tag) {
    if (tag.size() < 2 || tag.size() > 10 || tag.front() != 'b' ||
        !std::all_of(tag.begin() + 1, tag.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return 0;
    }
    return std::stoi(tag.substr(1));
}

inline bool llamacpp_cuda_has_sm_all(const std::string& tag) {
    return llamacpp_cuda_build_number(tag) >= 12644;
}

// sm_all is an asset target, never a hardware family. Keep unshipped
// architectures (including pre-Turing GPUs) out of every CUDA asset.
inline bool cuda_asset_covers_arch(const std::string& asset,
                                   const std::string& arch) {
    return cuda_supported_archs().count(arch) &&
           (asset == arch || asset == "sm_all");
}

// Return no mask when every available GPU is compatible. If some GPUs must
// be hidden, use UUIDs rather than guessing CUDA's runtime ordinals. A missing
// safe mask is distinct from "no filtering needed".
inline std::optional<std::string> cuda_visibility_for_asset(
        const std::string& asset,
        const std::vector<std::pair<std::string, std::string>>& devices) {
    bool incompatible = false;
    std::string mask;
    for (const auto& [arch, uuid] : devices) {
        if (!cuda_asset_covers_arch(asset, arch)) {
            incompatible = true;
        } else if (!uuid.empty()) {
            if (!mask.empty()) mask += ",";
            mask += uuid;
        }
    }
    if (!incompatible) return std::string{};
    if (mask.empty()) return std::nullopt;
    return mask;
}

inline std::string select_cuda_asset_arch(const std::vector<std::string>& archs,
                                          bool allow_mixed) {
    std::set<std::string> supported;
    std::string best;
    int best_sm = 0;
    for (const auto& arch : archs) {
        if (!cuda_supported_archs().count(arch)) continue;
        supported.insert(arch);
        const int sm = std::stoi(arch.substr(3));
        if (sm > best_sm) {
            best_sm = sm;
            best = arch;
        }
    }
    return allow_mixed && supported.size() > 1 ? "sm_all" : best;
}

inline std::string llamacpp_cuda_asset_arch(const std::string& filename) {
    const auto pos = filename.find("-cuda-");
    if (pos == std::string::npos) return "";
    const auto start = pos + 6;
    const auto end = filename.find('-', start);
    if (end == std::string::npos) return "";
    const auto arch = filename.substr(start, end - start);
    return arch == "sm_all" || cuda_supported_archs().count(arch) ? arch : "";
}

// The version check is separate; comparing the complete asset filename also
// protects against reusing an archive from a different host platform.
inline bool llamacpp_cuda_asset_matches(const std::string& installed,
                                       const std::string& requested) {
    if (installed.empty()) return false;
    if (installed == requested) return true;
    const auto arch = llamacpp_cuda_asset_arch(requested);
    if (llamacpp_cuda_asset_arch(installed) != "sm_all" ||
        !cuda_supported_archs().count(arch)) return false;
    auto equivalent = installed;
    equivalent.replace(equivalent.find("-cuda-") + 6, 6, arch);
    return equivalent == requested;
}

// Map a CUDA Compute Capability "MAJOR.MINOR" string to the sm_XX token used
// in llamacpp-cuda release filenames. Keep the parsing behavior identical to
// the server path so this helper is the single implementation under test.
inline std::string compute_cap_to_sm(const std::string& compute_cap) {
    const size_t dot = compute_cap.find('.');
    if (dot == std::string::npos) return "";

    const std::string major = compute_cap.substr(0, dot);
    const std::string minor = compute_cap.substr(dot + 1);
    if (major.empty() || minor.empty()) return "";

    try {
        const int m = std::stoi(major);
        const int n = std::stoi(minor);
        return "sm_" + std::to_string(m * 10 + n);
    } catch (...) {
        return "";
    }
}

// Match a concrete device family against exact or trailing-X family tokens.
inline bool device_matches_constraint(
    const std::string& device_family,
    const std::set<std::string>& allowed_families) {
    if (allowed_families.empty()) {
        return true;
    }
    if (allowed_families.count(device_family) > 0) {
        return true;
    }

    for (const auto& allowed_family : allowed_families) {
        if (allowed_family.size() > 1 && allowed_family.back() == 'X') {
            const std::string prefix = allowed_family.substr(0, allowed_family.size() - 1);
            if (device_family.compare(0, prefix.size(), prefix) == 0) {
                return true;
            }
        }
    }
    return false;
}

// Infer CUDA architecture from an NVIDIA marketing name when compute_cap is
// unavailable. Only architectures with published llamacpp-cuda binaries are
// represented here.
inline std::string identify_cuda_arch_from_name(const std::string& device_name) {
    std::string name = device_name;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    static const std::vector<std::string> nvidia_ids = {
        "nvidia", "geforce", "rtx", "gtx", "quadro", "tesla", "titan",
        "a100", "a40", "a30", "a10", "h100", "h200", "b100", "b200",
        "l40", "gb10",
    };

    const bool is_nvidia = std::any_of(
        nvidia_ids.begin(), nvidia_ids.end(), [&](const std::string& id) {
            return name.find(id) != std::string::npos;
        });
    if (!is_nvidia) {
        return "";
    }

    // Data-center Blackwell must win before the generic "blackwell" keyword.
    if (name.find("b100") != std::string::npos ||
        name.find("b200") != std::string::npos) {
        return "sm_100";
    }

    static const std::vector<std::pair<std::string, std::vector<std::string>>> table = {
        {"sm_121", {"gb10"}},
        {"sm_100", {"b100", "b200"}},
        {"sm_120", {"blackwell", "rtx 50", "rtx50", "5090", "5080", "5070", "5060",
                    "rtx pro 6000", "rtx pro 5000", "rtx pro 4500", "rtx pro 4000",
                    "rtx pro 3500", "rtx pro 3000", "rtx pro 2000", "rtx pro 1000"}},
        {"sm_90",  {"h100", "h200"}},
        {"sm_89",  {"rtx 40", "rtx40", "4090", "4080", "4070", "4060", "l40", " l4"}},
        {"sm_80",  {"a100"}},
        {"sm_86",  {"rtx 30", "rtx30", "3090", "3080", "3070", "3060", "3050",
                    "a40", "a30", "a10", "a6000", "a5000", "a4000", "a2000"}},
        {"sm_75",  {"rtx 20", "rtx20", "2080", "2070", "2060",
                    "gtx 16", "gtx16", "1660", "1650",
                    "titan rtx", "quadro rtx", " t4"}},
    };

    for (const auto& [sm, keywords] : table) {
        for (const auto& keyword : keywords) {
            if (name.find(keyword) != std::string::npos) {
                return sm;
            }
        }
    }
    return "";
}

// Splits a dotted numeric version ("576.02", "575.51.03") into its parts. Empty
// when any part is not a plain decimal number, so "Unknown" or "N/A" never compares.
inline std::vector<int> parse_numeric_version(const std::string& version) {
    std::vector<int> parts;
    std::string part;
    std::stringstream ss(version);
    while (std::getline(ss, part, '.')) {
        if (part.empty() || part.size() > 9 ||
            !std::all_of(part.begin(), part.end(),
                         [](unsigned char c) { return std::isdigit(c) != 0; })) {
            return {};
        }
        parts.push_back(std::stoi(part));
    }
    return parts;
}

// True only when both versions parse and `installed` sorts before `minimum`. An
// unreadable version is never treated as too old, so detection gaps cannot block a
// working driver.
inline bool nvidia_driver_older_than(const std::string& installed,
                                     const std::string& minimum) {
    const auto have = parse_numeric_version(installed);
    const auto want = parse_numeric_version(minimum);
    if (have.empty() || want.empty()) {
        return false;
    }
    const size_t n = std::max(have.size(), want.size());
    for (size_t i = 0; i < n; ++i) {
        const int a = i < have.size() ? have[i] : 0;
        const int b = i < want.size() ? want[i] : 0;
        if (a != b) {
            return a < b;
        }
    }
    return false;
}

// Windows reports NVIDIA drivers in the Windows driver-store format, whose last five
// digits are NVIDIA's own version: 32.0.15.7602 -> 576.02. Versions that are not in
// that four-part form are returned unchanged.
inline std::string nvidia_driver_version_from_windows(const std::string& version) {
    const auto parts = parse_numeric_version(version);
    if (parts.size() != 4) {
        return version;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d%04d", parts[2], parts[3]);
    const std::string digits(buf);
    if (digits.size() < 5) {
        return version;
    }
    const std::string tail = digits.substr(digits.size() - 5);
    return std::to_string(std::stoi(tail.substr(0, 3))) + "." + tail.substr(3);
}

// Oldest NVIDIA driver that can run a backend's CUDA binaries under minor
// version compatibility. The managed llama.cpp CUDA 13.x builds require R580.
// Preserve the previous CUDA 12 floor for explicit legacy pins/local binaries.
inline std::string cuda_min_driver_version(const std::string& recipe,
                                           const std::string& backend,
                                           const std::string& os,
                                           bool legacy_cuda = false) {
    if (recipe == "llamacpp" && backend == "cuda") {
        if (os == "windows") return legacy_cuda ? "528.33" : "580";
        if (os == "linux") return legacy_cuda ? "525.60.13" : "580";
    }
    return "";
}

// KFD publishes a GPU's ISA as packed decimal (110501 -> gfx1151), where the minor and
// step fields are hex nibbles. Empty when the value is not a decimal integer; the CPU
// node's 0 yields the unmatchable "gfx000" rather than an error.
inline std::string gfx_target_version_to_arch(const std::string& gfx_target_version) {
    if (gfx_target_version.empty() ||
        !std::all_of(gfx_target_version.begin(), gfx_target_version.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return "";
    }

    int packed = 0;
    try {
        packed = std::stoi(gfx_target_version);
    } catch (const std::exception&) {
        return "";
    }

    char buf[16];
    std::snprintf(buf, sizeof(buf), "gfx%d%x%x",
                  packed / 10000, (packed / 100) % 100, packed % 100);
    return std::string(buf);
}

// Keeps the ISA visible next to the driver's marketing name, since users match it
// against the arch targets backends are published for. Either half may be missing:
// the marketing name needs a driver that reports one, and the ISA needs a
// recognizable gfx_target_version.
inline std::string gpu_display_name(const std::string& marketing_name,
                                    const std::string& arch) {
    if (marketing_name.empty()) {
        return arch;
    }
    if (arch.empty() || marketing_name == arch) {
        return marketing_name;
    }
    return marketing_name + " (" + arch + ")";
}

// Reads the amdgpu driver's own per-device accounting under `kfd_nodes_dir` (KFD
// topology) and `drm_dir` (/sys/class/drm). Both are world-readable, unlike the libdrm
// probe elsewhere in this file's callers, which needs O_RDWR on a render node and so
// answers wrongly for a service account outside the `render` group.
//
// Reports nothing unless exactly one GPU matches: two of the same ISA leave no way to say
// which one a launch lands on, and guessing would size against the wrong device.
inline bool rocm_device_memory_from_sysfs(const std::filesystem::path& kfd_nodes_dir,
                                          const std::filesystem::path& drm_dir,
                                          const std::string& arch,
                                          uint64_t& free_bytes,
                                          uint64_t& total_bytes) {
    namespace fs = std::filesystem;

    if (arch.empty()) {
        return false;
    }

    std::error_code ec;
    if (!fs::is_directory(kfd_nodes_dir, ec)) {
        return false;
    }

    std::string wanted = arch;
    std::transform(wanted.begin(), wanted.end(), wanted.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::vector<std::string> matching_render_minors;
    for (fs::directory_iterator it(kfd_nodes_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        std::ifstream props(it->path() / "properties");
        if (!props.is_open()) {
            continue;
        }

        std::string line;
        std::string gfx_target_version;
        std::string drm_render_minor;
        while (std::getline(props, line)) {
            const size_t space = line.find(' ');
            if (space == std::string::npos) {
                continue;
            }
            const std::string key = line.substr(0, space);
            std::string value = line.substr(space + 1);
            const size_t end_of_value = value.find_last_not_of(" \t\n\r");
            value = end_of_value == std::string::npos
                ? ""
                : value.substr(0, end_of_value + 1);

            if (key == "gfx_target_version") {
                gfx_target_version = value;
            } else if (key == "drm_render_minor") {
                drm_render_minor = value;
            }
        }

        // drm_render_minor -1 marks a GPU with no render node, which no userspace
        // runtime can open. The CPU node needs no special case: its packed version of 0
        // cannot match a real ISA.
        if (drm_render_minor.empty() || drm_render_minor == "-1") {
            continue;
        }
        if (gfx_target_version_to_arch(gfx_target_version) == wanted) {
            matching_render_minors.push_back(drm_render_minor);
        }
    }

    if (matching_render_minors.size() != 1) {
        return false;
    }

    auto read_u64 = [](const fs::path& path, uint64_t& value) {
        std::ifstream file(path);
        return file.is_open() && static_cast<bool>(file >> value);
    };

    const fs::path device_dir =
        drm_dir / ("renderD" + matching_render_minors.front()) / "device";
    uint64_t used = 0;
    uint64_t total = 0;
    if (!read_u64(device_dir / "mem_info_vram_used", used) ||
        !read_u64(device_dir / "mem_info_vram_total", total) ||
        total == 0 || used > total) {
        return false;
    }

    free_bytes = total - used;
    total_bytes = total;
    return true;
}

struct KfdGpuNode {
    long node_id = -1;
    int hip_index = -1;
    std::string gfx_target_version;
    std::string drm_render_minor;
    uint64_t unique_id = 0;
    uint32_t domain = 0;
    uint32_t location_id = 0;
};

// HIP numbers GPUs in KFD node order, skipping the CPU node. Directory iteration
// order is unspecified, so nodes are sorted by their numeric id first.
inline std::vector<KfdGpuNode> kfd_gpu_nodes(const std::filesystem::path& kfd_nodes_dir) {
    namespace fs = std::filesystem;

    std::error_code ec;
    std::vector<std::pair<long, fs::path>> nodes;
    for (fs::directory_iterator it(kfd_nodes_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        try {
            nodes.emplace_back(std::stol(it->path().filename().string()), it->path());
        } catch (const std::exception&) {
        }
    }
    std::sort(nodes.begin(), nodes.end());

    std::vector<KfdGpuNode> gpus;
    for (const auto& node : nodes) {
        std::ifstream props(node.second / "properties");
        KfdGpuNode gpu;
        gpu.node_id = node.first;
        std::string key;
        std::string value;
        while (props >> key >> value) {
            try {
                if (key == "gfx_target_version") gpu.gfx_target_version = value;
                else if (key == "drm_render_minor") gpu.drm_render_minor = value;
                else if (key == "unique_id") gpu.unique_id = std::stoull(value);
                else if (key == "domain") gpu.domain = static_cast<uint32_t>(std::stoul(value));
                else if (key == "location_id") gpu.location_id = static_cast<uint32_t>(std::stoul(value));
            } catch (const std::exception&) {
            }
        }
        if (gpu.gfx_target_version.empty() || gpu.gfx_target_version == "0") {
            continue;
        }
        gpu.hip_index = static_cast<int>(gpus.size());
        gpus.push_back(std::move(gpu));
    }
    return gpus;
}

inline std::string pci_bus_id(uint32_t domain, uint32_t bus, uint32_t device, uint32_t function) {
    char text[16];
    std::snprintf(text, sizeof(text), "%04x:%02x:%02x.%x", domain & 0xffff, bus & 0xff,
                  device & 0x1f, function & 0x7);
    return text;
}

// KFD packs the PCI address as location_id = bus << 8 | device << 3 | function.
inline std::string kfd_pci_bus_id(const KfdGpuNode& gpu) {
    return pci_bus_id(gpu.domain, gpu.location_id >> 8, (gpu.location_id >> 3) & 0x1f,
                      gpu.location_id & 0x7);
}

// The UUID ROCr reports and ROCR_VISIBLE_DEVICES accepts: "GPU-" and unique_id as 16
// hex digits. Empty for a GPU without one, which ROCr reports as "GPU-XX".
inline std::string rocm_uuid(uint64_t unique_id) {
    if (unique_id == 0) return "";
    char text[24];
    std::snprintf(text, sizeof(text), "GPU-%016llx", static_cast<unsigned long long>(unique_id));
    return text;
}

inline std::vector<std::string> rocm_archs_for_visible_devices(
        const std::filesystem::path& kfd_nodes_dir, std::string_view visible_devices) {
    if (visible_devices.empty()) return {};

    const auto gpus = kfd_gpu_nodes(kfd_nodes_dir);
    std::set<size_t> seen;
    std::vector<std::string> archs;
    while (!visible_devices.empty()) {
        const auto comma = visible_devices.find(',');
        const auto entry = visible_devices.substr(0, comma);
        const auto begin = entry.find_first_not_of(" \t\r\n\v\f");
        if (begin == std::string_view::npos) break;
        const auto end = entry.find_last_not_of(" \t\r\n\v\f");
        std::string token(entry.substr(begin, end - begin + 1));
        char* parsed_end = nullptr;
        const long ordinal = std::strtol(token.c_str(), &parsed_end, 0);
        size_t index = gpus.size();
        if (*parsed_end == '\0' && ordinal >= 0 && static_cast<size_t>(ordinal) < gpus.size()) {
            index = static_cast<size_t>(ordinal);
        } else {
            std::transform(token.begin(), token.end(), token.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (token.size() > 4 && token.compare(0, 4, "gpu-") == 0) {
                for (size_t i = 0; i < gpus.size(); ++i) {
                    const std::string uuid = rocm_uuid(gpus[i].unique_id);
                    if (uuid.empty() ||
                        uuid.compare(4, token.size() - 4, token, 4, token.size() - 4) != 0) {
                        continue;
                    }
                    if (index != gpus.size()) return archs;
                    index = i;
                }
            }
        }
        if (index == gpus.size() || !seen.insert(index).second) break;
        auto arch = gfx_target_version_to_arch(gpus[index].gfx_target_version);
        if (arch.empty()) break;
        archs.push_back(std::move(arch));

        if (comma == std::string_view::npos) break;
        visible_devices.remove_prefix(comma + 1);
    }
    return archs;
}

inline std::string parse_linux_device_assignment(const std::string& dev_text) {
    size_t end = dev_text.size();
    while (end > 0 && (dev_text[end - 1] == '\n' || dev_text[end - 1] == '\r')) {
        --end;
    }
    const std::string trimmed = dev_text.substr(0, end);
    const size_t colon = trimmed.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == trimmed.size() ||
        trimmed.find(':', colon + 1) != std::string::npos) {
        return "";
    }
    auto parse_u32 = [](const std::string& s, uint32_t& out) -> bool {
        uint64_t value = 0;
        for (char c : s) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + static_cast<uint64_t>(c - '0');
            if (value > UINT32_MAX) return false;
        }
        out = static_cast<uint32_t>(value);
        return true;
    };
    uint32_t major_num = 0;
    uint32_t minor_num = 0;
    if (!parse_u32(trimmed.substr(0, colon), major_num) ||
        !parse_u32(trimmed.substr(colon + 1), minor_num)) {
        return "";
    }
    return "linux_device:" + std::to_string(major_num) + ":" + std::to_string(minor_num);
}

inline std::string linux_drm_device_assignment(const std::filesystem::path& drm_class_dir,
                                               const std::string& drm_render_minor) {
    if (drm_render_minor.empty() ||
        !std::all_of(drm_render_minor.begin(), drm_render_minor.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return "";
    }
    std::ifstream dev_file(drm_class_dir / ("renderD" + drm_render_minor) / "dev");
    if (!dev_file) return "";
    const std::string content((std::istreambuf_iterator<char>(dev_file)),
                              std::istreambuf_iterator<char>());
    return parse_linux_device_assignment(content);
}

inline std::string windows_adapter_assignment(int32_t high_part, uint32_t low_part,
                                              uint32_t physical_adapter_index = 0) {
    const uint64_t encoded =
        (static_cast<uint64_t>(static_cast<uint32_t>(high_part)) << 32) |
        static_cast<uint64_t>(low_part);
    char text[64];
    std::snprintf(text, sizeof(text), "windows_adapter:%016llx:%u",
                  static_cast<unsigned long long>(encoded), physical_adapter_index);
    return text;
}

struct HipProbeDevice {
    int hip_index = -1;
    std::string pci_bus_id;
    std::string name;
};

// The internal HIP probe prints one "index<TAB>pci_bus_id<TAB>name" line per device.
inline std::vector<HipProbeDevice> parse_hip_probe_output(const std::string& output) {
    std::vector<HipProbeDevice> devices;
    std::istringstream lines(output);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t first = line.find('\t');
        const size_t second = first == std::string::npos ? first : line.find('\t', first + 1);
        if (second == std::string::npos) continue;
        HipProbeDevice device;
        try {
            device.hip_index = std::stoi(line.substr(0, first));
        } catch (const std::exception&) {
            continue;
        }
        device.pci_bus_id = line.substr(first + 1, second - first - 1);
        device.name = line.substr(second + 1);
        devices.push_back(std::move(device));
    }
    return devices;
}

// Windows display discovery reports bus, device and function, but not the domain.
inline std::string windows_pci_address_without_domain(std::string id) {
    std::transform(id.begin(), id.end(), id.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const size_t colon = id.find(':');
    return colon != std::string::npos && id.find(':', colon + 1) != std::string::npos
        ? id.substr(colon + 1) : id;
}

inline int hip_index_for_pci_bus_id(const std::vector<HipProbeDevice>& devices,
                                    const std::string& pci_bus_id) {
    const std::string wanted = windows_pci_address_without_domain(pci_bus_id);
    for (const auto& device : devices) {
        if (!wanted.empty() && windows_pci_address_without_domain(device.pci_bus_id) == wanted) {
            return device.hip_index;
        }
    }
    return -1;
}

inline void validate_windows_rocm_pci_selector(const std::string& selection) {
    const size_t start = selection.compare(0, 5, "0000:") == 0 ? 5 : 0;
    const auto hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    };
    // bb:dd.f has an 8-bit bus, a 5-bit device and a 3-bit function.
    if (selection.size() != start + 7 ||
        !hex(selection[start]) || !hex(selection[start + 1]) || selection[start + 2] != ':' ||
        (selection[start + 3] != '0' && selection[start + 3] != '1') ||
        !hex(selection[start + 4]) || selection[start + 5] != '.' ||
        selection[start + 6] < '0' || selection[start + 6] > '7') {
        throw std::invalid_argument("Expected one Windows PCI address as 0000:bb:dd.f or bb:dd.f");
    }
}

// Unlike the telemetry hint, an explicit launch pin must not pick the first
// match when two devices have the same bus address in different PCI domains.
inline std::string llamacpp_rocm_device_for_pci(const std::vector<HipProbeDevice>& devices,
                                               const std::vector<std::string>& windows_pci_ids,
                                               const std::string& selection) {
    validate_windows_rocm_pci_selector(selection);
    const auto wanted = windows_pci_address_without_domain(selection);
    // Windows supplies a synthetic domain. Count matches in the physical
    // inventory too: a HIP visibility filter can hide one of two PCI twins.
    const auto physical_matches = std::count_if(
        windows_pci_ids.begin(), windows_pci_ids.end(),
        [&wanted](const std::string& pci) { return windows_pci_address_without_domain(pci) == wanted; });
    if (physical_matches != 1) {
        throw std::invalid_argument("Selected AMD GPU " + selection +
                                    " does not identify exactly one physical PCI device on Windows; "
                                    "use a llama.cpp ROCm device name instead");
    }

    int index = -1;
    for (const auto& device : devices) {
        if (device.hip_index < 0 || windows_pci_address_without_domain(device.pci_bus_id) != wanted) {
            continue;
        }
        if (index >= 0) {
            throw std::invalid_argument("Selected AMD GPU " + selection +
                                        " matches more than one ROCm device");
        }
        index = device.hip_index;
    }
    if (index < 0) {
        throw std::invalid_argument("Selected AMD GPU " + selection +
                                    " is not visible to this llama.cpp ROCm runtime");
    }
    return "ROCm" + std::to_string(index);
}

// A container given all of /dev/kfd needs this index to run on the GPU it was sized
// for. Empty when no GPU satisfies `runs_on`.
inline std::string hip_visible_device(const std::filesystem::path& kfd_nodes_dir,
                                      const std::function<bool(const std::string& arch)>& runs_on) {
    for (const auto& gpu : kfd_gpu_nodes(kfd_nodes_dir)) {
        if (runs_on(gfx_target_version_to_arch(gpu.gfx_target_version))) {
            return std::to_string(gpu.hip_index);
        }
    }
    return "";
}

// The properties file of the first GPU node of `arch`, or "" when none is present.
inline std::string kfd_gpu_properties(const std::filesystem::path& kfd_nodes_dir,
                                      const std::string& arch) {
    namespace fs = std::filesystem;

    if (arch.empty()) {
        return "";
    }
    std::error_code ec;
    for (fs::directory_iterator it(kfd_nodes_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        std::ifstream props(it->path() / "properties");
        const std::string text((std::istreambuf_iterator<char>(props)),
                               std::istreambuf_iterator<char>());
        std::istringstream lines(text);
        std::string key;
        std::string value;
        while (lines >> key >> value) {
            if (key == "gfx_target_version") {
                if (gfx_target_version_to_arch(value) == arch) {
                    return text;
                }
                break;
            }
        }
    }
    return "";
}

// Outcome of opening one /dev/accel node: `open_errno` is 0 when it opened, and `cols`
// is the AIE column count the driver reported (0 when unknown).
struct NpuOpenResult {
    int open_errno = 0;
    uint32_t cols = 0;
};

// `access_denied` is set only when no node yielded a compatible NPU and at least one
// amdxdna node failed to open with EACCES or EPERM.
struct NpuDetection {
    std::string family;
    bool access_denied = false;
    int access_errno = 0;
    std::string denied_device;
    std::vector<std::string> missing_devices;
};

inline bool pci_has_xdna2_npu(const std::filesystem::path& pci_devices_dir) {
    namespace fs = std::filesystem;

    if (!fs::exists(pci_devices_dir) || !fs::is_directory(pci_devices_dir)) {
        return false;
    }
    auto read_sysfs = [](const fs::path& p) {
        std::ifstream is(p);
        std::string s;
        is >> s;
        return s;
    };
    for (const auto& pci_entry : fs::directory_iterator(pci_devices_dir)) {
        if (!pci_entry.is_directory()) continue;

        const fs::path class_path = pci_entry.path() / "class";
        const fs::path vendor_path = pci_entry.path() / "vendor";
        const fs::path device_path = pci_entry.path() / "device";
        const fs::path revision_path = pci_entry.path() / "revision";
        if (!fs::exists(class_path) || !fs::exists(vendor_path) || !fs::exists(device_path) ||
            !fs::exists(revision_path)) {
            continue;
        }
        if (read_sysfs(class_path) != "0x118000" || read_sysfs(vendor_path) != "0x1022") {
            continue;
        }
        const std::string revision = read_sysfs(revision_path);
        if (read_sysfs(device_path) == "0x17f0" &&
            (revision == "0x10" || revision == "0x11" || revision == "0x20")) {
            return true;
        }
    }
    return false;
}

// Walks the amdxdna nodes under `accel_sysfs_dir`, opening each matching node in
// `dev_accel_dir` through `open_node`. A node that opens and reports 8 columns, or
// one that opens on a machine whose PCI IDs identify an XDNA2 NPU, is XDNA2.
inline NpuDetection detect_npu_arch_linux(
    const std::filesystem::path& accel_sysfs_dir,
    const std::filesystem::path& dev_accel_dir,
    const std::filesystem::path& pci_devices_dir,
    const std::function<NpuOpenResult(const std::filesystem::path& device)>& open_node) {
    namespace fs = std::filesystem;

    NpuDetection result;
    if (!fs::exists(accel_sysfs_dir) || !fs::is_directory(accel_sysfs_dir)) {
        return result;
    }

    for (const auto& entry : fs::directory_iterator(accel_sysfs_dir)) {
        if (!entry.is_directory() && !entry.is_symlink()) {
            continue;
        }
        const fs::path driver_link = entry.path() / "device" / "driver";
        if (!fs::exists(driver_link) || fs::read_symlink(driver_link).filename() != "amdxdna") {
            continue;
        }

        const fs::path accel_dev = dev_accel_dir / entry.path().filename();
        if (!fs::exists(accel_dev)) {
            result.missing_devices.push_back(accel_dev.string());
            continue;
        }

        const NpuOpenResult opened = open_node(accel_dev);
        if (opened.open_errno != 0) {
            if ((opened.open_errno == EACCES || opened.open_errno == EPERM) && !result.access_denied) {
                result.access_denied = true;
                result.access_errno = opened.open_errno;
                result.denied_device = accel_dev.string();
            }
            continue;
        }
        if (opened.cols == 8 || pci_has_xdna2_npu(pci_devices_dir)) {
            NpuDetection found;
            found.family = "XDNA2";
            return found;
        }
    }
    return result;
}

}  // namespace lemon::system_info_detail
