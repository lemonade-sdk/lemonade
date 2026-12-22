#include "lemon/routing_policy.h"
#include "lemon/error_types.h"
#include "../routing_internal.h"

#include <atomic>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

class ModelClassifier final : public Classifier {
public:
    ModelClassifier(std::string id, std::string type, std::string model, OnError on_error,
                    std::vector<std::string> labels,
                    std::optional<std::string> default_label,
                    OnTruncation on_truncation)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          on_truncation_(on_truncation) {
        if (model_name_.empty()) {
            throw std::invalid_argument("classifier requires model");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        Score score;
        if (!ctx.services.run_classifier) {
            return failed_score("no classification service is configured");
        }

        try {
            ClassifierScores answer = ctx.services.run_classifier(model_name_, ctx.request.input);
            score.labels = std::move(answer.scores);
            score.truncated = answer.truncated;
            score.ok = true;
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (const std::exception& e) {
            log_classifier_failure(type(), id(), model_name_, e.what(), failures_,
                                   last_failure_log_s_);
            score = failed_score(e.what());
        } catch (...) {
            log_classifier_failure(type(), id(), model_name_, "unknown exception", failures_,
                                   last_failure_log_s_);
            score = failed_score("unknown exception");
        }
        apply_on_truncation(score, on_truncation_, type(), id(),
                            model_name_, truncated_scores_, last_truncation_log_s_);
        return score;
    }

private:
    const OnTruncation on_truncation_;
    mutable std::atomic<unsigned long long> failures_{0};
    mutable std::atomic<long long> last_failure_log_s_{0};
    mutable std::atomic<unsigned long long> truncated_scores_{0};
    mutable std::atomic<long long> last_truncation_log_s_{0};
};

} // namespace

namespace routing_internal {

ClassifierPtr make_model_classifier(std::string id,
                                    std::string type,
                                    std::string model,
                                    OnError on_error,
                                    std::vector<std::string> labels,
                                    std::optional<std::string> default_label,
                                    OnTruncation on_truncation) {
    return std::make_shared<ModelClassifier>(std::move(id), std::move(type), std::move(model),
                                             on_error, std::move(labels), std::move(default_label),
                                             on_truncation);
}

} // namespace routing_internal

} // namespace lemon
