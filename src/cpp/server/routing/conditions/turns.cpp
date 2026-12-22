#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <cstddef>

namespace lemon {

using namespace routing_internal;

namespace {

// min_turns / max_turns — inclusive bound on conversation depth
// (params.turn_count: user-role turns in messages/input, harness-agnostic).
class TurnCountCondition final : public Condition {
public:
    enum class Bound { Min, Max };

    TurnCountCondition(std::size_t threshold, Bound bound)
        : threshold_(threshold), bound_(bound) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = ctx.request.params.turn_count;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, bound_ == Bound::Min ? "min_turns" : "max_turns", result);
        return result;
    }

private:
    std::size_t threshold_;
    Bound bound_;
};

ConditionPtr build_turns(const json& value, TurnCountCondition::Bound bound, const char* op) {
    return std::make_shared<TurnCountCondition>(non_negative_bound(value, op), bound);
}

} // namespace

namespace routing_internal {

void add_turns_factories(NamedLeafFactories& factories) {
    factories["min_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("min_turns"), TurnCountCondition::Bound::Min, "min_turns");
    };
    factories["max_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("max_turns"), TurnCountCondition::Bound::Max, "max_turns");
    };
}

} // namespace routing_internal

} // namespace lemon
