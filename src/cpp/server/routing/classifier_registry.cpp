#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <string>
#include <vector>

namespace lemon {
namespace routing_internal {

// In the order of the schema's type enum and allOf, which the schema lock hashes.
const std::vector<ClassifierTypeDescriptor>& classifier_types() {
    static const std::vector<ClassifierTypeDescriptor> types = {
        semantic_similarity_classifier_type(),
        model_classifier_type(),
        zero_shot_classifier_type(),
        systemone_classifier_type(),
        llm_classifier_type(),
        cost_classifier_type(),
    };
    return types;
}

const std::vector<std::string>& reserved_classifier_types() {
    static const std::vector<std::string> names = {
        "pii_detection", "prompt_safety", "language_detection",
        "domain_classification", "complexity", "sentiment",
    };
    return names;
}

const ClassifierTypeDescriptor* find_classifier_type(const std::string& type) {
    for (const auto& descriptor : classifier_types()) {
        if (descriptor.type == type) return &descriptor;
    }
    return nullptr;
}

} // namespace routing_internal
} // namespace lemon
