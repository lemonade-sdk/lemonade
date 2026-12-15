#include "lemon/backends/sdcpp/sdcpp_checkpoint.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <optional>

#include <nlohmann/json.hpp>

#include "lemon/utils/path_utils.h"

namespace lemon {
namespace backends {
namespace sdcpp {

namespace {

constexpr std::uint64_t kMaxHeaderBytes = 256ull * 1024 * 1024;
constexpr std::uint64_t kMaxStringBytes = 64ull * 1024 * 1024;

bool read_u32(std::istream& in, std::uint32_t& value) {
    unsigned char bytes[4];
    if (!in.read(reinterpret_cast<char*>(bytes), 4)) return false;
    value = 0;
    for (int i = 3; i >= 0; --i) value = (value << 8) | bytes[i];
    return true;
}

bool read_u64(std::istream& in, std::uint64_t& value) {
    unsigned char bytes[8];
    if (!in.read(reinterpret_cast<char*>(bytes), 8)) return false;
    value = 0;
    for (int i = 7; i >= 0; --i) value = (value << 8) | bytes[i];
    return true;
}

bool skip(std::istream& in, std::uint64_t bytes) {
    in.seekg(static_cast<std::streamoff>(bytes), std::ios::cur);
    return static_cast<bool>(in);
}

bool read_gguf_string(std::istream& in, std::string& value) {
    std::uint64_t size = 0;
    if (!read_u64(in, size) || size > kMaxStringBytes) return false;
    value.assign(static_cast<size_t>(size), '\0');
    return size == 0 || static_cast<bool>(in.read(&value[0], static_cast<std::streamsize>(size)));
}

bool skip_gguf_value(std::istream& in, std::uint32_t type, int depth = 0) {
    switch (type) {
    case 0: case 1: case 7: return skip(in, 1);
    case 2: case 3: return skip(in, 2);
    case 4: case 5: case 6: return skip(in, 4);
    case 10: case 11: case 12: return skip(in, 8);
    case 8: {
        std::uint64_t size = 0;
        return read_u64(in, size) && skip(in, size);
    }
    case 9: {
        std::uint32_t element_type = 0;
        std::uint64_t count = 0;
        if (depth > 2 || !read_u32(in, element_type) || !read_u64(in, count)) return false;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!skip_gguf_value(in, element_type, depth + 1)) return false;
        }
        return true;
    }
    default: return false;
    }
}

std::optional<std::vector<std::string>> gguf_tensor_names(std::istream& in) {
    std::uint32_t version = 0;
    std::uint64_t tensors = 0;
    std::uint64_t entries = 0;
    if (!read_u32(in, version) || version < 2 || !read_u64(in, tensors) || !read_u64(in, entries)) {
        return std::nullopt;
    }
    for (std::uint64_t i = 0; i < entries; ++i) {
        std::string key;
        std::uint32_t type = 0;
        if (!read_gguf_string(in, key) || !read_u32(in, type) || !skip_gguf_value(in, type)) {
            return std::nullopt;
        }
    }
    std::vector<std::string> names;
    for (std::uint64_t i = 0; i < tensors; ++i) {
        std::string name;
        std::uint32_t dimensions = 0;
        if (!read_gguf_string(in, name) || !read_u32(in, dimensions) || dimensions > 8 ||
            !skip(in, 8ull * dimensions + 4 + 8)) {
            return std::nullopt;
        }
        names.push_back(std::move(name));
    }
    return names;
}

std::optional<std::vector<std::string>> safetensors_tensor_names(std::istream& in) {
    std::uint64_t size = 0;
    if (!read_u64(in, size) || size == 0 || size > kMaxHeaderBytes) return std::nullopt;
    std::string header(static_cast<size_t>(size), '\0');
    if (!in.read(&header[0], static_cast<std::streamsize>(size))) return std::nullopt;
    const auto parsed = nlohmann::json::parse(header, nullptr, false);
    if (!parsed.is_object()) return std::nullopt;
    std::vector<std::string> names;
    for (const auto& item : parsed.items()) {
        if (item.key() != "__metadata__") names.push_back(item.key());
    }
    return names;
}

bool any_prefixed(const std::vector<std::string>& names, std::initializer_list<const char*> prefixes) {
    return std::any_of(names.begin(), names.end(), [&prefixes](const std::string& name) {
        return std::any_of(prefixes.begin(), prefixes.end(),
                           [&name](const char* prefix) { return name.rfind(prefix, 0) == 0; });
    });
}

}  // namespace

std::vector<std::string> missing_companions(const std::string& checkpoint_path) {
    std::ifstream in(utils::path_from_utf8(checkpoint_path), std::ios::binary);
    if (!in) return {};
    char magic[4] = {};
    if (!in.read(magic, 4)) return {};
    std::optional<std::vector<std::string>> names;
    if (std::string(magic, 4) == "GGUF") {
        names = gguf_tensor_names(in);
    } else {
        in.seekg(0);
        names = safetensors_tensor_names(in);
    }
    if (!names || names->empty()) return {};

    std::vector<std::string> missing;
    if (!any_prefixed(*names, {"cond_stage_model.", "conditioner.", "text_encoders.",
                               "text_encoder.", "te."})) {
        missing.push_back("text_encoder");
    }
    if (!any_prefixed(*names, {"first_stage_model.", "vae."})) missing.push_back("vae");
    return missing;
}

}  // namespace sdcpp
}  // namespace backends
}  // namespace lemon
