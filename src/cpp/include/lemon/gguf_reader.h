#pragma once

/// GGUF binary format reader and metadata extraction.
///
/// Provides a single-pass reader over the GGUF KV-header that extracts
/// architecture name, context length, block count, embedding dimension,
/// attention head / key dimensions, and capability hints (vision, tool-calling,
/// MTP).  All helpers are static — no stateful reader class is needed because
/// the header is read sequentially in one shot.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <lemon/gguf_capabilities.h>
#include <lemon/models/model_info.h>
#include <lemon/utils/path_utils.h>

namespace lemon {

// BERT encoders may omit KV-head dimensions in GGUF. Estimate full-width
// F16 K/V storage from the hidden width and transformer layer count.
inline double estimate_bert_encoder_kv_bytes_per_token(const GgufMetadata& gguf,
                                                        bool encoder_model) {
    if (!encoder_model || gguf.architecture.find("bert") == std::string::npos ||
        gguf.block_count <= 0 || gguf.embedding_length <= 0) {
        return 0.0;
    }
    return static_cast<double>(gguf.block_count) *
           static_cast<double>(gguf.embedding_length) * 4.0;
}

// ── Low-level binary readers ──────────────────────────────────────────

template <typename T>
static bool read_gguf_le(std::istream& in, T& value) {
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
    return static_cast<bool>(in);
}

static bool read_gguf_string(std::istream& in, std::string& value) {
    uint64_t len = 0;
    if (!read_gguf_le(in, len)) return false;
    if (len > 1024 * 1024) return false;
    value.assign(static_cast<size_t>(len), '\0');
    if (len == 0) return true;
    in.read(&value[0], static_cast<std::streamsize>(len));
    return static_cast<bool>(in);
}

static bool skip_gguf_bytes(std::istream& in, uint64_t bytes) {
    if (bytes > INT64_MAX) return false;
    in.seekg(static_cast<std::streamoff>(bytes), std::ios::cur);
    return static_cast<bool>(in);
}

static uint64_t gguf_scalar_size(uint32_t type) {
    switch (type) {
        case 0:  // UINT8
        case 1:  // INT8
        case 7:  // BOOL
            return 1;
        case 2:  // UINT16
        case 3:  // INT16
            return 2;
        case 4:  // UINT32
        case 5:  // INT32
        case 6:  // FLOAT32
            return 4;
        case 10: // UINT64
        case 11: // INT64
        case 12: // FLOAT64
            return 8;
        default:
            return 0;
    }
}

// Forward declaration (mutual recursion with integer reader)
static bool skip_gguf_value(std::istream& in, uint32_t type);

static bool read_gguf_integer_value(std::istream& in, uint32_t type, int64_t& value) {
    switch (type) {
        case 0: { uint8_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 1: { int8_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 2: { uint16_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 3: { int16_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 4: { uint32_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 5: { int32_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        case 10: {
            uint64_t v = 0;
            if (!read_gguf_le(in, v)) return false;
            if (v > INT64_MAX) return false;
            value = static_cast<int64_t>(v);
            return true;
        }
        case 11: { int64_t v = 0; if (!read_gguf_le(in, v)) return false; value = v; return true; }
        default:
            return skip_gguf_value(in, type) && false;
    }
}

// Advance past a string without building it. Same length limit as
// read_gguf_string, so an oversized entry fails the read either way.
static bool skip_gguf_string(std::istream& in) {
    uint64_t len = 0;
    if (!read_gguf_le(in, len)) return false;
    if (len > 1024 * 1024) return false;
    if (len == 0) return true;
    in.ignore(static_cast<std::streamsize>(len));
    return static_cast<bool>(in);
}

static bool skip_gguf_string_array(std::istream& in, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        if (!skip_gguf_string(in)) return false;
    }
    return true;
}

static bool skip_gguf_value(std::istream& in, uint32_t type) {
    if (type == 8) {  // STRING
        return skip_gguf_string(in);
    }

    if (type == 9) {  // ARRAY
        uint32_t elem_type = 0;
        uint64_t count = 0;
        if (!read_gguf_le(in, elem_type) || !read_gguf_le(in, count)) return false;

        if (elem_type == 8) {
            return skip_gguf_string_array(in, count);
        }

        if (elem_type == 9) return false;
        uint64_t elem_size = gguf_scalar_size(elem_type);
        if (elem_size == 0) return false;
        if (count > INT64_MAX / elem_size) return false;
        return skip_gguf_bytes(in, count * elem_size);
    }

    uint64_t size = gguf_scalar_size(type);
    return size > 0 && skip_gguf_bytes(in, size);
}

// ── Helpers used by the metadata reader ───────────────────────────────

namespace gguf_reader_detail {

inline std::string to_lower(const std::string& str) {
    std::string result = str;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

inline bool ends_with_ignore_case(const std::string& str, const std::string& suffix) {
    if (suffix.length() > str.length()) return false;
    return to_lower(str.substr(str.length() - suffix.length())) == to_lower(suffix);
}

inline bool starts_with_ignore_case(const std::string& str, const std::string& prefix) {
    if (prefix.length() > str.length()) return false;
    return to_lower(str.substr(0, prefix.length())) == to_lower(prefix);
}

inline bool contains_ignore_case(const std::string& str, const std::string& substr) {
    return to_lower(str).find(to_lower(substr)) != std::string::npos;
}

inline bool has_gguf_magic(const std::string& path) {
    std::ifstream in(utils::path_from_utf8(path), std::ios::binary);
    if (!in.is_open()) return false;
    char magic[4] = {};
    in.read(magic, sizeof(magic));
    return in.gcount() == static_cast<std::streamsize>(sizeof(magic)) &&
           std::memcmp(magic, "GGUF", 4) == 0;
}

} // namespace gguf_reader_detail

// ── Public API ────────────────────────────────────────────────────────

/// Read GGUF metadata from a file in a single pass over the KV header.
///
/// Returns true on success (out is populated).  Returns false if the file
/// cannot be opened or does not have a valid GGUF header.
/// An optional visitor sees only default chat templates, without retaining
/// their contents in every ModelInfo. Discard its results on parse failure.
inline bool parse_gguf_metadata(GgufMetadata& out, const std::string& path,
                                const std::function<void(const std::string&)>& visit_template = {}) {
    std::ifstream in(lemon::utils::path_from_utf8(path), std::ios::binary);
    if (!in) return false;

    char magic[4] = {};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, "GGUF", 4) != 0) return false;

    uint32_t version = 0;
    uint64_t tensor_count = 0;
    uint64_t kv_count = 0;
    if (!read_gguf_le(in, version) || !read_gguf_le(in, tensor_count) || !read_gguf_le(in, kv_count)) {
        return false;
    }
    (void)version;
    (void)tensor_count;

    int64_t pending_context_length = 0;

    // SystemOne keys can come before general.architecture, so each is matched by
    // suffix, kept per prefix, and used only if that prefix is the architecture.
    std::map<std::string, bool> causal_by_arch;
    std::map<std::string, std::string> decision_type_by_arch;
    std::map<std::string, int64_t> max_head_by_arch;

    for (uint64_t i = 0; i < kv_count; ++i) {
        std::string key;
        uint32_t type = 0;
        if (!read_gguf_string(in, key) || !read_gguf_le(in, type)) return false;

        if (key == "general.architecture" && type == 8) {
            if (!read_gguf_string(in, out.architecture)) return false;
            if (pending_context_length > 0) {
                out.context_length = pending_context_length;
            }
            continue;
        }

        auto arch_before = [&key](const std::string& suffix) {
            if (key.size() <= suffix.size() ||
                key.compare(key.size() - suffix.size(), suffix.size(), suffix) != 0) {
                return std::string();
            }
            return key.substr(0, key.size() - suffix.size());
        };
        if (type == 7) {
            std::string arch = arch_before(".attention.causal");
            if (!arch.empty()) {
                uint8_t value = 1;
                if (!read_gguf_le(in, value)) return false;
                causal_by_arch[std::move(arch)] = value != 0;
                continue;
            }
        }
        if (type == 8) {
            std::string arch = arch_before(".decision.type");
            if (!arch.empty()) {
                std::string value;
                if (!read_gguf_string(in, value)) return false;
                decision_type_by_arch[std::move(arch)] = std::move(value);
                continue;
            }
        }
        {
            std::string arch = arch_before(".decision.max_head_tokens");
            if (!arch.empty()) {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value)) {
                    max_head_by_arch[std::move(arch)] = value;
                } else if (!in) {
                    return false;
                }
                continue;
            }
        }

        // Context length
        const bool context_key = !out.architecture.empty()
                                 && key == out.architecture + ".context_length";
        const bool possible_context_key =
            out.architecture.empty() && key.size() > std::strlen(".context_length")
            && gguf_reader_detail::ends_with_ignore_case(key, ".context_length");
        if (context_key || possible_context_key) {
            int64_t value = 0;
            if (read_gguf_integer_value(in, type, value) && value > 0) {
                if (context_key) {
                    out.context_length = value;
                } else {
                    pending_context_length = value;
                }
            }
            continue;
        }

        // Architecture fields for KV cache estimation
        if (!out.architecture.empty()) {
            if (key == out.architecture + ".block_count") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.block_count = value;
                continue;
            }
            if (key == out.architecture + ".embedding_length") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.embedding_length = value;
                continue;
            }
            if (key == out.architecture + ".attention.head_count_kv") {
                if (type == 9) {
                    // Array of integers: one entry per block — store raw values
                    uint32_t elem_type = 0;
                    uint64_t count = 0;
                    // GGUF is untrusted input: do not allocate an arbitrary
                    // number of layer entries from a malformed metadata count.
                    if (!read_gguf_le(in, elem_type) || !read_gguf_le(in, count) ||
                        count > 8192) return false;
                    out.head_count_kv_per_layer.resize(static_cast<size_t>(count));
                    for (uint64_t j = 0; j < count; ++j) {
                        int64_t v = 0;
                        if (!read_gguf_integer_value(in, elem_type, v)) {
                            if (!in) return false;
                            out.bounded_swa_metadata_valid = false;
                        } else if (v < 0 || v > INT32_MAX) {
                            // Invalid for a cache model, but keep loading
                            // the GGUF with conservative KV estimation.
                            out.bounded_swa_metadata_valid = false;
                        } else {
                            // Zero heads are valid on non-attention layers.
                            out.head_count_kv_per_layer[j] = v;
                        }
                    }
                } else {
                    // Scalar: per-block count, stored transiently for later
                    int64_t value = 0;
                    if (read_gguf_integer_value(in, type, value) && value > 0)
                        out.head_count_kv_scalar = value;
                }
                continue;
            }
            if (key == out.architecture + ".attention.sliding_window") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.sliding_window = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.head_count") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.head_count = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.shared_kv_layers") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value >= 0)
                    out.shared_kv_layers = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.key_length") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.key_length = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.value_length") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.value_length = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.key_length_swa") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.key_length_swa = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".attention.value_length_swa") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.value_length_swa = value;
                else
                    out.bounded_swa_metadata_valid = false;
                continue;
            }
            if (key == out.architecture + ".full_attention_interval") {
                int64_t value = 0;
                if (read_gguf_integer_value(in, type, value) && value > 0)
                    out.full_attention_interval = value;
                continue;
            }
        }

        if (key.size() > std::strlen(".sliding_window_pattern") &&
            gguf_reader_detail::ends_with_ignore_case(key, ".sliding_window_pattern")) {
            if (out.sliding_window_pattern_present) {
                // Duplicate definitions are contradictory, even if both parse.
                out.sliding_window_pattern_valid = false;
            }
            out.sliding_window_pattern_present = true;
            if (type != 9) {
                int64_t period = -1;
                if (read_gguf_integer_value(in, type, period) && period >= 0 &&
                    period <= INT32_MAX) {
                    out.sliding_window_pattern_scalar_present = true;
                    out.sliding_window_pattern_period = period;
                } else {
                    out.sliding_window_pattern_valid = false;
                }
                continue;
            }
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_gguf_le(in, elem_type) || !read_gguf_le(in, count) || count > 8192)
                return false;
            const bool numeric = elem_type == 7 || elem_type == 0 || elem_type == 1 ||
                elem_type == 2 || elem_type == 3 || elem_type == 4 || elem_type == 5 ||
                elem_type == 10 || elem_type == 11;
            if (!numeric) {
                out.sliding_window_pattern_valid = false;
                if (elem_type == 8) {
                    if (!skip_gguf_string_array(in, count)) return false;
                } else if (gguf_scalar_size(elem_type) > 0) {
                    if (!skip_gguf_bytes(in, count * gguf_scalar_size(elem_type))) return false;
                } else return false;
                continue;
            }
            out.sliding_window_pattern.reserve(static_cast<size_t>(count));
            for (uint64_t j = 0; j < count; ++j) {
                int64_t v = -1;
                if (elem_type == 7) {
                    uint8_t raw = 0;
                    if (!read_gguf_le(in, raw)) return false;
                    v = raw;
                } else if (!read_gguf_integer_value(in, elem_type, v)) return false;
                if (v != 0 && v != 1) out.sliding_window_pattern_valid = false;
                out.sliding_window_pattern.push_back(v == 1);
            }
            continue;
        }

        // Capability detection (vision, tool-calling, MTP).  Only the keys
        // named by the two predicates below can carry a hint (see
        // inspect_gguf_string), so other strings are skipped rather than read:
        // a tokenizer vocabulary is a string array of hundreds of thousands of
        // entries, and lowercasing each one cost more than the rest of the
        // header combined.
        const bool carries_hint = is_stable_vision_key(key) || is_chat_template_key(key);
        const auto inspect_string = [&](const std::string& value) {
            inspect_gguf_string(key, value, out.caps);
            if (visit_template && gguf_reader_detail::to_lower(key) == "tokenizer.chat_template") {
                visit_template(value);
            }
        };
        if (type == 4) {
            uint32_t val = 0;
            if (read_gguf_le(in, val)) {
                if (gguf_reader_detail::contains_ignore_case(key, "nextn_predict_layers") && val > 0)
                    out.caps.mtp = true;
            }
        } else if (type == 8) {
            if (carries_hint) {
                std::string value;
                if (read_gguf_string(in, value)) {
                    inspect_string(value);
                }
            } else if (!skip_gguf_string(in)) {
                return false;
            }
        } else if (type == 9) {
            // Array — check string elements for capability hints
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (read_gguf_le(in, elem_type) && read_gguf_le(in, count)) {
                if (elem_type == 8) {
                    if (!carries_hint) {
                        if (!skip_gguf_string_array(in, count)) return false;
                    } else {
                        for (uint64_t j = 0; j < count; ++j) {
                            std::string value;
                            if (!read_gguf_string(in, value)) return false;
                            inspect_string(value);
                        }
                    }
                } else if (elem_type != 9) {
                    uint64_t elem_size = gguf_scalar_size(elem_type);
                    if (elem_size == 0) return false;
                    if (!skip_gguf_bytes(in, count * elem_size)) return false;
                } else {
                    return false;
                }
            } else {
                return false;
            }
        } else {
            if (!skip_gguf_value(in, type)) return false;
        }
    }

    if (out.context_length == 0 && pending_context_length > 0) {
        out.context_length = pending_context_length;
    }
    if (const auto it = causal_by_arch.find(out.architecture); it != causal_by_arch.end()) {
        out.causal_attention = it->second;
    }
    if (const auto it = decision_type_by_arch.find(out.architecture);
        it != decision_type_by_arch.end()) {
        out.decision_type = it->second;
    }
    if (const auto it = max_head_by_arch.find(out.architecture);
        it != max_head_by_arch.end() && it->second > 0) {
        out.decision_max_head_tokens = it->second;
    }

    // ── Derive scalar convenience fields from raw arrays ──────────────
    // head_count_kv: total KV heads across all blocks
    if (!out.head_count_kv_per_layer.empty()) {
        for (int64_t v : out.head_count_kv_per_layer)
            out.head_count_kv += v;
    } else if (out.head_count_kv_scalar > 0 && out.block_count > 0) {
        // Do not multiply into overflow or reserve an unbounded block array.
        if (out.block_count > 8192 ||
            out.head_count_kv_scalar > INT64_MAX / out.block_count) return false;
        out.head_count_kv = out.head_count_kv_scalar * out.block_count;
        // Also populate the per-layer array for uniform scalar case
        out.head_count_kv_per_layer.assign(static_cast<size_t>(out.block_count),
                                           out.head_count_kv_scalar);
    }

    // swa_layer_count: number of layers with sliding-window attention
    if (!out.sliding_window_pattern.empty()) {
        for (bool v : out.sliding_window_pattern)
            if (v) out.swa_layer_count++;
    }

    return true;
}

// Never expose partially parsed GGUF metadata to callers that ignore failure.
inline bool read_gguf_metadata(GgufMetadata& out, const std::string& path) {
    GgufMetadata parsed;
    if (!parse_gguf_metadata(parsed, path)) return false;
    out = std::move(parsed);
    return true;
}

enum class GgufArchitectureStatus { Found, Missing, Unreadable };

inline GgufArchitectureStatus read_gguf_architecture(const std::string& path,
                                                     std::string& architecture) {
    constexpr uint64_t max_scan_bytes = 32 * 1024 * 1024;
    constexpr uint64_t max_architecture_length = 128;
    constexpr char architecture_key[] = "general.architecture";
    constexpr uint64_t architecture_key_length = sizeof(architecture_key) - 1;

    std::ifstream in(lemon::utils::path_from_utf8(path), std::ios::binary);
    char magic[4] = {};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, "GGUF", 4) != 0) return GgufArchitectureStatus::Unreadable;

    uint32_t version = 0;
    uint64_t tensor_count = 0;
    uint64_t kv_count = 0;
    if (!read_gguf_le(in, version) || !read_gguf_le(in, tensor_count) ||
        !read_gguf_le(in, kv_count)) {
        return GgufArchitectureStatus::Unreadable;
    }

    uint64_t budget = max_scan_bytes;
    const auto read_length = [&](uint64_t& length) {
        if (budget < sizeof(length) || !read_gguf_le(in, length)) return false;
        budget -= sizeof(length);
        if (length > budget) return false;
        budget -= length;
        return true;
    };
    const auto skip_string = [&]() {
        uint64_t length = 0;
        if (!read_length(length)) return false;
        in.ignore(static_cast<std::streamsize>(length));
        return static_cast<bool>(in);
    };

    for (uint64_t i = 0; i < kv_count; ++i) {
        uint64_t key_length = 0;
        if (!read_length(key_length)) return GgufArchitectureStatus::Unreadable;
        bool is_architecture = false;
        if (key_length == architecture_key_length) {
            char key[architecture_key_length] = {};
            in.read(key, sizeof(key));
            is_architecture = std::memcmp(key, architecture_key, sizeof(key)) == 0;
        } else {
            in.ignore(static_cast<std::streamsize>(key_length));
        }
        uint32_t type = 0;
        if (!read_gguf_le(in, type)) return GgufArchitectureStatus::Unreadable;

        if (is_architecture) {
            if (type != 8) return GgufArchitectureStatus::Missing;
            uint64_t length = 0;
            if (!read_length(length) || length > max_architecture_length) {
                return GgufArchitectureStatus::Unreadable;
            }
            char value[max_architecture_length] = {};
            in.read(value, static_cast<std::streamsize>(length));
            if (!in) return GgufArchitectureStatus::Unreadable;
            architecture.assign(value, static_cast<size_t>(length));
            return architecture.empty() ? GgufArchitectureStatus::Missing
                                        : GgufArchitectureStatus::Found;
        }

        bool skipped = false;
        if (type == 8) {
            skipped = skip_string();
        } else if (type == 9) {
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_gguf_le(in, elem_type) || !read_gguf_le(in, count)) {
                return GgufArchitectureStatus::Unreadable;
            }
            if (elem_type == 8) {
                skipped = true;
                for (uint64_t j = 0; skipped && j < count; ++j) skipped = skip_string();
            } else {
                const uint64_t elem_size = gguf_scalar_size(elem_type);
                skipped = elem_size > 0 && count <= INT64_MAX / elem_size &&
                          skip_gguf_bytes(in, count * elem_size);
            }
        } else {
            skipped = skip_gguf_value(in, type);
        }
        if (!skipped) return GgufArchitectureStatus::Unreadable;
    }

    const std::streamoff header_end = in.tellg();
    in.seekg(0, std::ios::end);
    if (header_end < 0 || !in || in.tellg() < header_end) return GgufArchitectureStatus::Unreadable;
    return GgufArchitectureStatus::Missing;
}

/// Compute KV cache bytes-per-token using raw per-layer arrays from GGUF.
///
/// When head_count_kv_per_layer and sliding_window_pattern are populated,
/// this gives a precise weighted sum that accounts for per-layer head-count
/// variation combined with SWA-reduced key lengths.  When only scalar
/// metadata is available, falls back to the proportional approximation.
///
/// @param gguf       GGUF metadata with raw arrays populated
/// @param[out] scale_out  Output scaling factor (for logging). Set to 1.0 if
///                        no architecture-specific scaling applies. May be null.
/// @return Bytes per token for KV cache, or 0 if metadata is insufficient.
inline double compute_weighted_kv_cache_bytes_per_token(const GgufMetadata& gguf,
                                                        double* scale_out = nullptr) {
    int64_t block_count = gguf.block_count;
    int64_t key_length = gguf.key_length;
    int64_t key_length_swa = gguf.key_length_swa;

    if (block_count <= 0 || key_length <= 0)
        return 0.0;

    // Hybrid SSM-attention: only 1 every N layers grows KV cache;
    // the rest use SSM recurrent state (constant memory regardless of context).
    // Full-attention layers at indices 0, interval, 2*interval, …
    // Exact count: floor((block_count - 1) / interval) + 1
    if (gguf.full_attention_interval > 1) {
        int64_t full_attn_layers = (block_count - 1) / gguf.full_attention_interval + 1;
        double factor = static_cast<double>(full_attn_layers)
                      / static_cast<double>(block_count);
        if (scale_out) *scale_out = factor;
        int64_t total_heads = gguf.head_count_kv;
        if (total_heads <= 0)
            return 0.0;
        return static_cast<double>(total_heads)
             * static_cast<double>(key_length)
             * 2.0  // F16
             * 2.0  // K+V
             * factor;
    }

    // ── SWA or standard MHA/GQA ──────────────────────────────────────
    bool has_swa = (key_length_swa > 0 && key_length_swa < key_length);

    if (has_swa && !gguf.head_count_kv_per_layer.empty() && !gguf.sliding_window_pattern.empty()
        && gguf.head_count_kv_per_layer.size() == gguf.sliding_window_pattern.size()) {
        // Precise per-layer weighted sum using raw arrays.
        // Each layer contributes: heads[layer] × key_len[layer] × 2[F16] × 2[K+V]
        // where key_len[layer] = key_length_swa if SWA, key_length otherwise.
        size_t n = gguf.head_count_kv_per_layer.size();
        double weighted_sum = 0.0;
        double unweighted_sum = 0.0;

        for (size_t i = 0; i < n; ++i) {
            int64_t heads = gguf.head_count_kv_per_layer[i];
            if (heads <= 0) continue;
            double kl = gguf.sliding_window_pattern[i] ? key_length_swa : key_length;
            weighted_sum += static_cast<double>(heads) * kl;
            unweighted_sum += static_cast<double>(heads) * key_length;
        }

        if (weighted_sum > 0 && scale_out) {
            *scale_out = (unweighted_sum > 0) ? weighted_sum / unweighted_sum : 1.0;
        }

        return weighted_sum * 2.0 * 2.0;
    }

    // Scalar/uniform case: use proportional approximation.
    // This also covers the non-SWA standard MHA/GQA path.
    int64_t total_heads = gguf.head_count_kv;
    if (total_heads <= 0)
        return 0.0;

    double factor = 1.0;
    if (has_swa && gguf.swa_layer_count > 0) {
        double swa_ratio = static_cast<double>(gguf.swa_layer_count)
                         / static_cast<double>(block_count);
        double dim_ratio = static_cast<double>(key_length_swa)
                         / static_cast<double>(key_length);
        factor = 1.0 - swa_ratio + swa_ratio * dim_ratio;
        factor = (std::max)(0.1, factor);
    }

    if (scale_out) *scale_out = factor;

    return static_cast<double>(total_heads)
         * static_cast<double>(key_length)
         * 2.0  // F16
         * 2.0  // K+V
         * factor;
}

} // namespace lemon
