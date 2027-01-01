#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>

namespace lemon::backends::gufo {
namespace {

bool read_count(const nlohmann::json& object, const char* key, std::int64_t& out) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return false;
    out = it->get<std::int64_t>();
    return out >= 0;
}

bool add_count(std::int64_t& total, std::int64_t value) {
    if (value > std::numeric_limits<std::int64_t>::max() - total) return false;
    total += value;
    return true;
}

}  // namespace

// Gufo fixes n_prompt_tokens at admission and does not grow it while tokens
// generate. During prefill, cached + processed is the occupancy so far; once
// prefill completes it equals the whole prompt. Add decoded tokens for the
// current KV context. Legacy slots without cache/processed fields fall back
// to prompt + decoded.
inline void add_cache_token_counts(nlohmann::json& slots) {
    for (auto& slot : slots) {
        if (!slot.is_object()) continue;

        std::int64_t prompt = 0;
        if (!read_count(slot, "n_prompt_tokens", prompt)) continue;

        std::int64_t cached = 0;
        std::int64_t processed = 0;
        const bool has_cached = read_count(slot, "n_prompt_tokens_cache", cached);
        const bool has_processed = read_count(slot, "n_prompt_tokens_processed", processed);
        std::int64_t cache_tokens = prompt;
        if (has_cached && has_processed) {
            cache_tokens = cached;
            if (!add_count(cache_tokens, processed)) continue;
        }

        const auto next = slot.find("next_token");
        if (next != slot.end() && next->is_array() && !next->empty() && (*next)[0].is_object()) {
            std::int64_t decoded = 0;
            if (read_count((*next)[0], "n_decoded", decoded) && !add_count(cache_tokens, decoded)) {
                continue;
            }
        }
        slot["n_cache_tokens"] = cache_tokens;
    }
}

}  // namespace lemon::backends::gufo
