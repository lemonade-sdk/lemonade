#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>

namespace lemon::backends::gufo {

// gufo fixes n_prompt_tokens at admission and does not grow it while tokens
// generate, unlike llama.cpp's live context. The monitor derives KV-cache
// utilization from the slot cache count, so annotate each session with its
// real occupancy: prompt tokens plus tokens decoded so far. Sessions without
// an integer n_prompt_tokens are left untouched.
inline void add_cache_token_counts(nlohmann::json& slots) {
    for (auto& slot : slots) {
        if (!slot.is_object()) continue;
        const auto prompt = slot.find("n_prompt_tokens");
        if (prompt == slot.end() || !prompt->is_number_integer()) continue;
        std::int64_t cache_tokens = prompt->get<std::int64_t>();
        const auto next = slot.find("next_token");
        if (next != slot.end() && next->is_array() && !next->empty() && (*next)[0].is_object()) {
            const auto decoded = (*next)[0].find("n_decoded");
            if (decoded != (*next)[0].end() && decoded->is_number_integer()) {
                cache_tokens += decoded->get<std::int64_t>();
            }
        }
        slot["n_cache_tokens"] = cache_tokens;
    }
}

}  // namespace lemon::backends::gufo