#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <stdexcept>
#include <string>

namespace lemon {

using namespace routing_internal;

namespace {

// has_tools / has_images — boolean request feature equals the authored value.
class BoolFeatureCondition final : public Condition {
public:
    enum class Feature { Tools, Images };

    BoolFeatureCondition(Feature feature, bool expected)
        : feature_(feature), expected_(expected) {}

    bool evaluate(EvalContext& ctx) const override {
        const bool actual = feature_ == Feature::Tools ? ctx.request.params.has_tools
                                                       : ctx.request.params.has_images;
        const bool result = actual == expected_;
        trace_leaf(ctx, feature_ == Feature::Tools ? "has_tools" : "has_images", result);
        return result;
    }

private:
    Feature feature_;
    bool expected_;
};

ConditionPtr build_bool_feature(const json& value, BoolFeatureCondition::Feature feature,
                                const char* op) {
    if (!value.is_boolean()) {
        throw std::invalid_argument(std::string(op) + " requires a boolean");
    }
    return std::make_shared<BoolFeatureCondition>(feature, value.get<bool>());
}

} // namespace

namespace routing_internal {

ConditionFamily request_features_condition_family() {
    ConditionFamily family;
    family.keys = {"has_tools", "has_images"};
    family.reads = {RouteField::HasTools, RouteField::HasImages};
    family.schema = R"json({ "properties": { "has_tools": { "type": "boolean" }, "has_images": { "type": "boolean" } } })json";
    family.validate = [](const json& leaf, const std::string& path) {
        for (const char* op : {"has_tools", "has_images"}) {
            if (leaf.contains(op)) {
                if (!leaf.at(op).is_boolean()) {
                    throw std::invalid_argument(path + "." + op + " must be a boolean");
                }
            }
        }
    };
    NamedLeafFactories& factories = family.factories;
    factories["has_tools"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_tools"), BoolFeatureCondition::Feature::Tools,
                                  "has_tools");
    };
    factories["has_images"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_images"), BoolFeatureCondition::Feature::Images,
                                  "has_images");
    };
    return family;
}

} // namespace routing_internal

} // namespace lemon
