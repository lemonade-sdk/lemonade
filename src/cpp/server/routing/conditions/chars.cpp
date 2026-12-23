#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <cstddef>

namespace lemon {

using namespace routing_internal;

namespace {

// min_chars / max_chars — inclusive bound on routing-input length in UTF-8
// bytes — and min_total_chars / max_total_chars, the same bound over every text
// part the request carries.
class CharsCondition final : public Condition {
public:
    enum class Bound { Min, Max };
    enum class Source { Input, Total };

    CharsCondition(std::size_t threshold, Bound bound, Source source = Source::Input)
        : threshold_(threshold), bound_(bound), source_(source) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = source_ == Source::Input ? ctx.request.params.chars
                                                       : ctx.request.params.total_chars;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, op_name(), result);
        return result;
    }

private:
    const char* op_name() const {
        if (source_ == Source::Input) {
            return bound_ == Bound::Min ? "min_chars" : "max_chars";
        }
        return bound_ == Bound::Min ? "min_total_chars" : "max_total_chars";
    }

    std::size_t threshold_;
    Bound bound_;
    Source source_;
};

ConditionPtr build_chars(const json& value, CharsCondition::Bound bound,
                         CharsCondition::Source source, const char* op) {
    return std::make_shared<CharsCondition>(non_negative_bound(value, op), bound, source);
}

} // namespace

namespace routing_internal {

ConditionFamily chars_condition_family() {
    ConditionFamily family;
    family.keys = {"min_chars", "max_chars", "min_total_chars", "max_total_chars"};
    family.reads = {RouteField::Chars, RouteField::TotalChars};
    family.schema = R"json({
      "properties": {
        "min_chars": {
          "description": "Inclusive lower bound on input length. Frozen v1 unit: UTF-8 bytes (not Unicode code points). Token-based length is a future min_tokens, never a redefinition of this one.",
          "type": "integer",
          "minimum": 0
        },
        "max_chars": {
          "description": "Inclusive upper bound on input length. Frozen v1 unit: UTF-8 bytes (not Unicode code points).",
          "type": "integer",
          "minimum": 0
        },
        "min_total_chars": {
          "description": "Inclusive lower bound on the total length of all text content in the request, not just the routing input: for chat `messages` the sum over every message of every role (system/user/assistant/tool), for a legacy `prompt` the prompt itself, and for a Responses `input` array the sum over all items (role-tagged or bare). Non-text content (images, audio) contributes nothing. Frozen v1 unit: UTF-8 bytes (not Unicode code points), the same unit as min_chars; token-based length is a future min_tokens, never a redefinition of this one. Authors sizing a bound against a context window can estimate ~4 bytes per token.",
          "type": "integer",
          "minimum": 0
        },
        "max_total_chars": {
          "description": "Inclusive upper bound on the total length of all text content in the request. Same scope and frozen v1 unit (UTF-8 bytes) as min_total_chars.",
          "type": "integer",
          "minimum": 0
        }
      }
    })json";
    family.validate = [](const json& leaf, const std::string& path) {
        validate_non_negative_integers(
            leaf, {"min_chars", "max_chars", "min_total_chars", "max_total_chars"}, path);
        // min above max parses and never matches. Newer pairs (min_turns, min_score)
        // refuse it, but refusing it here would reject already-registered policies.
    };
    NamedLeafFactories& factories = family.factories;
    factories["min_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Input, "min_chars");
    };
    factories["max_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Input, "max_chars");
    };
    factories["min_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_total_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Total, "min_total_chars");
    };
    factories["max_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_total_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Total, "max_total_chars");
    };
    return family;
}

} // namespace routing_internal

} // namespace lemon
