#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <vector>

namespace lemon {

using namespace routing_internal;

namespace routing_internal {

// The order in which the parser checks a leaf: a leaf with two bad keys reports
// the first family's message. Clients match on those messages.
const std::vector<ConditionFamily>& condition_families() {
    static const std::vector<ConditionFamily> families = {
        keywords_condition_family(),
        regex_condition_family(),
        chars_condition_family(),
        turns_condition_family(),
        request_features_condition_family(),
        metadata_condition_family(),
    };
    return families;
}

} // namespace routing_internal

NamedLeafFactories make_deterministic_leaf_factories() {
    NamedLeafFactories factories;
    for (const auto& family : condition_families()) {
        factories.insert(family.factories.begin(), family.factories.end());
    }
    return factories;
}

} // namespace lemon
