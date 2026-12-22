#pragma once

#include "lemon/routing_policy.h"

#include <atomic>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Shared by the routing engine sources in this folder only. The engine's
// public contract is lemon/routing_policy.h.
namespace lemon {
namespace routing_internal {

Score failed_score();
Score failed_score(std::string reason);
void log_cost_of_failure_once(const std::string& candidate, const char* detail);
bool rate_limited(std::atomic<unsigned long long>& counter,
                  std::atomic<long long>& last_log_s, unsigned long long& n);
void log_classifier_failure(const std::string& type, const std::string& id,
                            const std::string& model, const std::string& reason,
                            std::atomic<unsigned long long>& counter,
                            std::atomic<long long>& last_log_s);
void log_truncated_score_used(const std::string& type, const std::string& id,
                              const std::string& model,
                              std::atomic<unsigned long long>& counter,
                              std::atomic<long long>& last_log_s);
void apply_on_truncation(Score& score, OnTruncation on_truncation,
                         const std::string& type, const std::string& id,
                         const std::string& model,
                         std::atomic<unsigned long long>& truncated_scores,
                         std::atomic<long long>& last_truncation_log_s);
bool scores_exactly_declared(const Score& score, const std::vector<std::string>& labels);

using SemanticConcept = std::pair<std::string, std::vector<std::string>>;

ClassifierPtr make_model_classifier(std::string id,
                                    std::string type,
                                    std::string model,
                                    OnError on_error,
                                    std::vector<std::string> labels,
                                    std::optional<std::string> default_label,
                                    OnTruncation on_truncation);
ClassifierPtr make_zero_shot_classifier(std::string id,
                                        std::string type,
                                        std::string model,
                                        OnError on_error,
                                        std::vector<std::string> labels,
                                        std::optional<std::string> default_label,
                                        OnTruncation on_truncation);
ClassifierPtr make_systemone_classifier(std::string id,
                                        std::string type,
                                        std::string model,
                                        OnError on_error,
                                        std::vector<std::string> labels,
                                        std::optional<std::string> default_label,
                                        nlohmann::ordered_json question,
                                        OnTruncation on_truncation);
ClassifierPtr make_llm_classifier(std::string id,
                                  std::string type,
                                  std::string model,
                                  std::string prompt,
                                  OnError on_error,
                                  std::vector<std::string> labels,
                                  std::optional<std::string> default_label,
                                  bool expose_request_features);
ClassifierPtr make_cost_classifier(std::string id,
                                   std::string type,
                                   OnError on_error,
                                   std::vector<std::string> labels,
                                   std::optional<std::string> default_label);
ClassifierPtr make_semantic_similarity_classifier(std::string id,
                                                  std::string type,
                                                  std::string model,
                                                  std::vector<SemanticConcept> concepts,
                                                  OnError on_error,
                                                  std::vector<std::string> labels,
                                                  std::optional<std::string> default_label);

} // namespace routing_internal
} // namespace lemon
