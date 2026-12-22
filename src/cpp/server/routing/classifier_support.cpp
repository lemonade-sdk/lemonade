#include "lemon/routing_policy.h"
#include "routing_internal.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <set>
#include <utility>
#include <vector>
#include <lemon/utils/aixlog.hpp>

namespace lemon {

namespace routing_internal {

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

} // namespace routing_internal

} // namespace lemon
