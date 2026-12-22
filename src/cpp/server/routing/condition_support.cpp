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

} // namespace routing_internal

NamedLeafFactories make_deterministic_leaf_factories() {
    NamedLeafFactories factories;
    add_keywords_factories(factories);
    add_regex_factories(factories);
    add_chars_factories(factories);
    add_turns_factories(factories);
    add_request_features_factories(factories);
    add_metadata_factories(factories);
    return factories;
}

} // namespace lemon
