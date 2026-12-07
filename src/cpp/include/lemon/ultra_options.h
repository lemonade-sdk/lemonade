#pragma once

#include <nlohmann/json.hpp>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace lemon::ultra {

inline int worker_count(const nlohmann::json& value) {
    if (value.is_null()) return 0;
    if (!value.is_number_integer() || value < 0 || value > 3) {
        throw std::invalid_argument("ultra_subagents must be an integer from 0 to 3");
    }
    return value.get<int>();
}

inline int total_llama_context(int per_slot, int workers) {
    if (workers == 0) return per_slot;
    if (per_slot <= 0 || per_slot > std::numeric_limits<int>::max() / (workers + 1)) {
        throw std::invalid_argument("Ultra requires a positive, representable per-slot context size");
    }
    return per_slot * (workers + 1);
}

// The existing auto-tuner budgets total KV storage. Never multiply its result
// by the number of slots. Fixed contexts, on the other hand, are per-slot.
inline std::int64_t per_slot_auto_context(std::int64_t total, int workers) {
    if (total <= 0 || workers == 0) return total;
    const auto per_slot = total / (workers + 1);
    // Keep the normal slider's granularity, never round the budget upwards.
    const auto aligned = (per_slot / 512) * 512;
    if (aligned < 512) throw std::invalid_argument("Insufficient auto-context budget for Ultra slots; choose fewer subagents or a fixed context");
    return aligned;
}

} // namespace lemon::ultra
