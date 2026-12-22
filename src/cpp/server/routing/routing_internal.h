#pragma once

#include "lemon/routing_policy.h"
#include "lemon/routing_policy_parser.h"

#include <atomic>
#include <cstddef>
#include <functional>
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

void trace_leaf(EvalContext& ctx, const char* name, bool result);
std::size_t non_negative_bound(const json& value, const char* op);
void add_keywords_factories(NamedLeafFactories& factories);
void add_regex_factories(NamedLeafFactories& factories);
void add_chars_factories(NamedLeafFactories& factories);
void add_turns_factories(NamedLeafFactories& factories);
void add_request_features_factories(NamedLeafFactories& factories);
void add_metadata_factories(NamedLeafFactories& factories);

// The fields make_classifier() reads for every type, before it knows the type.
struct ClassifierCommon {
    std::string id;
    std::string type;
    OnError on_error;
    OnTruncation on_truncation;
    bool expose_request_features;
};

// What the parser knows about a classifier's model. `model_type` is empty when the
// caller gave no type resolver: /v1/routing/validate skips model checks on purpose.
struct ModelCheck {
    const json& entry;
    const std::string& path;
    const std::string& original;
    const std::string& resolved;
    const std::string& type;
    std::optional<ModelType> model_type;
    const RoutingPolicyParseOptions& options;
};

// One classifier type. `create` checks the keys that only this type has and builds it.
struct ClassifierTypeDescriptor {
    std::string type;
    std::function<ClassifierPtr(const json& config, const ClassifierCommon& common)> create;
    // Whether the type reads a token window, so `on_truncation` applies to it.
    bool reads_token_window = false;
    // Throws when the model cannot serve this type. Empty: no model rules.
    std::function<void(const ModelCheck& check)> check_model;
};

// The registry is an explicit list (classifier_registry.cpp) rather than
// self-registering objects, which a linker can drop from a static library.
const std::vector<ClassifierTypeDescriptor>& classifier_types();
const ClassifierTypeDescriptor* find_classifier_type(const std::string& type);
// Names the schema allows that no type implements yet.
const std::vector<std::string>& reserved_classifier_types();

ClassifierTypeDescriptor model_classifier_type();
ClassifierTypeDescriptor zero_shot_classifier_type();
ClassifierTypeDescriptor systemone_classifier_type();
ClassifierTypeDescriptor semantic_similarity_classifier_type();
ClassifierTypeDescriptor llm_classifier_type();
ClassifierTypeDescriptor cost_classifier_type();

std::vector<std::string> parse_labels(const json& config, const std::string& id);
std::optional<std::string> parse_default_label(const json& config,
                                               const std::vector<std::string>& labels,
                                               const std::string& id);

} // namespace routing_internal
} // namespace lemon
