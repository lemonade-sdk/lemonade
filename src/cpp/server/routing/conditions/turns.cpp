#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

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

ConditionFamily turns_condition_family() {
    ConditionFamily family;
    family.keys = {"min_turns", "max_turns"};
    family.reads = {RouteField::TurnCount};
    family.schema = R"json({
      "properties": {
        "min_turns": {
          "description": "Inclusive lower bound on conversation depth: the count of role:\"user\" turns in the request's messages/input array (at least 1 for any request that reaches the engine). Harness-agnostic \u2014 pure message count, no tool-call or error semantics.",
          "type": "integer",
          "minimum": 0
        },
        "max_turns": {
          "description": "Inclusive upper bound on conversation depth, same unit as min_turns.",
          "type": "integer",
          "minimum": 0
        }
      }
    })json";
    family.validate = [](const json& leaf, const std::string& path) {
        validate_non_negative_integers(leaf, {"min_turns", "max_turns"}, path);

        if (leaf.contains("min_turns") && leaf.contains("max_turns") &&
            leaf.at("min_turns").get<std::uint64_t>() > leaf.at("max_turns").get<std::uint64_t>()) {
            throw std::invalid_argument(path + " has min_turns greater than max_turns");
        }
    };
    NamedLeafFactories& factories = family.factories;
    factories["min_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("min_turns"), TurnCountCondition::Bound::Min, "min_turns");
    };
    factories["max_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("max_turns"), TurnCountCondition::Bound::Max, "max_turns");
    };
    return family;
}

} // namespace routing_internal

} // namespace lemon
