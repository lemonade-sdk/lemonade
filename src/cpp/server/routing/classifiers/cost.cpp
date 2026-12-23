#include "lemon/routing_policy.h"
#include "../routing_internal.h"

#include <cmath>
#include <cstddef>
#include <iomanip>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace lemon {

using namespace routing_internal;

namespace {

// Ranking metric for the "cost" classifier: sum of the two per-million
// prices, or 0.0 for cost_tier: "free" — checked first, so a free candidate
// wins regardless of (or absent) per-million fields. A non-free candidate
// must resolve BOTH per-million fields to score (partial resolution is "no
// data"); a model's two prices are set or unset together in practice. A
// negative, NaN, infinite, overflowing (input+output), or implausibly tiny
// positive price (cloud pricing is caller-reported, so a near-zero value
// must not always win) is likewise "no data" rather than spuriously
// cheapest — exact 0.0 is unaffected; use cost_tier: "free" for an
// explicit free price instead of relying on a bare 0.
std::optional<double> compute_cost_score(const CostInfo& info) {
    if (info.cost_tier && *info.cost_tier == "free") {
        return 0.0;
    }
    if (!info.cost_input_per_million || !info.cost_output_per_million) {
        return std::nullopt;
    }
    constexpr double kMinPlausiblePricePerMillion = 1e-6;
    const double input = *info.cost_input_per_million;
    const double output = *info.cost_output_per_million;
    const double sum = input + output;
    if (!std::isfinite(input) || input < 0.0 || !std::isfinite(output) || output < 0.0 ||
        !std::isfinite(sum)) {
        return std::nullopt;
    }
    if ((input > 0.0 && input < kMinPlausiblePricePerMillion) ||
        (output > 0.0 && output < kMinPlausiblePricePerMillion)) {
        return std::nullopt;
    }
    return sum;
}

// Locale-independent, fixed-precision rendering of a per-million cost figure
// for the classifier's trace rationale. std::to_string(double) emits a fixed
// 6 decimals and follows the global locale (e.g. "0,300000" under a
// comma-decimal locale), neither of which is desired in a machine-oriented
// trace field.
std::string format_cost(double value) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(4) << value;
    return oss.str();
}

// The deterministic cost classifier backing `router.type: "cost_select"`
// (see routing_policy_parser.cpp for how it's desugared alongside `llm`).
// Scores each candidate via CostServices::cost_of and reports the cheapest
// (argmin) as the sole winning label. Re-ranks on every evaluate() call, but
// cheaply: cost_of is backed by a cache that only misses on a genuine
// registry change, not per request.
//
// A candidate with no usable cost data is excluded from ranking rather than
// failing the classifier; if none has cost data the classifier reports an
// empty Score so the engine falls open to default_model. Only a wholly unset
// cost_services.cost_of is a classifier-level failure.
class CostClassifier final : public Classifier {
public:
    CostClassifier(std::string id, std::string type, OnError on_error,
                   std::vector<std::string> labels,
                   std::optional<std::string> default_label)
        : Classifier(std::move(id), std::move(type), on_error,
                     /*model_name=*/std::string(), std::move(labels),
                     std::move(default_label)) {
        if (this->labels().empty()) {
            throw std::invalid_argument("cost classifier requires at least one label (candidate)");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        if (!ctx.cost_services.cost_of) {
            return failed_score();
        }

        const auto& candidates = labels();
        std::size_t best_index = 0;
        std::optional<double> best_score;
        bool best_is_free_tier = false;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            CostInfo info;
            std::optional<double> score;
            try {
                info = ctx.cost_services.cost_of(candidates[i]);
                score = compute_cost_score(info);
            } catch (const std::exception& e) {
                log_cost_of_failure_once(candidates[i], e.what());
                continue;
            } catch (...) {
                log_cost_of_failure_once(candidates[i], "unknown exception");
                continue;
            }
            if (!score.has_value()) {
                continue;
            }
            if (!best_score.has_value() || *score < *best_score) {
                best_score = score;
                best_index = i;
                best_is_free_tier = info.cost_tier && *info.cost_tier == "free";
            }
        }

        Score result;
        result.ok = true;
        if (best_score.has_value()) {
            result.labels[candidates[best_index]] = 1.0;
            result.rationale = best_is_free_tier
                ? "cheapest: cost_tier=free among " +
                  std::to_string(candidates.size()) + " candidates"
                : "cheapest by input+output per-M sum ($" +
                  format_cost(*best_score) + ") among " +
                  std::to_string(candidates.size()) + " candidates";
        } else {
            result.rationale = "no cost data available for any candidate; "
                                "falling open to default_model";
        }

        return result;
    }
};

} // namespace

namespace routing_internal {

ClassifierTypeDescriptor cost_classifier_type() {
    ClassifierTypeDescriptor descriptor{"cost", [](const json& config, const ClassifierCommon& common) -> ClassifierPtr {
        const std::string& id = common.id;
        const std::string& type = common.type;
        const OnError on_error = common.on_error;
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<CostClassifier>(
            id, type, on_error, std::move(labels), std::move(default_label));
    }};
    descriptor.schema = R"json({
      "then": {
        "required": ["labels"],
        "properties": {
          "labels": {
            "description": "Cost candidates; each must be a unique member of routing.candidates. All cost classifiers of a policy list at most 64 labels together.",
            "minItems": 1,
            "maxItems": 64,
            "uniqueItems": true
          }
        },
        "not": {
          "anyOf": [
            { "required": ["model"] },
            { "required": ["prompt"] },
            { "required": ["reference_phrases"] }
          ]
        }
      }
    })json";
    return descriptor;
}

} // namespace routing_internal

} // namespace lemon
