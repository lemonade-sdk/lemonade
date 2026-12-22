#include "lemon/routing_policy.h"
#include "lemon/error_types.h"
#include "../routing_internal.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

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

ClassifierPtr make_systemone_classifier(std::string id,
                                        std::string type,
                                        std::string model,
                                        OnError on_error,
                                        std::vector<std::string> labels,
                                        std::optional<std::string> default_label,
                                        nlohmann::ordered_json question,
                                        OnTruncation on_truncation) {
    return std::make_shared<SystemOneClassifier>(std::move(id), std::move(type), std::move(model),
                                                 on_error, std::move(labels),
                                                 std::move(default_label), std::move(question),
                                                 on_truncation);
}

} // namespace routing_internal

} // namespace lemon
