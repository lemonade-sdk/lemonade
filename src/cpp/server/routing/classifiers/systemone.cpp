#include "lemon/routing_policy.h"
#include "lemon/classification_labels.h"
#include "lemon/error_types.h"
#include "../routing_internal.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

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

// One SystemOne question (choice / noul / score) asked of a llama.cpp or FLM
// decision model. The declared labels are the question's options: a choice's criteria
// keys, "true"/"false" for noul, a score's level descriptions.
class SystemOneClassifier final : public Classifier {
public:
    SystemOneClassifier(std::string id, std::string type, std::string model, OnError on_error,
                        std::vector<std::string> labels,
                        std::optional<std::string> default_label,
                        nlohmann::ordered_json question, OnTruncation on_truncation)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          question_(std::move(question)),
          on_truncation_(on_truncation) {
        if (model_name_.empty()) {
            throw std::invalid_argument("systemone classifier requires model");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        if (!ctx.services.run_systemone) {
            return failed_score("no SystemOne service is configured");
        }

        Score score;
        try {
            const json answer =
                ctx.services.run_systemone(model_name_, ctx.request.input, question_);
            score.labels = answer_scores(answer);
            if (answer.contains("truncated") && answer["truncated"].is_boolean()) {
                score.truncated = answer["truncated"].get<bool>();
            }
            score.ok = true;
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (const std::exception& e) {
            log_classifier_failure(type(), id(), model_name_, e.what(), failures_,
                                   last_failure_log_s_);
            return failed_score(e.what());
        } catch (...) {
            log_classifier_failure(type(), id(), model_name_, "unknown exception", failures_,
                                   last_failure_log_s_);
            return failed_score("unknown exception");
        }
        if (!scores_exactly_declared(score, labels())) {
            static constexpr const char* kMismatch =
                "the answer covers a different option set than the question asked";
            log_classifier_failure(type(), id(), model_name_, kMismatch, failures_,
                                   last_failure_log_s_);
            const std::optional<bool> cut = score.truncated;
            score = failed_score(kMismatch);
            score.truncated = cut;
            return score;
        }
        apply_on_truncation(score, on_truncation_, type(), id(),
                            model_name_, truncated_scores_, last_truncation_log_s_);
        return score;
    }

private:
    mutable std::atomic<unsigned long long> failures_{0};
    mutable std::atomic<long long> last_failure_log_s_{0};
    mutable std::atomic<unsigned long long> truncated_scores_{0};
    mutable std::atomic<long long> last_truncation_log_s_{0};

    static double probability(const json& value) {
        if (!value.is_number()) {
            throw std::runtime_error("systemone answer holds a non-numeric probability");
        }
        const double p = value.get<double>();
        if (!std::isfinite(p) || p < 0.0 || p > 1.0) {
            throw std::runtime_error("systemone answer probability is outside [0, 1]");
        }
        return p;
    }

    std::map<std::string, double> answer_scores(const json& answer) const {
        const std::string type = question_.at("type").get<std::string>();
        std::map<std::string, double> scores;
        if (type == "noul") {
            const double p = probability(answer.at("noul"));
            scores["true"] = p;
            scores["false"] = 1.0 - p;
            return scores;
        }
        const json& probabilities = answer.at("probabilities");
        if (!probabilities.is_object()) {
            throw std::runtime_error("systemone answer has no probabilities object");
        }
        for (const auto& [key, value] : probabilities.items()) {
            if (type == "score") {
                // Levels come back by index; the labels are their descriptions.
                if (key.empty() || key.find_first_not_of("0123456789") != std::string::npos) {
                    throw std::runtime_error("systemone answer key '" + key +
                                             "' is not a level index");
                }
                const size_t level = static_cast<size_t>(std::stoul(key));
                scores[labels().at(level)] = probability(value);
            } else {
                scores[key] = probability(value);
            }
        }
        return scores;
    }

    nlohmann::ordered_json question_;
    const OnTruncation on_truncation_;
};

} // namespace

namespace routing_internal {

ClassifierTypeDescriptor systemone_classifier_type() {
    ClassifierTypeDescriptor descriptor{"systemone", [](const json& config, const ClassifierCommon& common) -> ClassifierPtr {
        const std::string& id = common.id;
        const std::string& type = common.type;
        const OnError on_error = common.on_error;
        const OnTruncation on_truncation = common.on_truncation;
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
        return std::make_shared<SystemOneClassifier>(
            id, type, config.value("model", ""), on_error,
            std::move(question.labels), std::move(default_label),
            std::move(question.question), on_truncation);
    }};
    descriptor.reads_token_window = true;
    descriptor.check_model = [](const ModelCheck& m) {
        if (m.model_type && *m.model_type != ModelType::CLASSIFICATION) {
            throw std::invalid_argument(
                m.path + ".model '" + m.original + "' has type '" +
                model_type_to_string(*m.model_type) + "', which cannot serve " + m.type +
                " (needs a classification model)");
        }
        if (m.options.serves_systemone && !m.options.serves_systemone(m.resolved)) {
            throw std::invalid_argument(
                m.path + ".model '" + m.original + "' is not a SystemOne decision model "
                "(needs the 'systemone' label on a backend that answers /v1/systemone, "
                "such as llamacpp)");
        }
    };
    descriptor.schema = R"json({
      "properties": {
        "question": {
          "description": "systemone only: one TypeSafe System One question for a llama.cpp decision model. Its options are the classifier's labels: the criteria keys of a choice, \"true\"/\"false\" for noul, the level strings of a score.",
          "type": "object",
          "required": ["type", "instructions"],
          "properties": {
            "type": { "enum": ["choice", "noul", "score"] },
            "instructions": {
              "anyOf": [
                { "type": "string", "pattern": "\\S" },
                { "type": "object", "minProperties": 1 },
                { "type": "array", "minItems": 1 }
              ]
            },
            "criteria": {
              "description": "choice: an array of option names and one-key {option: description} objects, read by the model in array order; at least 2 options. A description is text, an object, an array or null. noul: optional {\"true\": ..., \"false\": ...}. score: an array of 2 to 10 level strings, lowest first."
            }
          },
          "additionalProperties": false,
          "allOf": [
            {
              "if": { "required": ["type"], "properties": { "type": { "const": "choice" } } },
              "then": { "properties": { "criteria": { "type": "array" } } }
            }
          ]
        }
      },
      "then": {
        "required": ["model", "question"],
        "not": {
          "anyOf": [
            { "required": ["prompt"] },
            { "required": ["labels"] },
            { "required": ["reference_phrases"] }
          ]
        }
      },
      "rules": [
        {
          "if": { "required": ["question"] },
          "then": { "properties": { "type": { "const": "systemone" } } }
        }
      ]
    })json";
    return descriptor;
}

} // namespace routing_internal

} // namespace lemon
