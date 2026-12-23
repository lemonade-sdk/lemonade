#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

namespace lemon {

using namespace routing_internal;

namespace routing_internal {

// ---------------------------------------------------------------------------
// Deterministic leaf conditions (#2380)
//
// Pure CPU, no model, no tokenizer. Each implements one frozen v1 op exactly as
// pinned in route_policy.schema.json. Config is validated when the condition is
// built (the factory throws std::invalid_argument on malformed leaves); evaluate()
// never throws, so the engine's fail-open contract holds.
// ---------------------------------------------------------------------------

void trace_leaf(EvalContext& ctx, const char* name, bool result) {
    if (ctx.want_trace) {
        ctx.trace.push_back(TraceEntry{name, std::nullopt, result});
    }
}

// Parsed JSON stores non-negative integers as unsigned, and one above LLONG_MAX
// would wrap negative as long long, so bounds are read as unsigned.
std::size_t non_negative_bound(const json& value, const char* op) {
    const bool non_negative = value.is_number_unsigned() ||
                              (value.is_number_integer() && value.get<long long>() >= 0);
    if (!non_negative) {
        throw std::invalid_argument(std::string(op) +
                                    " requires a non-negative integer");
    }
    return static_cast<std::size_t>(value.get<std::uint64_t>());
}

void validate_non_negative_integers(const json& leaf,
                                    std::initializer_list<const char*> keys,
                                    const std::string& path) {
    for (const char* op : keys) {
        if (leaf.contains(op)) {
            const json& bound = leaf.at(op);
            const bool non_negative = bound.is_number_unsigned() ||
                                      (bound.is_number_integer() && bound.get<long long>() >= 0);
            if (!non_negative) {
                throw std::invalid_argument(path + "." + op +
                                            " must be a non-negative integer");
            }
        }
    }
}

void validate_string_array(const json& value,
                           const std::string& path,
                           bool require_non_empty) {
    if (!value.is_array() || (require_non_empty && value.empty())) {
        throw std::invalid_argument(path + " must be a non-empty array");
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (!value[i].is_string() || value[i].get<std::string>().empty()) {
            throw std::invalid_argument(path_index(path, i) +
                                        " must be a non-empty string");
        }
    }
}

} // namespace routing_internal

} // namespace lemon
