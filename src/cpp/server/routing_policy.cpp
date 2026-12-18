#include "lemon/routing_policy.h"
#include "lemon/classification_labels.h"
#include "lemon/error_types.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>
#include <lemon/utils/aixlog.hpp>

namespace lemon {
namespace {

Score failed_score() {
    Score score;
    score.ok = false;
    return score;
}

// Best-effort cost lookups (CostServices::cost_of is caller-injected) must
// never spam logs when one candidate persistently fails — emit at most one
// WARNING per candidate per process. Shared by attach_estimated_cost() and
// the "cost" classifier, both of which treat a throwing cost_of the same way:
// log once, then treat the candidate as having no cost data.
void log_cost_of_failure_once(const std::string& candidate, const char* detail) {
    static std::mutex logged_mu;
    static std::set<std::string> logged_candidates;
    bool should_log = false;
    {
        std::lock_guard<std::mutex> lock(logged_mu);
        should_log = logged_candidates.insert(candidate).second;
    }
    if (!should_log) {
        return;
    }
    LOG(WARNING, "Routing") << "CostServices::cost_of threw for candidate '"
                            << candidate << "': " << detail
                            << " (further throws for this candidate suppressed)"
                            << std::endl;
}

constexpr size_t kMaxErrorChars = 256;

Score failed_score(std::string reason) {
    Score score = failed_score();
    if (reason.size() > kMaxErrorChars) {
        size_t cut = kMaxErrorChars - 3;
        while (cut > 0 && (static_cast<unsigned char>(reason[cut]) & 0xC0) == 0x80) --cut;
        reason.resize(cut);
        reason += "...";
    }
    score.error = std::move(reason);
    return score;
}

constexpr long long kLogIntervalSeconds = 60;

bool rate_limited(std::atomic<unsigned long long>& counter,
                  std::atomic<long long>& last_log_s, unsigned long long& n) {
    n = ++counter;
    const long long now = std::chrono::duration_cast<std::chrono::seconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    const long long previous = last_log_s.load(std::memory_order_relaxed);
    if (n != 1 && now - previous < kLogIntervalSeconds) return false;
    last_log_s.store(now, std::memory_order_relaxed);
    return true;
}

void log_classifier_failure(const std::string& type, const std::string& id,
                            const std::string& model, const std::string& reason,
                            std::atomic<unsigned long long>& counter,
                            std::atomic<long long>& last_log_s) {
    unsigned long long n = 0;
    if (!rate_limited(counter, last_log_s, n)) return;
    LOG(WARNING, "Routing") << "classifier '" << id << "' (" << type << ", model '" << model
                            << "') failed: " << reason
                            << (n == 1 ? std::string() : " [" + std::to_string(n) + " failures]")
                            << std::endl;
}

void log_truncated_score_used(const std::string& type, const std::string& id,
                              const std::string& model,
                              std::atomic<unsigned long long>& counter,
                              std::atomic<long long>& last_log_s) {
    unsigned long long n = 0;
    if (!rate_limited(counter, last_log_s, n)) return;
    LOG(WARNING, "Routing") << "classifier '" << id << "' (" << type << ", model '" << model
                            << "') scored an input the backend had cut to fit its token "
                               "window; set on_truncation=fail to treat that as a failure"
                            << (n == 1 ? std::string() : " [" + std::to_string(n) + " times]")
                            << std::endl;
}

// Under `fail` the cut IS the evaluation failure, so the entry carries `error`
// and no score, and the classifier's `on_error` then applies. So is a backend
// that does not say whether it cut: its silence would let a cut input through.
void apply_on_truncation(Score& score, OnTruncation on_truncation,
                         const std::string& type, const std::string& id,
                         const std::string& model,
                         std::atomic<unsigned long long>& truncated_scores,
                         std::atomic<long long>& last_truncation_log_s) {
    if (!score.ok) return;
    if (on_truncation == OnTruncation::Fail && !score.truncated.has_value()) {
        static constexpr const char* kUnreported =
            "the backend does not report whether it cut the input, so on_truncation=fail "
            "cannot trust the scores (ort-server reports it from 0.4.0)";
        log_classifier_failure(type, id, model, kUnreported, truncated_scores,
                               last_truncation_log_s);
        score = failed_score(kUnreported);
        return;
    }
    if (!score.truncated.value_or(false)) return;
    static constexpr const char* kTruncated =
        "the backend cut the input text to fit its token window, so the scores "
        "cover only part of the request";
    if (on_truncation == OnTruncation::Fail) {
        log_classifier_failure(type, id, model, kTruncated, truncated_scores,
                               last_truncation_log_s);
        score = failed_score(kTruncated);
        score.truncated = true;
    } else {
        log_truncated_score_used(type, id, model, truncated_scores, last_truncation_log_s);
    }
}

// Trim leading/trailing ASCII whitespace. Used by the llm router to normalize a
// chat reply before matching it against candidate names.
std::string trim_copy(const std::string& s) {
    const char* ws = " \t\r\n";
    const auto begin = s.find_first_not_of(ws);
    if (begin == std::string::npos) return std::string();
    const auto end = s.find_last_not_of(ws);
    return s.substr(begin, end - begin + 1);
}

// Cosine similarity of two equal-length, non-zero vectors. Returns nullopt when
// the vectors are empty, mismatched in length, or either has zero magnitude —
// all of which the caller treats as a classifier failure (Score::ok=false).
std::optional<double> cosine_similarity(const std::vector<float>& a,
                                        const std::vector<float>& b) {
    if (a.empty() || a.size() != b.size()) {
        return std::nullopt;
    }
    double dot = 0.0;
    double norm_a = 0.0;
    double norm_b = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double ai = static_cast<double>(a[i]);
        const double bi = static_cast<double>(b[i]);
        dot += ai * bi;
        norm_a += ai * ai;
        norm_b += bi * bi;
    }
    if (norm_a <= 0.0 || norm_b <= 0.0) {
        return std::nullopt;
    }
    return dot / (std::sqrt(norm_a) * std::sqrt(norm_b));
}

void validate_children(const std::vector<ConditionPtr>& children,
                       const char* condition_name) {
    for (const auto& child : children) {
        if (!child) {
            throw std::invalid_argument(std::string(condition_name) +
                                        " condition contains a null child");
        }
    }
}

class AllCondition final : public Condition {
public:
    explicit AllCondition(std::vector<ConditionPtr> children)
        : children_(std::move(children)) {
        if (children_.empty()) {
            throw std::invalid_argument("all condition requires at least one child");
        }
        validate_children(children_, "all");
    }

    bool evaluate(EvalContext& ctx) const override {
        for (const auto& child : children_) {
            if (!child->evaluate(ctx)) return false;
        }
        return true;
    }

private:
    std::vector<ConditionPtr> children_;
};

class AnyCondition final : public Condition {
public:
    explicit AnyCondition(std::vector<ConditionPtr> children)
        : children_(std::move(children)) {
        if (children_.empty()) {
            throw std::invalid_argument("any condition requires at least one child");
        }
        validate_children(children_, "any");
    }

    bool evaluate(EvalContext& ctx) const override {
        for (const auto& child : children_) {
            if (child->evaluate(ctx)) return true;
        }
        return false;
    }

private:
    std::vector<ConditionPtr> children_;
};

class NotCondition final : public Condition {
public:
    explicit NotCondition(ConditionPtr child)
        : child_(std::move(child)) {
        if (!child_) {
            throw std::invalid_argument("not condition requires one child");
        }
    }

    bool evaluate(EvalContext& ctx) const override {
        return !child_->evaluate(ctx);
    }

private:
    ConditionPtr child_;
};

class ClassifierBandCondition final : public Condition {
public:
    ClassifierBandCondition(ClassifierPtr classifier,
                            std::optional<std::string> label,
                            std::optional<double> min_score,
                            std::optional<double> max_score)
        : classifier_(std::move(classifier)),
          label_(std::move(label)),
          min_score_(min_score),
          max_score_(max_score) {
        if (!classifier_) {
            throw std::invalid_argument("classifier condition requires a classifier");
        }
        if (!min_score_.has_value() && !max_score_.has_value()) {
            min_score_ = 0.5;
        }
        if (min_score_.has_value() && max_score_.has_value() && *min_score_ > *max_score_) {
            throw std::invalid_argument("classifier condition min_score cannot exceed max_score");
        }
    }

    bool evaluate(EvalContext& ctx) const override {
        const Score& score = score_for(ctx);

        std::optional<double> traced_score;
        bool result = false;
        if (!score.ok) {
            result = classifier_->on_error() == OnError::MatchTrue;
        } else {
            double value = selected_score(score);
            traced_score = value;
            result = in_band(value);
        }

        if (ctx.want_trace) {
            TraceEntry entry{"classifier:" + classifier_->id(), traced_score, result};
            if (label_.has_value()) {
                entry.label = *label_;
            }
            // The rationale explains the labels the classifier actually scored
            // (for the llm router: the single selected candidate). A band that
            // tests a different label must not carry it — otherwise the trace
            // attaches the winner's rationale to rejected candidates.
            const bool rationale_applies =
                !label_.has_value() || score.labels.count(*label_) > 0;
            if (score.ok && !score.rationale.empty() && rationale_applies) {
                entry.rationale = score.rationale;
            }
            if (!score.ok && !score.error.empty()) {
                entry.error = score.error;
            }
            entry.truncated = score.truncated;
            ctx.trace.push_back(std::move(entry));
        }
        return result;
    }

private:
    const Score& score_for(EvalContext& ctx) const {
        auto [it, inserted] = ctx.memo.try_emplace(classifier_->id());
        if (inserted) {
            try {
                it->second = classifier_->evaluate(
                    ClassifierContext{ctx.request, ctx.services, ctx.cost_services});
            } catch (const RouterResidencyConflictException&) {
                // Deliberately not converted to on_error: a residency conflict
                // says the classifier model cannot run on this hardware
                // alongside what is resident, which is a deterministic 409 for
                // the caller rather than a score the band can reason about.
                throw;
            } catch (const std::exception& e) {
                // Classifier implementations should return Score{ok=false}
                // rather than throw. Keep this catch as a permanent safety
                // net: model-backed services can fail in unexpected ways, and
                // routing must convert that to on_error rather than letting an
                // exception escape evaluation.
                LOG(WARNING, "Routing") << "Classifier '" << classifier_->id()
                                        << "' threw during evaluation: " << e.what()
                                        << std::endl;
                it->second = failed_score(e.what());
            } catch (...) {
                LOG(WARNING, "Routing") << "Classifier '" << classifier_->id()
                                        << "' threw an unknown exception during evaluation"
                                        << std::endl;
                it->second = failed_score("unknown exception");
            }
        }
        return it->second;
    }

    double selected_score(const Score& score) const {
        if (label_.has_value()) {
            return score.score_of(*label_);
        }
        if (classifier_->default_label().has_value()) {
            return score.score_of(*classifier_->default_label());
        }
        // Label-less classifiers (no declared labels) return a single score;
        // primary() reads that lone entry.
        return score.primary();
    }

    bool in_band(double value) const {
        if (min_score_.has_value() && value < *min_score_) return false;
        if (max_score_.has_value() && value > *max_score_) return false;
        return true;
    }

    ClassifierPtr classifier_;
    std::optional<std::string> label_;
    std::optional<double> min_score_;
    std::optional<double> max_score_;
};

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

// A backend that ignores the request's labels answers with its own head's label
// set. Accepting that would score every declared label 0.0, a confident miss
// that skips on_error instead of triggering it.
bool scores_exactly_declared(const Score& score, const std::vector<std::string>& labels) {
    const std::set<std::string> declared(labels.begin(), labels.end());
    if (score.labels.size() != declared.size()) return false;
    for (const auto& entry : score.labels) {
        if (!declared.count(entry.first)) return false;
    }
    return true;
}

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

// The `llm` router / L0(a) on-ramp. Runs a small chat model with the author's
// prompt plus a fixed response-contract suffix (listing the candidates), and
// requires a structured reply: a single JSON object
//   {"model": "<exact candidate name>", "rationale": "<one short sentence>"}
// The chosen candidate becomes the label (score 1.0) and the model's stated
// rationale is recorded in Score::rationale for the trace. Malformed JSON, a
// missing/unknown "model", or any extra prose yields an empty Score (ok=true,
// no labels): no identity rule fires and the engine fails open to
// default_model. A backend failure yields Score{ok=false} so the owning
// condition applies on_error.
class LlmClassifier final : public Classifier {
public:
    LlmClassifier(std::string id, std::string type, std::string model, std::string prompt,
                  OnError on_error, std::vector<std::string> labels,
                  std::optional<std::string> default_label,
                  bool expose_request_features)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          prompt_(std::move(prompt)),
          expose_request_features_(expose_request_features) {
        if (model_name_.empty()) {
            throw std::invalid_argument("llm classifier requires model");
        }
        if (prompt_.empty()) {
            throw std::invalid_argument("llm classifier requires prompt");
        }
        if (this->labels().empty()) {
            throw std::invalid_argument("llm classifier requires at least one label (candidate)");
        }
    }

    Score evaluate(const ClassifierContext& ctx) const override {
        if (!ctx.services.chat) {
            return failed_score();
        }
        std::string reply;
        try {
            reply = ctx.services.chat(model_name_, effective_prompt(),
                                      build_context_payload(ctx.request));
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (...) {
            return failed_score();
        }

        Score score;
        score.ok = true;

        const json parsed = parse_structured_reply(reply);
        if (!parsed.is_object() || parsed.size() != 2 ||
            !parsed.contains("model") || !parsed["model"].is_string() ||
            !parsed.contains("rationale") || !parsed["rationale"].is_string()) {
            // The backend only guarantees a JSON object. Lemonade owns the
            // portable protocol contract: exactly `model` and `rationale`, no
            // missing fields and no backend/model-invented extras. Invalid
            // replies fail open to default_model.
            return score;
        }
        const std::string rationale = trim_copy(parsed["rationale"].get<std::string>());
        if (rationale.empty()) {
            return score;
        }
        const std::string chosen = parsed["model"].get<std::string>();
        const std::string* label = match_label(chosen);
        if (label == nullptr) {
            // Unknown choice => same fail-open path.
            return score;
        }
        score.labels[*label] = 1.0;
        score.rationale = rationale;
        return score;
    }

private:
    // The user message handed to the judge: a structured JSON view of the
    // routing context — not just the latest text. has_tools/has_images are
    // only present when expose_request_features_ is set (see
    // effective_prompt below for which classifiers that is); when present, an
    // image-only request is visible as has_images=true with empty text and a
    // tool-bearing request as has_tools=true. chars and metadata are always
    // present regardless.
    //
    // History policy (explicit, per the frozen v1 RouteContext contract):
    // `text` is the LATEST USER TURN ONLY. RouteContext deliberately carries a
    // single turn so earlier assistant/system turns can't skew routing;
    // supplying more history to the router requires extending that contract
    // for all classifiers, which is out of scope for this classifier.
    std::string build_context_payload(const RouteContext& request) const {
        json metadata = json::object();
        for (const auto& [key, value] : request.metadata) {
            metadata[key] = value;
        }
        json payload = {
            {"text", request.input},
            {"chars", request.params.chars},
            {"metadata", std::move(metadata)},
        };
        // Withheld entirely (not just disclaimed) unless expose_request_features_
        // is set. When constructed through the policy parser this is only the
        // routing.router sugar's synthesized classifier; the make_classifier(s)
        // helpers default it to true for direct callers.
        if (expose_request_features_) {
            payload["has_tools"] = request.params.has_tools;
            payload["has_images"] = request.params.has_images;
        }
        return payload.dump();
    }

    // The author's prompt describes routing intent; the response contract —
    // input format, candidate vocabulary, and the required JSON shape — is
    // appended here so every llm router speaks the same protocol regardless
    // of authoring.
    //
    // has_tools/has_images reach the judge only when expose_request_features_
    // is set, which the parser sets true solely for the routing.router
    // sugar's synthesized classifier (#2789): it's the sole decision
    // mechanism, so it needs them directly (e.g. "use the vision model when
    // has_images"). An author-declared classifier always gets false — even
    // one composed alongside a deterministic has_tools/has_images rule
    // (risky-tool-calls-stay-local) would otherwise leak the same field into
    // its own judgment, recreating #2789. Compose the leaf in a rule instead
    // of trusting the judge to weigh it.
    std::string effective_prompt() const {
        std::string suffix;
        if (expose_request_features_) {
            suffix =
                "The user message is a JSON object describing the request to "
                "route: {\"text\": latest user turn only, \"has_tools\": "
                "whether the API call includes a non-empty tools parameter, "
                "\"has_images\": whether it includes image content, "
                "\"chars\": byte length of text, \"metadata\": caller routing "
                "hints}. has_tools and has_images describe the request's "
                "FORMAT, not its content: treat either as evidence of intent "
                "or risk only when the routing criteria above explicitly ask "
                "you to condition on tool or image presence; otherwise judge "
                "the request using \"text\" alone. You must choose exactly "
                "one of these models: ";
        } else {
            suffix =
                "The user message is a JSON object describing the request to "
                "route: {\"text\": latest user turn only, \"chars\": byte "
                "length of text, \"metadata\": caller routing hints}. Judge "
                "the request using \"text\" against the routing criteria "
                "above. You must choose exactly one of these models: ";
        }
        for (std::size_t i = 0; i < labels().size(); ++i) {
            if (i > 0) suffix += ", ";
            suffix += labels()[i];
        }
        suffix +=
            ". Respond with ONLY a JSON object of the form "
            "{\"model\": \"<one of the listed names>\", "
            "\"rationale\": \"<one short sentence>\"} and no other text.";
        return prompt_ + "\n\n" + suffix;
    }

    // Parse the model's reply into the structured-choice object. Strict: the
    // trimmed reply must be a JSON object. One leading/trailing ``` fence pair
    // is tolerated and stripped (instruction-tuned models often add it), but
    // the closing fence must END the reply — trailing prose after it violates
    // the "no other text" contract and rejects.
    static json parse_structured_reply(const std::string& reply) {
        std::string text = trim_copy(reply);
        if (text.rfind("```", 0) == 0) {
            const auto first_newline = text.find('\n');
            const auto last_fence = text.rfind("```");
            if (first_newline == std::string::npos || last_fence <= first_newline) {
                return json(nullptr);  // opening fence without a closing fence
            }
            if (!trim_copy(text.substr(last_fence + 3)).empty()) {
                return json(nullptr);  // text after the closing fence
            }
            text = trim_copy(text.substr(first_newline + 1, last_fence - first_newline - 1));
        }
        json parsed = json::parse(text, nullptr, /*allow_exceptions=*/false);
        return parsed.is_discarded() ? json(nullptr) : parsed;
    }

    // Which candidate did the model name? Exact match only, against the
    // structured "model" field. A substring fallback was rejected in review:
    // it can turn contradictory or negated answers into a valid route and
    // weakens the required invalid-choice fallback.
    const std::string* match_label(const std::string& chosen) const {
        for (const auto& label : labels()) {
            if (chosen == label) return &label;
        }
        return nullptr;
    }

private:
    std::string prompt_;
    bool expose_request_features_;
};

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

class SemanticSimilarityClassifier final : public Classifier {
public:
    // A named concept and its reference phrases. The concept name is the label
    // under which this concept's score is reported, aligning the output with the
    // `classifier` type's label -> score contract.
    using Concept = std::pair<std::string, std::vector<std::string>>;

    // A single embedding vector, the phrase embeddings for one concept, and the
    // per-concept reference embeddings for the whole classifier.
    using Embedding = std::vector<float>;
    using ConceptEmbeddings = std::vector<Embedding>;
    using ReferenceEmbeddings = std::vector<ConceptEmbeddings>;

    SemanticSimilarityClassifier(std::string id, std::string type, std::string model,
                                 std::vector<Concept> concepts, OnError on_error,
                                 std::vector<std::string> labels,
                                 std::optional<std::string> default_label)
        : Classifier(std::move(id), std::move(type), on_error, std::move(model),
                     std::move(labels), std::move(default_label)),
          concepts_(std::move(concepts)) {
        if (model_name_.empty()) {
            throw std::invalid_argument("semantic_similarity classifier requires model");
        }
        if (concepts_.empty()) {
            throw std::invalid_argument(
                "semantic_similarity classifier requires reference_phrases");
        }
    }

    // Embeds the input once and reports, per concept, the maximum cosine
    // similarity between the input and that concept's reference phrases. The
    // result is a label -> score map (one entry per concept), read back by a
    // condition exactly like a `classifier` score.
    Score evaluate(const ClassifierContext& ctx) const override {
        if (!ctx.services.embed) {
            return failed_score();
        }

        const ReferenceEmbeddings* references = nullptr;
        try {
            references = &reference_embeddings(ctx.services);
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (...) {
            return failed_score();
        }

        Embedding input_embedding;
        try {
            input_embedding = ctx.services.embed(model_name_, ctx.request.input);
        } catch (const RouterResidencyConflictException&) {
            throw;
        } catch (...) {
            return failed_score();
        }

        Score score;
        for (std::size_t i = 0; i < concepts_.size(); ++i) {
            // Cosine can be [-1,1] in principle, though embedding vectors are
            // usually non-negative; the running max starts at 0 and the result
            // is clamped into the [0,1] band contract.
            double max_cosine = 0.0;
            for (const auto& reference : (*references)[i]) {
                std::optional<double> cosine = cosine_similarity(input_embedding, reference);
                if (!cosine.has_value()) {
                    return failed_score();
                }
                max_cosine = (std::max)(max_cosine, *cosine);
            }
            score.labels[concepts_[i].first] = std::clamp(max_cosine, 0.0, 1.0);
        }
        score.ok = true;
        return score;
    }

private:
    // Embeds every reference phrase exactly once and caches the vectors on the
    // instance, grouped by concept. Classifiers are shared across concurrent
    // router requests, so the cache is guarded by a mutex.
    //
    // TODO: consider whether this should be done at construction time instead of
    // lazily on the first evaluate() call. The constructor already has the model
    // and reference phrases, so it could embed them immediately. The downside is
    // that it would require the ClassifierServices to be available at
    // construction time, which may not be the case in all contexts.
    const ReferenceEmbeddings& reference_embeddings(
        const ClassifierServices& services) const {
        std::lock_guard<std::mutex> lock(cache_mutex_);
        if (!cached_) {
            ReferenceEmbeddings embeddings;
            embeddings.reserve(concepts_.size());
            for (const auto& concept : concepts_) {
                ConceptEmbeddings phrase_embeddings;
                phrase_embeddings.reserve(concept.second.size());
                for (const auto& phrase : concept.second) {
                    phrase_embeddings.push_back(services.embed(model_name_, phrase));
                }
                embeddings.push_back(std::move(phrase_embeddings));
            }
            reference_embeddings_ = std::move(embeddings);
            cached_ = true;
        }
        return reference_embeddings_;
    }

    std::vector<Concept> concepts_;

    mutable std::mutex cache_mutex_;
    mutable bool cached_ = false;
    mutable ReferenceEmbeddings reference_embeddings_;
};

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

std::vector<SemanticSimilarityClassifier::Concept> parse_reference_phrases(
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
    std::vector<SemanticSimilarityClassifier::Concept> concepts;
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

std::vector<ConditionPtr> compile_children(const std::vector<MatchExpr>& children,
                                           const LeafFactory& leaf_factory,
                                           std::size_t depth);

ConditionPtr compile_match_expr_impl(const MatchExpr& expr,
                                     const LeafFactory& leaf_factory,
                                     std::size_t depth) {
    if (depth > kMaxMatchExprDepth) {
        throw std::invalid_argument("match expression nesting exceeds maximum depth");
    }

    switch (expr.op) {
        case MatchExpr::Op::Leaf: {
            if (!leaf_factory) {
                throw std::invalid_argument("leaf factory is required");
            }
            auto condition = leaf_factory(expr.leaf);
            if (!condition) {
                throw std::invalid_argument("leaf factory returned null condition");
            }
            return condition;
        }
        case MatchExpr::Op::All:
            if (expr.children.empty()) {
                throw std::invalid_argument("all expression requires at least one child");
            }
            return make_all_condition(compile_children(expr.children, leaf_factory, depth + 1));
        case MatchExpr::Op::Any:
            if (expr.children.empty()) {
                throw std::invalid_argument("any expression requires at least one child");
            }
            return make_any_condition(compile_children(expr.children, leaf_factory, depth + 1));
        case MatchExpr::Op::Not:
            if (expr.children.size() != 1) {
                throw std::invalid_argument("not expression requires exactly one child");
            }
            return make_not_condition(compile_match_expr_impl(expr.children[0], leaf_factory, depth + 1));
    }
    throw std::invalid_argument("unsupported match expression op");
}

std::vector<ConditionPtr> compile_children(const std::vector<MatchExpr>& children,
                                           const LeafFactory& leaf_factory,
                                           std::size_t depth) {
    std::vector<ConditionPtr> compiled;
    compiled.reserve(children.size());
    for (const auto& child : children) {
        compiled.push_back(compile_match_expr_impl(child, leaf_factory, depth));
    }
    return compiled;
}

// ---------------------------------------------------------------------------
// Deterministic leaf conditions (#2380)
//
// Pure CPU, no model, no tokenizer. Each implements one frozen v1 op exactly as
// pinned in route_policy.schema.json. Config is validated when the condition is
// built (the factory throws std::invalid_argument on malformed leaves); evaluate()
// never throws, so the engine's fail-open contract holds.
// ---------------------------------------------------------------------------

void trace_leaf(EvalContext& ctx, const char* name, bool result) {
    if (ctx.want_trace) {
        ctx.trace.push_back(TraceEntry{name, std::nullopt, result});
    }
}

// Frozen v1: case-insensitivity is an ASCII-only fold (locale-independent, no
// Unicode/ICU dependency). Bytes outside A-Z are left untouched.
std::string ascii_lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

bool is_ascii_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Frozen v1: a metadata value is "present" only if it carries at least one
// non-whitespace character. A missing, empty, or whitespace-only value is
// treated as absent (matches only exists:false), keeping exists consistent with
// the comma-split token model used by equals/any.
bool is_blank(const std::string& s) {
    for (char c : s) {
        if (!is_ascii_ws(c)) return false;
    }
    return true;
}

// Frozen v1 metadata decode: split on comma, trim ASCII whitespace from each
// token, drop empties. Scalar and comma-encoded list values decode uniformly.
std::set<std::string> decode_metadata_tokens(const std::string& value) {
    std::set<std::string> tokens;
    std::size_t start = 0;
    while (true) {
        std::size_t comma = value.find(',', start);
        std::size_t end = (comma == std::string::npos) ? value.size() : comma;
        std::size_t a = start;
        std::size_t b = end;
        while (a < b && is_ascii_ws(value[a])) ++a;
        while (b > a && is_ascii_ws(value[b - 1])) --b;
        if (b > a) {
            tokens.insert(value.substr(a, b - a));
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return tokens;
}

// Parse a metadata value as a number for the gte/lte comparators. Grammar is
// checked by hand rather than delegated to strtod/stod — optional sign,
// digits, an optional '.' with more digits, an optional exponent, nothing
// else — deliberately rejecting what strtod would otherwise silently accept
// (a hex float like "0x10", or "inf"/"nan" text). The conversion itself goes
// through an istringstream imbued with the classic (C) locale rather than
// stod, which is LC_NUMERIC-sensitive: under a comma-decimal locale, stod
// reads "." as a stray character and would silently truncate "3.5" to 3.0
// instead of parsing the full value. Leading/trailing whitespace both use
// is_ascii_ws, so the two ends are symmetric. A blank or non-conforming
// value is "no number here", not a parse error — a malformed value fails
// the comparator instead of throwing out of Condition::evaluate().
std::optional<double> parse_metadata_number(const std::string& s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && is_ascii_ws(s[a])) ++a;
    while (b > a && is_ascii_ws(s[b - 1])) --b;
    if (a == b) {
        return std::nullopt;
    }

    std::size_t i = a;
    if (s[i] == '+' || s[i] == '-') ++i;
    std::size_t digits_before = 0;
    while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++digits_before; }
    std::size_t digits_after = 0;
    if (i < b && s[i] == '.') {
        ++i;
        while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++digits_after; }
    }
    if (digits_before == 0 && digits_after == 0) {
        return std::nullopt;  // just a sign and/or a dot, no actual digits
    }
    if (i < b && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < b && (s[i] == '+' || s[i] == '-')) ++i;
        std::size_t exponent_digits = 0;
        while (i < b && s[i] >= '0' && s[i] <= '9') { ++i; ++exponent_digits; }
        if (exponent_digits == 0) {
            return std::nullopt;  // "e" with no exponent digits
        }
    }
    if (i != b) {
        return std::nullopt;  // trailing junk, e.g. hex's "x" or stray letters
    }

    std::istringstream iss(s.substr(a, b - a));
    iss.imbue(std::locale::classic());
    double value = 0.0;
    iss >> value;
    if (iss.fail() || !iss.eof() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

// keywords_any / keywords_all — case-insensitive substring over the input text.
class KeywordsCondition final : public Condition {
public:
    KeywordsCondition(std::vector<std::string> keywords, bool require_all)
        : require_all_(require_all) {
        keywords_lower_.reserve(keywords.size());
        for (auto& k : keywords) {
            keywords_lower_.push_back(ascii_lower(std::move(k)));
        }
    }

    bool evaluate(EvalContext& ctx) const override {
        // Fold the input at most once per request — it is constant within a
        // request and several keyword leaves may share it.
        if (!ctx.lowered_input.has_value()) {
            ctx.lowered_input = ascii_lower(ctx.request.input);
        }
        const std::string& haystack = *ctx.lowered_input;
        bool result = require_all_;
        for (const auto& needle : keywords_lower_) {
            const bool present = haystack.find(needle) != std::string::npos;
            if (require_all_ && !present) {
                result = false;
                break;
            }
            if (!require_all_ && present) {
                result = true;
                break;
            }
        }
        trace_leaf(ctx, require_all_ ? "keywords_all" : "keywords_any", result);
        return result;
    }

private:
    std::vector<std::string> keywords_lower_;
    bool require_all_;
};

// regex — ECMAScript dialect (std::regex), matched against the input text.
class RegexCondition final : public Condition {
public:
    explicit RegexCondition(const std::string& pattern)
        : regex_(pattern, std::regex::ECMAScript) {}

    bool evaluate(EvalContext& ctx) const override {
        // Even a well-formed pattern can take pathologically long on a very large
        // input. The load-time reject_catastrophic_regex check cannot bound that,
        // so cap the input fed to the engine: an input above the cap is treated as
        // a non-match (fail-safe) rather than risking a hung worker thread.
        constexpr std::size_t kRegexMaxInputBytes = 1u << 20;  // 1 MiB
        if (ctx.request.input.size() > kRegexMaxInputBytes) {
            trace_leaf(ctx, "regex", false);
            return false;
        }

        bool result = false;
        try {
            result = std::regex_search(ctx.request.input, regex_);
        } catch (const std::regex_error&) {
            // Catastrophic backtracking / stack overflow: fail the leaf rather
            // than let an exception escape evaluate(). std::regex's step limit is
            // implementation-defined (MSVC throws error_complexity here; libstdc++
            // / libc++ may not), so this is defense-in-depth behind the load-time
            // reject_catastrophic_regex check, not the primary guard.
            result = false;
        }
        trace_leaf(ctx, "regex", result);
        return result;
    }

private:
    std::regex regex_;
};

// Reject regex patterns prone to catastrophic backtracking (ReDoS) at policy
// load: an unbounded quantifier applied to a group that itself contains an
// unbounded quantifier — the (a+)+, (a*)*, (.*)+, (\d+){2,} family. std::regex
// is a backtracking engine with no portable step limit, and the matched input
// is untrusted end-user text, so a careless policy pattern is a denial-of-service
// vector. This catches the common nested-quantifier shapes before they reach the
// hot path; it is a mitigation, not a proof of linear time — alternation-overlap
// ReDoS such as (a|a)+ is not detected. A hard linear-time guarantee would need a
// non-backtracking engine (RE2), which — being a different dialect — would ship
// as a separately named op, never a redefinition of this ECMAScript one.
void reject_catastrophic_regex(const std::string& pattern) {
    struct GroupState {
        bool has_unbounded = false;  // an unbounded quantifier appears inside
    };
    std::vector<GroupState> stack;
    bool prev_closed_group = false;       // previous token closed a group
    bool closed_group_unbounded = false;  // ...and that group held an unbounded quantifier

    for (std::size_t i = 0; i < pattern.size(); ++i) {
        const char c = pattern[i];
        if (c == '\\') {  // escaped metacharacter — consume the next char literally
            ++i;
            prev_closed_group = false;
            continue;
        }
        if (c == '[') {  // character class — quantifier metacharacters are literal inside
            ++i;
            if (i < pattern.size() && pattern[i] == '^') ++i;
            if (i < pattern.size() && pattern[i] == ']') ++i;  // leading ] is literal
            while (i < pattern.size() && pattern[i] != ']') {
                if (pattern[i] == '\\') ++i;
                ++i;
            }
            prev_closed_group = false;
            continue;
        }
        if (c == '(') {
            stack.push_back(GroupState{});
            prev_closed_group = false;
            continue;
        }
        if (c == ')') {
            closed_group_unbounded = !stack.empty() && stack.back().has_unbounded;
            if (!stack.empty()) stack.pop_back();
            // A wrapper group must not hide its child's unbounded quantifier: an
            // unbounded inner group makes the enclosing group unbounded too, so a
            // later quantifier on the wrapper (e.g. ((a+))+) is still caught.
            if (closed_group_unbounded && !stack.empty()) {
                stack.back().has_unbounded = true;
            }
            prev_closed_group = true;
            continue;
        }

        bool unbounded_quant = false;
        if (c == '*' || c == '+') {
            unbounded_quant = true;
        } else if (c == '{') {  // {m,} is unbounded; {m} and {m,n} are bounded
            std::size_t j = i + 1;
            std::string inner;
            while (j < pattern.size() && pattern[j] != '}') inner += pattern[j++];
            const std::size_t comma = inner.find(',');
            if (comma != std::string::npos && comma + 1 >= inner.size()) {
                unbounded_quant = true;
            }
            i = j;  // advance past the brace expression (loop's ++i steps over '}')
        }

        if (unbounded_quant) {
            if (prev_closed_group && closed_group_unbounded) {
                throw std::invalid_argument(
                    "regex pattern is prone to catastrophic backtracking (nested "
                    "unbounded quantifier such as (X+)+); rewrite to avoid the nesting");
            }
            if (!stack.empty()) stack.back().has_unbounded = true;
        }
        prev_closed_group = false;
    }
}

// min_chars / max_chars — inclusive bound on routing-input length in UTF-8
// bytes — and min_total_chars / max_total_chars, the same bound over every text
// part the request carries.
class CharsCondition final : public Condition {
public:
    enum class Bound { Min, Max };
    enum class Source { Input, Total };

    CharsCondition(std::size_t threshold, Bound bound, Source source = Source::Input)
        : threshold_(threshold), bound_(bound), source_(source) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = source_ == Source::Input ? ctx.request.params.chars
                                                       : ctx.request.params.total_chars;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, op_name(), result);
        return result;
    }

private:
    const char* op_name() const {
        if (source_ == Source::Input) {
            return bound_ == Bound::Min ? "min_chars" : "max_chars";
        }
        return bound_ == Bound::Min ? "min_total_chars" : "max_total_chars";
    }

    std::size_t threshold_;
    Bound bound_;
    Source source_;
};

// min_turns / max_turns — inclusive bound on conversation depth
// (params.turn_count: user-role turns in messages/input, harness-agnostic).
class TurnCountCondition final : public Condition {
public:
    enum class Bound { Min, Max };

    TurnCountCondition(std::size_t threshold, Bound bound)
        : threshold_(threshold), bound_(bound) {}

    bool evaluate(EvalContext& ctx) const override {
        const std::size_t n = ctx.request.params.turn_count;
        const bool result =
            bound_ == Bound::Min ? (n >= threshold_) : (n <= threshold_);
        trace_leaf(ctx, bound_ == Bound::Min ? "min_turns" : "max_turns", result);
        return result;
    }

private:
    std::size_t threshold_;
    Bound bound_;
};

// has_tools / has_images — boolean request feature equals the authored value.
class BoolFeatureCondition final : public Condition {
public:
    enum class Feature { Tools, Images };

    BoolFeatureCondition(Feature feature, bool expected)
        : feature_(feature), expected_(expected) {}

    bool evaluate(EvalContext& ctx) const override {
        const bool actual = feature_ == Feature::Tools ? ctx.request.params.has_tools
                                                       : ctx.request.params.has_images;
        const bool result = actual == expected_;
        trace_leaf(ctx, feature_ == Feature::Tools ? "has_tools" : "has_images", result);
        return result;
    }

private:
    Feature feature_;
    bool expected_;
};

// metadata — match a caller-supplied metadata key via exactly one comparator.
// Frozen v1: case-sensitive; a missing/empty value matches only exists:false.
// gte/lte read the value as a caller-precomputed number (e.g. a harness's own
// tool_error_streak count) — a missing or non-numeric value never matches,
// same "absent counts as no match" posture as equals/any.
class MetadataCondition final : public Condition {
public:
    enum class Comparator { Equals, Any, Exists, Gte, Lte };

    MetadataCondition(std::string key, Comparator cmp, std::string equals_value,
                      std::set<std::string> any_tokens, bool exists_expected,
                      double threshold = 0.0)
        : key_(std::move(key)), cmp_(cmp), equals_value_(std::move(equals_value)),
          any_tokens_(std::move(any_tokens)), exists_expected_(exists_expected),
          threshold_(threshold) {}

    bool evaluate(EvalContext& ctx) const override {
        auto it = ctx.request.metadata.find(key_);
        const bool present = it != ctx.request.metadata.end() && !is_blank(it->second);
        bool result = false;
        switch (cmp_) {
            case Comparator::Exists:
                result = (present == exists_expected_);
                break;
            case Comparator::Equals:
                result = present && it->second == equals_value_;
                break;
            case Comparator::Any:
                if (present) {
                    for (const auto& token : decode_metadata_tokens(it->second)) {
                        if (any_tokens_.count(token) != 0) {
                            result = true;
                            break;
                        }
                    }
                }
                break;
            case Comparator::Gte:
            case Comparator::Lte:
                if (present) {
                    std::optional<double> value = parse_metadata_number(it->second);
                    if (value.has_value()) {
                        result = cmp_ == Comparator::Gte ? (*value >= threshold_)
                                                          : (*value <= threshold_);
                    }
                }
                break;
        }
        trace_leaf(ctx, "metadata", result);
        return result;
    }

private:
    std::string key_;
    Comparator cmp_;
    std::string equals_value_;
    std::set<std::string> any_tokens_;
    bool exists_expected_;
    double threshold_;
};

// -- factory-side validation helpers ----------------------------------------

ConditionPtr build_keywords(const json& arr, bool require_all, const char* op) {
    if (!arr.is_array() || arr.empty()) {
        throw std::invalid_argument(std::string(op) +
                                    " requires a non-empty array of strings");
    }
    std::vector<std::string> keywords;
    keywords.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_string() || item.get<std::string>().empty()) {
            throw std::invalid_argument(std::string(op) +
                                        " items must be non-empty strings");
        }
        keywords.push_back(item.get<std::string>());
    }
    return std::make_shared<KeywordsCondition>(std::move(keywords), require_all);
}

// Parsed JSON stores non-negative integers as unsigned, and one above LLONG_MAX
// would wrap negative as long long, so bounds are read as unsigned.
std::size_t non_negative_bound(const json& value, const char* op) {
    const bool non_negative = value.is_number_unsigned() ||
                              (value.is_number_integer() && value.get<long long>() >= 0);
    if (!non_negative) {
        throw std::invalid_argument(std::string(op) +
                                    " requires a non-negative integer");
    }
    return static_cast<std::size_t>(value.get<std::uint64_t>());
}

ConditionPtr build_chars(const json& value, CharsCondition::Bound bound,
                         CharsCondition::Source source, const char* op) {
    return std::make_shared<CharsCondition>(non_negative_bound(value, op), bound, source);
}

ConditionPtr build_turns(const json& value, TurnCountCondition::Bound bound, const char* op) {
    return std::make_shared<TurnCountCondition>(non_negative_bound(value, op), bound);
}

ConditionPtr build_bool_feature(const json& value, BoolFeatureCondition::Feature feature,
                                const char* op) {
    if (!value.is_boolean()) {
        throw std::invalid_argument(std::string(op) + " requires a boolean");
    }
    return std::make_shared<BoolFeatureCondition>(feature, value.get<bool>());
}

ConditionPtr build_metadata(const json& spec) {
    if (!spec.is_object()) {
        throw std::invalid_argument("metadata requires an object");
    }
    if (!spec.contains("key") || !spec["key"].is_string() ||
        spec["key"].get<std::string>().empty()) {
        throw std::invalid_argument("metadata requires a non-empty string 'key'");
    }
    const std::string key = spec["key"].get<std::string>();

    const int comparators = static_cast<int>(spec.contains("equals")) +
                            static_cast<int>(spec.contains("any")) +
                            static_cast<int>(spec.contains("exists")) +
                            static_cast<int>(spec.contains("gte")) +
                            static_cast<int>(spec.contains("lte"));
    if (comparators != 1) {
        throw std::invalid_argument(
            "metadata requires exactly one comparator (equals/any/exists/gte/lte)");
    }

    if (spec.contains("equals")) {
        if (!spec["equals"].is_string()) {
            throw std::invalid_argument("metadata 'equals' must be a string");
        }
        return std::make_shared<MetadataCondition>(
            key, MetadataCondition::Comparator::Equals, spec["equals"].get<std::string>(),
            std::set<std::string>{}, false);
    }
    if (spec.contains("any")) {
        const json& arr = spec["any"];
        if (!arr.is_array() || arr.empty()) {
            throw std::invalid_argument(
                "metadata 'any' must be a non-empty array of strings");
        }
        std::set<std::string> tokens;
        for (const auto& item : arr) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                throw std::invalid_argument(
                    "metadata 'any' items must be non-empty strings");
            }
            tokens.insert(item.get<std::string>());
        }
        return std::make_shared<MetadataCondition>(
            key, MetadataCondition::Comparator::Any, std::string{}, std::move(tokens),
            false);
    }
    if (spec.contains("gte") || spec.contains("lte")) {
        const bool is_gte = spec.contains("gte");
        const json& value = spec[is_gte ? "gte" : "lte"];
        if (!value.is_number()) {
            throw std::invalid_argument(
                std::string("metadata '") + (is_gte ? "gte" : "lte") + "' must be a number");
        }
        if (!std::isfinite(value.get<double>())) {
            throw std::invalid_argument(
                std::string("metadata '") + (is_gte ? "gte" : "lte") +
                "' must be a finite number");
        }
        return std::make_shared<MetadataCondition>(
            key, is_gte ? MetadataCondition::Comparator::Gte : MetadataCondition::Comparator::Lte,
            std::string{}, std::set<std::string>{}, false, value.get<double>());
    }
    if (!spec["exists"].is_boolean()) {
        throw std::invalid_argument("metadata 'exists' must be a boolean");
    }
    return std::make_shared<MetadataCondition>(
        key, MetadataCondition::Comparator::Exists, std::string{},
        std::set<std::string>{}, spec["exists"].get<bool>());
}

} // namespace

ConditionPtr make_all_condition(std::vector<ConditionPtr> children) {
    return std::make_shared<AllCondition>(std::move(children));
}

ConditionPtr make_any_condition(std::vector<ConditionPtr> children) {
    return std::make_shared<AnyCondition>(std::move(children));
}

ConditionPtr make_not_condition(ConditionPtr child) {
    return std::make_shared<NotCondition>(std::move(child));
}

ConditionPtr make_classifier_band_condition(ClassifierPtr classifier,
                                            std::optional<std::string> label,
                                            std::optional<double> min_score,
                                            std::optional<double> max_score) {
    return std::make_shared<ClassifierBandCondition>(
        std::move(classifier), std::move(label), min_score, max_score);
}

ConditionPtr compile_match_expr(const MatchExpr& expr, const LeafFactory& leaf_factory) {
    return compile_match_expr_impl(expr, leaf_factory, 0);
}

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
        return std::make_shared<ModelClassifier>(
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
        return std::make_shared<ZeroShotClassifier>(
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
        return std::make_shared<SystemOneClassifier>(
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
        std::vector<SemanticSimilarityClassifier::Concept> concepts =
            parse_reference_phrases(config, id);
        std::vector<std::string> labels;
        labels.reserve(concepts.size());
        for (const auto& concept : concepts) {
            labels.push_back(concept.first);
        }
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<SemanticSimilarityClassifier>(
            id, type, config.value("model", ""), std::move(concepts), on_error,
            std::move(labels), std::move(default_label));
    }

    if (type == "llm") {
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<LlmClassifier>(
            id, type, config.value("model", ""), config.value("prompt", ""),
            on_error, std::move(labels), std::move(default_label),
            expose_request_features);
    }

    if (type == "cost") {
        std::vector<std::string> labels = parse_labels(config, id);
        std::optional<std::string> default_label = parse_default_label(config, labels, id);
        return std::make_shared<CostClassifier>(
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

LeafFactory make_leaf_factory(const std::map<std::string, ClassifierPtr>& classifiers,
                              NamedLeafFactories deterministic_factories) {
    return [classifiers, deterministic_factories = std::move(deterministic_factories)](
               const json& leaf) -> ConditionPtr {
        if (!leaf.is_object()) {
            throw std::invalid_argument("leaf condition must be an object");
        }

        std::vector<ConditionPtr> conditions;
        if (leaf.contains("classifier")) {
            if (!leaf["classifier"].is_string() || leaf["classifier"].get<std::string>().empty()) {
                throw std::invalid_argument("classifier leaf requires non-empty classifier id");
            }
            const std::string id = leaf["classifier"].get<std::string>();
            auto classifier_it = classifiers.find(id);
            if (classifier_it == classifiers.end()) {
                throw std::invalid_argument("unknown classifier reference: " + id);
            }
            const auto& classifier = classifier_it->second;

            std::optional<std::string> label;
            if (leaf.contains("label")) {
                if (!leaf["label"].is_string() || leaf["label"].get<std::string>().empty()) {
                    throw std::invalid_argument("classifier leaf label must be a non-empty string");
                }
                label = leaf["label"].get<std::string>();
                const auto& labels = classifier->labels();
                if (labels.empty() ||
                    std::find(labels.begin(), labels.end(), *label) == labels.end()) {
                    throw std::invalid_argument("classifier '" + id + "' has no label: " + *label);
                }
            } else if (!classifier->labels().empty() && !classifier->default_label().has_value()) {
                throw std::invalid_argument(
                    "classifier leaf omits label but classifier has no default_label: " + id);
            }

            std::optional<double> min_score;
            std::optional<double> max_score;
            if (leaf.contains("min_score")) {
                if (!leaf["min_score"].is_number()) {
                    throw std::invalid_argument("classifier leaf min_score must be numeric");
                }
                min_score = leaf["min_score"].get<double>();
            }
            if (leaf.contains("max_score")) {
                if (!leaf["max_score"].is_number()) {
                    throw std::invalid_argument("classifier leaf max_score must be numeric");
                }
                max_score = leaf["max_score"].get<double>();
            }
            conditions.push_back(
                make_classifier_band_condition(classifier, label, min_score, max_score));
        } else {
            for (const char* classifier_only : {"label", "min_score", "max_score"}) {
                if (leaf.contains(classifier_only)) {
                    throw std::invalid_argument(
                        std::string("classifier leaf field requires classifier: ") + classifier_only);
                }
            }
        }

        for (const auto& [key, factory] : deterministic_factories) {
            if (!leaf.contains(key)) continue;
            if (!factory) {
                throw std::invalid_argument("deterministic leaf factory is null: " + key);
            }
            json single = json::object();
            single[key] = leaf.at(key);
            auto condition = factory(single);
            if (!condition) {
                throw std::invalid_argument("deterministic leaf factory returned null: " + key);
            }
            conditions.push_back(std::move(condition));
        }

        if (conditions.empty()) {
            throw std::invalid_argument("unknown leaf condition");
        }
        if (conditions.size() == 1) {
            return conditions.front();
        }
        return make_all_condition(std::move(conditions));
    };
}

NamedLeafFactories make_deterministic_leaf_factories() {
    NamedLeafFactories factories;

    factories["keywords_any"] = [](const json& leaf) -> ConditionPtr {
        return build_keywords(leaf.at("keywords_any"), /*require_all=*/false, "keywords_any");
    };
    factories["keywords_all"] = [](const json& leaf) -> ConditionPtr {
        return build_keywords(leaf.at("keywords_all"), /*require_all=*/true, "keywords_all");
    };
    factories["regex"] = [](const json& leaf) -> ConditionPtr {
        const json& value = leaf.at("regex");
        if (!value.is_string()) {
            throw std::invalid_argument("regex requires a string pattern");
        }
        const std::string pattern = value.get<std::string>();
        if (pattern.empty()) {
            throw std::invalid_argument(
                "regex pattern must be non-empty (an empty pattern matches everything)");
        }
        reject_catastrophic_regex(pattern);
        try {
            return std::make_shared<RegexCondition>(pattern);
        } catch (const std::regex_error& e) {
            throw std::invalid_argument(
                std::string("regex pattern is not valid ECMAScript: ") + e.what());
        }
    };
    factories["min_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Input, "min_chars");
    };
    factories["max_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Input, "max_chars");
    };
    factories["min_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("min_total_chars"), CharsCondition::Bound::Min,
                           CharsCondition::Source::Total, "min_total_chars");
    };
    factories["max_total_chars"] = [](const json& leaf) -> ConditionPtr {
        return build_chars(leaf.at("max_total_chars"), CharsCondition::Bound::Max,
                           CharsCondition::Source::Total, "max_total_chars");
    };
    factories["min_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("min_turns"), TurnCountCondition::Bound::Min, "min_turns");
    };
    factories["max_turns"] = [](const json& leaf) -> ConditionPtr {
        return build_turns(leaf.at("max_turns"), TurnCountCondition::Bound::Max, "max_turns");
    };
    factories["has_tools"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_tools"), BoolFeatureCondition::Feature::Tools,
                                  "has_tools");
    };
    factories["has_images"] = [](const json& leaf) -> ConditionPtr {
        return build_bool_feature(leaf.at("has_images"), BoolFeatureCondition::Feature::Images,
                                  "has_images");
    };
    factories["metadata"] = [](const json& leaf) -> ConditionPtr {
        return build_metadata(leaf.at("metadata"));
    };

    return factories;
}

namespace {

// Best-effort: cost_of is caller-injected and must never make route() throw,
// so any exception here is logged and swallowed rather than propagated. Also
// leaves an author-set outputs["estimated_cost"] alone rather than clobbering it.
// WARNING for a throwing candidate is emitted at most once per process to avoid
// hot-path log spam when one model persistently fails cost lookup.
void attach_estimated_cost(Decision& decision, const CostServices& cost_services) {
    if (!cost_services.cost_of || decision.outputs.contains("estimated_cost")) {
        return;
    }
    CostInfo info;
    try {
        info = cost_services.cost_of(decision.route_to);
    } catch (const std::exception& e) {
        log_cost_of_failure_once(decision.route_to, e.what());
        return;
    } catch (...) {
        log_cost_of_failure_once(decision.route_to, "unknown exception");
        return;
    }
    json estimated = info.to_json();
    if (!estimated.empty()) {
        decision.outputs["estimated_cost"] = std::move(estimated);
    }
}

} // namespace

RoutingPolicyEngine::RoutingPolicyEngine(RoutePolicy policy, ClassifierServices services,
                                         CostServices cost_services)
    : policy_(std::move(policy)),
      services_(std::move(services)),
      cost_services_(std::move(cost_services)) {
    // Compile every rule's match expression once, at construction, so route()
    // does pure tree-walking on immutable state. Classifier leaves resolve
    // against policy_.classifiers; deterministic leaf types (keywords/regex/
    // min_chars/has_*/metadata) plug in via make_deterministic_leaf_factories().
    LeafFactory leaf_factory =
        make_leaf_factory(policy_.classifiers, make_deterministic_leaf_factories());
    compiled_rules_.reserve(policy_.rules.size());
    for (const auto& rule : policy_.rules) {
        compiled_rules_.push_back(compile_match_expr(rule.match, leaf_factory));
    }
}

Decision RoutingPolicyEngine::route(const RouteContext& ctx, bool want_trace) const {
    return route(ctx, want_trace, services_, cost_services_);
}

Decision RoutingPolicyEngine::route(const RouteContext& ctx, bool want_trace,
                                    const ClassifierServices& services,
                                    const CostServices& cost_services) const {
    // Any request reaching the engine is at least one turn. build_route_context
    // floors that, but route() is also callable with a context built by hand,
    // and a zero left there would make min_turns: 1 fail and max_turns: 1 match.
    // The floor cannot live on the field's default: build_route_context counts
    // user turns by incrementing it, so a non-zero default would overcount by
    // one on every request. Copy only when the floor actually applies.
    RouteContext floored;
    const RouteContext* request = &ctx;
    if (ctx.params.turn_count == 0) {
        floored = ctx;
        floored.params.turn_count = 1;
        request = &floored;
    }

    EvalContext eval{*request, services, want_trace, {}, {}, {}, cost_services};

    // First-match-wins over the compiled rules. A classifier-level quality
    // failure is already absorbed upstream by ClassifierBandCondition
    // (Score::ok + the band's on_error), so this catch is only a last-resort
    // guard: any unexpected throw fails the whole request open to default_model
    // rather than escaping route().
    try {
        for (std::size_t i = 0; i < compiled_rules_.size(); ++i) {
            if (compiled_rules_[i]->evaluate(eval)) {
                Decision decision(policy_.rules[i], want_trace, std::move(eval.trace));
                attach_estimated_cost(decision, cost_services);
                return decision;
            }
        }
    } catch (const RouterResidencyConflictException&) {
        throw;
    } catch (const std::exception& e) {
        LOG(WARNING, "Routing") << "Routing policy evaluation threw; failing open to '"
                                << policy_.default_model << "': " << e.what() << std::endl;
    } catch (...) {
        LOG(WARNING, "Routing") << "Routing policy evaluation threw an unknown exception; "
                                << "failing open to '" << policy_.default_model << "'"
                                << std::endl;
    }

    Decision decision(policy_.default_model, want_trace, std::move(eval.trace));
    attach_estimated_cost(decision, cost_services);
    return decision;
}

} // namespace lemon
