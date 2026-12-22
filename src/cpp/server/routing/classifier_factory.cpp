#include "lemon/routing_policy.h"
#include "lemon/classification_labels.h"
#include "routing_internal.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace routing_internal {

std::vector<std::string> parse_labels(const json& config, const std::string& id) {
    std::vector<std::string> labels;
    if (config.contains("labels")) {
        if (!config["labels"].is_array()) {
            throw std::invalid_argument("classifier '" + id + "' labels must be an array");
        }
        for (const auto& item : config["labels"]) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                throw std::invalid_argument("classifier '" + id + "' labels must be non-empty strings");
            }
            labels.push_back(item.get<std::string>());
        }
        const std::string reason = validate_label_list(labels);
        if (!reason.empty()) {
            throw std::invalid_argument("classifier '" + id + "' " + reason);
        }
    }
    return labels;
}

std::optional<std::string> parse_default_label(const json& config,
                                               const std::vector<std::string>& labels,
                                               const std::string& id) {
    if (!config.contains("default_label")) {
        return std::nullopt;
    }
    if (!config["default_label"].is_string() || config["default_label"].get<std::string>().empty()) {
        throw std::invalid_argument("classifier '" + id + "' default_label must be a non-empty string");
    }
    std::string default_label = config["default_label"].get<std::string>();
    if (labels.empty()) {
        throw std::invalid_argument("classifier '" + id + "' default_label requires labels");
    }
    if (std::find(labels.begin(), labels.end(), default_label) == labels.end()) {
        throw std::invalid_argument("classifier '" + id + "' default_label is not declared in labels");
    }
    return default_label;
}

} // namespace routing_internal

ClassifierPtr make_classifier(const json& config, bool expose_request_features) {
    if (!config.is_object()) {
        throw std::invalid_argument("classifier entry must be an object");
    }

    const std::string id = config.value("id", "");
    const std::string type = config.value("type", "");
    if (id.empty()) {
        throw std::invalid_argument("classifier is missing id");
    }
    if (type.empty()) {
        throw std::invalid_argument("classifier '" + id + "' is missing type");
    }

    OnError on_error = parse_on_error(config.value("on_error", "match_false"));

    if (type != "systemone" && config.contains("question")) {
        throw std::invalid_argument("classifier '" + id + "' does not accept question; "
                                    "only the systemone type asks one");
    }

    if (config.contains("on_truncation") && type != "zero_shot" && type != "classifier" &&
        type != "systemone") {
        throw std::invalid_argument(
            "classifier '" + id + "' of type '" + type +
            "' does not accept on_truncation; only the model-backed types "
            "('classifier', 'zero_shot' and 'systemone') read a token window they can overflow");
    }
    const OnTruncation on_truncation =
        parse_on_truncation(config.value("on_truncation", "score"));

    const ClassifierTypeDescriptor* descriptor = find_classifier_type(type);
    if (descriptor) {
        return descriptor->create(config, ClassifierCommon{id, type, on_error, on_truncation,
                                                           expose_request_features});
    }

    if (type == "pii_detection" || type == "prompt_safety" ||
        type == "language_detection" || type == "domain_classification" ||
        type == "complexity" || type == "sentiment") {
        throw std::invalid_argument("classifier type not implemented yet: " + type);
    }

    throw std::invalid_argument("unknown classifier type: " + type);
}

std::map<std::string, ClassifierPtr> make_classifiers(const json& classifiers_json,
                                                       bool expose_request_features) {
    std::map<std::string, ClassifierPtr> classifiers;
    if (classifiers_json.is_null()) {
        return classifiers;
    }
    if (!classifiers_json.is_array()) {
        throw std::invalid_argument("routing.classifiers must be an array");
    }

    for (const auto& item : classifiers_json) {
        auto classifier = make_classifier(item, expose_request_features);
        if (!classifiers.emplace(classifier->id(), classifier).second) {
            throw std::invalid_argument("duplicate classifier id: " + classifier->id());
        }
    }
    return classifiers;
}

std::vector<std::string> collect_policy_helper_models(const RoutePolicy& policy) {
    std::set<std::string> unique;
    for (const auto& [id, classifier] : policy.classifiers) {
        if (!classifier) {
            continue;
        }
        for (auto& model : classifier->referenced_models()) {
            if (!model.empty()) {
                unique.insert(std::move(model));
            }
        }
    }
    return {unique.begin(), unique.end()};
}

} // namespace lemon
