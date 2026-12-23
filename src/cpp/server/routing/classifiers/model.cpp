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

ClassifierTypeDescriptor model_classifier_type() {
    ClassifierTypeDescriptor descriptor{"classifier", [](const json& config, const ClassifierCommon& common) -> ClassifierPtr {
        const std::string& id = common.id;
        const std::string& type = common.type;
        const OnError on_error = common.on_error;
        const OnTruncation on_truncation = common.on_truncation;
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<ModelClassifier>(
            id, type, config.value("model", ""), on_error,
            std::move(labels), std::move(default_label), on_truncation);
    }};
    descriptor.reads_token_window = true;
    descriptor.check_model = [](const ModelCheck& m) {
        if (m.model_type) {
            const ModelType model_type = *m.model_type;
            if (model_type != ModelType::LLM && model_type != ModelType::CLASSIFICATION) {
                throw std::invalid_argument(
                    m.path + ".model '" + m.original + "' has type '" +
                    model_type_to_string(model_type) +
                    "', which cannot serve as a classifier (needs an LLM or "
                    "classification model)");
            }
            if (model_type == ModelType::LLM && m.entry.contains("on_truncation")) {
                throw std::invalid_argument(
                    m.path + ".on_truncation needs a classification model; '" + m.original +
                    "' is an LLM, and a chat model reports no truncation");
            }
        }
        if (m.options.serves_zero_shot && m.options.serves_zero_shot(m.resolved)) {
            throw std::invalid_argument(
                m.path + ".model '" + m.original +
                "' is a zero-shot model, which needs its labels with every request; "
                "use type 'zero_shot'");
        }
    };
    descriptor.schema = R"json({ "then": { "required": ["model"] } })json";
    return descriptor;
}

} // namespace routing_internal

} // namespace lemon
