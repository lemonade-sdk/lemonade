#include "lemon/error_types.h"
#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <atomic>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

class ZeroShotClassifier final : public Classifier {
public:
    ZeroShotClassifier(std::string id, std::string type, std::string model, OnError on_error,
                       std::vector<std::string> labels,
                       std::optional<std::string> default_label,
                       OnTruncation on_truncation)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          on_truncation_(on_truncation) {
        if (model_name_.empty()) {
            throw std::invalid_argument("zero_shot classifier requires model");
        }
        if (this->labels().empty()) {
            throw std::invalid_argument(
                "zero_shot classifier requires at least one label; the model has no "
                "label set of its own to fall back on");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        Score score;
        if (!ctx.services.run_zero_shot_classifier) {
            return failed_score("no zero-shot classification service is configured");
        }

        try {
            ClassifierScores answer =
                ctx.services.run_zero_shot_classifier(model_name_, ctx.request.input, labels());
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
        if (score.ok && !scores_exactly_declared(score, labels())) {
            static constexpr const char* kMismatch =
                "the backend scored a different label set than the request sent, so it "
                "ignored the per-request labels";
            log_classifier_failure(type(), id(), model_name_, kMismatch, failures_,
                                   last_failure_log_s_);
            const std::optional<bool> cut = score.truncated;
            score = failed_score(kMismatch);
            score.truncated = cut;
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

ClassifierTypeDescriptor zero_shot_classifier_type() {
    ClassifierTypeDescriptor descriptor{"zero_shot", [](const json& config, const ClassifierCommon& common) -> ClassifierPtr {
        const std::string& id = common.id;
        const std::string& type = common.type;
        const OnError on_error = common.on_error;
        const OnTruncation on_truncation = common.on_truncation;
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
        return std::make_shared<ZeroShotClassifier>(
            id, type, config.value("model", ""), on_error,
            std::move(labels), std::move(default_label), on_truncation);
    }};
    descriptor.reads_token_window = true;
    descriptor.check_model = [](const ModelCheck& m) {
        if (m.model_type && *m.model_type != ModelType::CLASSIFICATION) {
            throw std::invalid_argument(
                m.path + ".model '" + m.original + "' has type '" +
                model_type_to_string(*m.model_type) + "', which cannot serve " + m.type +
                " (needs a classification model)");
        }
        if (m.options.serves_zero_shot && !m.options.serves_zero_shot(m.resolved)) {
            throw std::invalid_argument(
                m.path + ".model '" + m.original +
                "' is not a zero-shot model (needs the 'zero-shot' label); a "
                "fixed-label classifier refuses per-request labels, so use type "
                "'classifier'");
        }
    };
    descriptor.schema = R"json({
      "then": {
        "required": ["model", "labels"],
        "properties": { "labels": { "minItems": 1 } },
        "not": { "anyOf": [{ "required": ["prompt"] }, { "required": ["reference_phrases"] }] }
      }
    })json";
    return descriptor;
}

} // namespace routing_internal

} // namespace lemon
