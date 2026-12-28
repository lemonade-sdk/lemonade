#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

namespace lemon::hip_probe_detail {

namespace detail {

inline bool is_hip_runtime_name(const std::string& name) {
    const auto lower = [](std::string value) {
        std::transform(value.begin(), value.end(), value.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return value;
    };
    const std::string lowered = lower(name);
    if (lowered.rfind("amdhip", 0) != 0 || lowered.size() <= 10 ||
        lowered.compare(lowered.size() - 4, 4, ".dll") != 0) {
        return false;
    }
    return std::all_of(lowered.begin() + 6, lowered.end() - 4, [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_';
    });
}

inline std::optional<std::uint16_t> read_u16(const std::vector<std::uint8_t>& data,
                                             std::size_t offset) {
    if (offset > data.size() || data.size() - offset < 2) return std::nullopt;
    return static_cast<std::uint16_t>(data[offset] | (data[offset + 1] << 8));
}

inline std::optional<std::uint32_t> read_u32(const std::vector<std::uint8_t>& data,
                                             std::size_t offset) {
    if (offset > data.size() || data.size() - offset < 4) return std::nullopt;
    return static_cast<std::uint32_t>(data[offset]) |
           (static_cast<std::uint32_t>(data[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(data[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(data[offset + 3]) << 24);
}

struct PeSection {
    std::uint32_t virtual_address = 0;
    std::uint32_t virtual_size = 0;
    std::uint32_t raw_pointer = 0;
    std::uint32_t raw_size = 0;
};

inline std::optional<std::size_t> rva_to_offset(const std::vector<PeSection>& sections,
                                                std::uint32_t rva, std::size_t size) {
    for (const auto& section : sections) {
        const std::uint64_t span = std::max(section.virtual_size, section.raw_size);
        if (rva < section.virtual_address ||
            static_cast<std::uint64_t>(rva - section.virtual_address) + size > span) {
            continue;
        }
        const std::uint64_t offset =
            static_cast<std::uint64_t>(section.raw_pointer) + (rva - section.virtual_address);
        if (offset > static_cast<std::uint64_t>(SIZE_MAX)) return std::nullopt;
        return static_cast<std::size_t>(offset);
    }
    return std::nullopt;
}

inline std::optional<std::string> read_pe_string(const std::vector<std::uint8_t>& data,
                                                 const std::vector<PeSection>& sections,
                                                 std::uint32_t rva) {
    const auto offset = rva_to_offset(sections, rva, 1);
    if (!offset || *offset >= data.size()) return std::nullopt;
    std::string value;
    for (std::size_t i = *offset; i < data.size() && value.size() < 256; ++i) {
        if (data[i] == 0) return value;
        if (data[i] < 0x20 || data[i] > 0x7e) return std::nullopt;
        value += static_cast<char>(data[i]);
    }
    return std::nullopt;
}

}  // namespace detail

// The runtime filename the backend binary itself imports, if any. Probing a
// different version than the backend loads can report a different device
// order, so callers must fail rather than substitute another runtime.
inline std::optional<std::string> parse_pe_hip_runtime(const std::vector<std::uint8_t>& data) {
    using namespace detail;
    if (data.size() < 0x40 || data[0] != 'M' || data[1] != 'Z') return std::nullopt;
    const auto pe_offset32 = read_u32(data, 0x3c);
    if (!pe_offset32) return std::nullopt;
    const std::size_t pe_offset = *pe_offset32;
    if (pe_offset > data.size() || data.size() - pe_offset < 24 ||
        data[pe_offset] != 'P' || data[pe_offset + 1] != 'E' || data[pe_offset + 2] != 0 ||
        data[pe_offset + 3] != 0) {
        return std::nullopt;
    }
    const auto section_count = read_u16(data, pe_offset + 6);
    const auto optional_size = read_u16(data, pe_offset + 20);
    if (!section_count || !optional_size) return std::nullopt;
    const std::size_t optional_offset = pe_offset + 24;
    const auto magic = read_u16(data, optional_offset);
    if (!magic || (*magic != 0x10b && *magic != 0x20b)) return std::nullopt;
    const bool pe32_plus = *magic == 0x20b;
    const std::size_t directory_count_offset = optional_offset + (pe32_plus ? 108 : 92);
    const std::size_t directories_offset = optional_offset + (pe32_plus ? 112 : 96);
    const auto directory_count = read_u32(data, directory_count_offset);
    if (!directory_count) return std::nullopt;

    std::vector<PeSection> sections;
    const std::size_t sections_offset = optional_offset + *optional_size;
    for (std::uint16_t i = 0; i < *section_count; ++i) {
        const std::size_t offset = sections_offset + static_cast<std::size_t>(i) * 40;
        const auto virtual_size = read_u32(data, offset + 8);
        const auto virtual_address = read_u32(data, offset + 12);
        const auto raw_size = read_u32(data, offset + 16);
        const auto raw_pointer = read_u32(data, offset + 20);
        if (!virtual_size || !virtual_address || !raw_size || !raw_pointer) return std::nullopt;
        sections.push_back({*virtual_address, *virtual_size, *raw_pointer, *raw_size});
    }

    const auto directory_rva = [&](std::uint32_t index) -> std::uint32_t {
        if (index >= *directory_count) return 0;
        const auto rva = read_u32(data, directories_offset + static_cast<std::size_t>(index) * 8);
        return rva ? *rva : 0;
    };

    // Import descriptors are 20 bytes with the DLL name RVA at +12;
    // delay-load descriptors are 32 bytes with the name at +4 (an RVA when
    // attribute bit 0 is set, otherwise a VA needing the image base removed).
    const auto image_base32 = read_u32(data, optional_offset + (pe32_plus ? 24 : 28));
    for (const auto& [index, descriptor_size, name_offset, delay] :
         {std::tuple{1u, 20u, 12u, false}, std::tuple{13u, 32u, 4u, true}}) {
        const std::uint32_t table_rva = directory_rva(index);
        if (table_rva == 0) continue;
        for (std::uint32_t i = 0; i < 1024; ++i) {
            const std::uint64_t descriptor_rva =
                static_cast<std::uint64_t>(table_rva) + static_cast<std::uint64_t>(i) * descriptor_size;
            if (descriptor_rva > UINT32_MAX) break;
            const auto offset = rva_to_offset(sections, static_cast<std::uint32_t>(descriptor_rva),
                                              descriptor_size);
            if (!offset) break;
            bool all_zero = true;
            for (std::uint32_t j = 0; j < descriptor_size; ++j) {
                if (*offset + j < data.size() && data[*offset + j] != 0) all_zero = false;
            }
            if (all_zero) break;
            const auto name_value = read_u32(data, *offset + name_offset);
            if (!name_value || *name_value == 0) continue;
            std::uint32_t name_rva = *name_value;
            if (delay) {
                const auto attributes = read_u32(data, *offset);
                if (attributes && (*attributes & 1u) == 0) {
                    if (!image_base32 || name_rva < *image_base32) continue;
                    name_rva -= *image_base32;
                }
            }
            const auto name = read_pe_string(data, sections, name_rva);
            if (name && is_hip_runtime_name(*name)) return name;
        }
    }
    return std::nullopt;
}

inline std::optional<std::string> hip_runtime_name_for_backend(
        const std::filesystem::path& backend_dir) {
    namespace fs = std::filesystem;
    if (!backend_dir.is_absolute()) return std::nullopt;
    for (const char* binary : {"ggml-hip.dll", "llama-server.exe"}) {
        std::ifstream input(backend_dir / binary, std::ios::binary);
        if (!input) continue;
        const std::vector<std::uint8_t> data{std::istreambuf_iterator<char>(input),
                                             std::istreambuf_iterator<char>()};
        if (auto name = parse_pe_hip_runtime(data)) return name;
    }
    return std::nullopt;
}

// Match the backend's lookup priority, not this probe executable's directory.
// Return the first present candidate even if it is unusable: loading a
// different runtime would report a potentially different device order.
inline std::filesystem::path find_runtime_dll(
        const std::filesystem::path& backend_dir, const std::filesystem::path& system_dir,
        const std::filesystem::path::string_type& path_env, const std::string& filename) {
    namespace fs = std::filesystem;
    if (!detail::is_hip_runtime_name(filename)) return {};
    const auto candidate_in = [&](const fs::path& dir) -> fs::path {
        if (!dir.is_absolute()) return {};
        const auto candidate = dir / fs::path(filename);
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
