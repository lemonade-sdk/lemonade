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

namespace {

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

struct SystemOneQuestion {
    std::vector<std::string> labels;
    nlohmann::ordered_json question;
};

// Validates the TypeSafe question shape at registration, so a malformed question
// fails once instead of sending every request to on_error.
SystemOneQuestion parse_systemone_question(const json& config, const std::string& id) {
    auto invalid = [&id](const std::string& message) {
        return std::invalid_argument("systemone classifier '" + id + "' " + message);
    };
    auto blank = [](const std::string& s) {
        return s.find_first_not_of(" \t\r\n") == std::string::npos;
    };
    auto check_description = [&invalid](const std::string& option, const json& description) {
        if (!description.is_null() && !description.is_string() && !description.is_object() &&
            !description.is_array()) {
            throw invalid("option '" + option +
                          "' description must be text, an object, an array or null");
        }
    };

    if (!config.contains("question") || !config["question"].is_object()) {
        throw invalid("requires a question object");
    }
    const json& question = config["question"];
    for (const auto& [key, value] : question.items()) {
        (void)value;
        if (key != "type" && key != "instructions" && key != "criteria") {
            throw invalid("question has unknown key '" + key + "'");
        }
    }
    const json instructions = question.contains("instructions") ? question["instructions"] : json();
    const bool text_instructions =
        instructions.is_string() && !blank(instructions.get<std::string>());
    const bool structured_instructions =
        (instructions.is_object() || instructions.is_array()) && !instructions.empty();
    if (!text_instructions && !structured_instructions) {
        throw invalid("question instructions must be non-blank text, or a non-empty object or "
                      "array");
    }
    const std::string type = question.value("type", "");
    const json criteria = question.contains("criteria") ? question["criteria"] : json();

    std::vector<std::string> labels;
    nlohmann::ordered_json wire = {
        {"type", type},
        {"instructions", nlohmann::ordered_json(question["instructions"])},
    };
    if (type == "choice") {
        nlohmann::ordered_json options = nlohmann::ordered_json::object();
        auto add_option = [&](const std::string& option, const json& description) {
            if (blank(option)) {
                throw invalid("choice options must not be empty");
            }
            if (options.contains(option)) {
                throw invalid("choice option '" + option + "' is listed twice");
            }
            check_description(option, description);
            options[option] = nlohmann::ordered_json(description);
            labels.push_back(option);
        };
        if (criteria.is_object()) {
            // A stored policy sorts object keys, and the option order changes
            // the scores, so only an array keeps what the author wrote.
            throw invalid("choice criteria must be an array of option names and one-key "
                          "{option: description} objects, such as [\"billing\", {\"shipping\": "
                          "\"where an order is\"}]; an object would reach the model in "
                          "alphabetical order");
        }
        if (criteria.is_array() && !criteria.empty()) {
            for (const auto& entry : criteria) {
                if (entry.is_string()) {
                    add_option(entry.get<std::string>(), nullptr);
                } else if (entry.is_object() && entry.size() == 1) {
                    add_option(entry.begin().key(), entry.begin().value());
                } else {
                    throw invalid("choice criteria array entries must be an option name or a "
                                  "one-key object {option: description}");
                }
            }
        } else {
            throw invalid("choice question requires criteria: a non-empty array of option "
                          "names and one-key {option: description} objects");
        }
        if (labels.size() < 2) {
            throw invalid("choice question needs at least 2 options; one option always scores 1.0");
        }
        wire["criteria"] = std::move(options);
    } else if (type == "noul") {
        if (!criteria.is_null()) {
            if (!criteria.is_object()) {
                throw invalid("noul criteria must be an object");
            }
            for (const auto& [key, description] : criteria.items()) {
                if (key != "true" && key != "false") {
                    throw invalid("noul criteria accepts only 'true' and 'false'");
                }
                check_description(key, description);
            }
        }
        labels = {"true", "false"};
        if (!criteria.is_null()) {
            wire["criteria"] = nlohmann::ordered_json(criteria);
        }
    } else if (type == "score") {
        if (!criteria.is_array() || criteria.size() < 2 || criteria.size() > 10) {
            throw invalid("score question requires 2 to 10 criteria levels");
        }
        std::set<std::string> seen;
        for (const auto& level : criteria) {
            if (!level.is_string() || blank(level.get<std::string>())) {
                throw invalid("score levels must be non-empty strings; they become the labels");
            }
            if (!seen.insert(level.get<std::string>()).second) {
                throw invalid("score levels must be distinct");
            }
            labels.push_back(level.get<std::string>());
        }
        wire["criteria"] = nlohmann::ordered_json(criteria);
    } else {
        throw invalid("question type must be one of: choice, noul, score");
    }
    const std::string reason = validate_label_list(labels);
    if (!reason.empty()) {
        throw invalid(reason);
    }
    return {std::move(labels), std::move(wire)};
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

std::vector<SemanticConcept> parse_reference_phrases(
    const json& config, const std::string& id) {
    if (!config.contains("reference_phrases")) {
        throw std::invalid_argument(
            "semantic_similarity classifier '" + id + "' requires reference_phrases");
    }
    const json& reference_phrases = config["reference_phrases"];
    if (!reference_phrases.is_object() || reference_phrases.empty()) {
        throw std::invalid_argument(
            "semantic_similarity classifier '" + id +
            "' reference_phrases must be a non-empty object mapping concept -> phrases");
    }
    std::vector<SemanticConcept> concepts;
    for (auto it = reference_phrases.begin(); it != reference_phrases.end(); ++it) {
        const std::string& label = it.key();
        if (label.empty()) {
            throw std::invalid_argument(
                "semantic_similarity classifier '" + id + "' has an empty concept name");
        }
        const json& phrases = it.value();
        if (!phrases.is_array() || phrases.empty()) {
            throw std::invalid_argument(
                "semantic_similarity classifier '" + id + "' concept '" + label +
                "' must have a non-empty array of reference phrases");
        }
        std::vector<std::string> phrase_list;
        phrase_list.reserve(phrases.size());
        for (const auto& item : phrases) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                throw std::invalid_argument(
                    "semantic_similarity classifier '" + id + "' concept '" + label +
                    "' reference phrases must be non-empty strings");
            }
            phrase_list.push_back(item.get<std::string>());
        }
        concepts.emplace_back(label, std::move(phrase_list));
    }
    return concepts;
}

} // namespace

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

    if (type == "classifier") {
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return make_model_classifier(
            id, type, config.value("model", ""), on_error,
            std::move(labels), std::move(default_label), on_truncation);
    }

    if (type == "zero_shot") {
        if (config.contains("prompt")) {
            throw std::invalid_argument(
                "zero_shot classifier '" + id +
                "' does not accept prompt; the backend builds the label block itself");
        }
        if (config.contains("reference_phrases")) {
            throw std::invalid_argument(
                "zero_shot classifier '" + id + "' does not accept reference_phrases");
        }
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return make_zero_shot_classifier(
            id, type, config.value("model", ""), on_error,
            std::move(labels), std::move(default_label), on_truncation);
    }

    if (type == "systemone") {
        for (const char* key : {"prompt", "labels", "reference_phrases"}) {
            if (config.contains(key)) {
                throw std::invalid_argument(
                    "systemone classifier '" + id + "' does not accept " + key +
                    "; its labels are the options of its question");
            }
        }
        SystemOneQuestion question = parse_systemone_question(config, id);
        std::optional<std::string> default_label =
            parse_default_label(config, question.labels, id);
        return make_systemone_classifier(
            id, type, config.value("model", ""), on_error,
            std::move(question.labels), std::move(default_label),
            std::move(question.question), on_truncation);
    }

    if (type == "semantic_similarity") {
        if (config.contains("labels")) {
            throw std::invalid_argument(
                "semantic_similarity classifier '" + id +
                "' does not accept labels; concept names are the reference_phrases keys");
        }
        std::vector<SemanticConcept> concepts =
            parse_reference_phrases(config, id);
        std::vector<std::string> labels;
        labels.reserve(concepts.size());
        for (const auto& concept : concepts) {
            labels.push_back(concept.first);
        }
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return make_semantic_similarity_classifier(
            id, type, config.value("model", ""), std::move(concepts), on_error,
            std::move(labels), std::move(default_label));
    }

    if (type == "llm") {
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return make_llm_classifier(
            id, type, config.value("model", ""), config.value("prompt", ""),
            on_error, std::move(labels), std::move(default_label),
            expose_request_features);
    }

    if (type == "cost") {
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return make_cost_classifier(
            id, type, on_error, std::move(labels), std::move(default_label));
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
