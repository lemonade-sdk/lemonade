#pragma once

#include <lemon/gguf_capabilities.h>
#include <lemon/model_types.h>
#include <lemon/recipe_options.h>

#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace lemon {

// Parsed collection.router routing policy (defined in routing_policy.h). Only
// forward-declared here so this widely-included header stays light; ModelInfo
// holds it behind a shared_ptr, which supports incomplete types.
struct RoutePolicy;

/// Metadata extracted from a GGUF file's KV header.
///
/// Stored inside ModelInfo for llama.cpp models so that auto-tune and other
/// subsystems can estimate KV-cache pressure and clamp context size.
///
/// Arrays that vary per-block (head_count_kv_per_layer, sliding_window_pattern)
/// are stored as-is so that downstream code can perform precise per-layer
/// computations (e.g. distinguishing SWA-layer head counts from full-layer
/// head counts).  Scalar convenience fields (head_count_kv, swa_layer_count)
/// are derived from the raw arrays after the header pass completes.
struct GgufMetadata {
    std::string architecture;
    int64_t context_length = 0;
    int64_t block_count = 0;
    int64_t embedding_length = 0;
    int64_t head_count_kv = 0;       // total across all blocks (derived)
    int64_t head_count = 0;          // attention heads (for llama.cpp's default K/V dimensions)
    int64_t key_length = 0;
    int64_t value_length = 0;
    int64_t sliding_window = 0;
    int64_t key_length_swa = 0;      // optional SWA-specific K dimension
    int64_t value_length_swa = 0;    // optional SWA-specific V dimension
    int64_t swa_layer_count = 0;     // layers with sliding-window attention (derived)
    int64_t full_attention_interval = 0; // hybrid recurrent state is not ordinary KV
    int64_t shared_kv_layers = 0;    // Gemma 4 virtual/reusing KV layers
    // A malformed explicitly provided pattern must not be replaced by defaults.
    bool sliding_window_pattern_present = false;
    bool sliding_window_pattern_valid = true;
    bool bounded_swa_metadata_valid = true; // malformed explicit SWA/KV fields disable optimization
    bool sliding_window_pattern_scalar_present = false;
    int64_t sliding_window_pattern_period = 0;
    bool causal_attention = true;    // "<arch>.attention.causal"; false for encoders
    std::string decision_type;       // "<arch>.decision.type"; set only on SystemOne decision models
    int64_t decision_max_head_tokens = 0; // "<arch>.decision.max_head_tokens": question + options (laya)
    GgufCapabilities caps;

    // ── Raw per-layer arrays (stored as read from GGUF) ───────────────
    // Populated when the GGUF field is an array.  Empty when the field is
    // a scalar (in which case the scalar is repeated for every block).
    std::vector<int64_t> head_count_kv_per_layer;
    std::vector<bool> sliding_window_pattern;

    // Transient scalar held when head_count_kv GGUF field is a scalar.
    // Converted to head_count_kv_per_layer in post-loop validation.
    int64_t head_count_kv_scalar = 0;
};

struct ModelInfo {
    std::string model_name;
    std::map<std::string, std::string> checkpoints;
    std::map<std::string, std::string> resolved_paths; // Absolute path to model file/directory on disk
    std::string recipe;
    std::vector<std::string> labels;
    std::vector<std::string> components;
    std::vector<std::string> input_aliases;  // Names accepted in requests but hidden from /models
    bool suggested = false;
    std::string source;  // Local origin: local_upload/local_path/extra_models_dir
    std::string registry_source;  // Remote registry: huggingface/modelscope; empty when unpinned
    // A by-name source choice is valid only under the default that selected it.
    std::string pull_source_default;
    bool downloaded = false;     // Whether model is downloaded and available
    bool update_available = false; // Whether a newer remote-registry version exists
    std::optional<bool> auto_update = std::nullopt; // Optional per-model auto-update override
    double size = 0.0;   // Model size in GB
    // Resident working set for a streaming backend; 0 = filter on full `size`.
    // See streaming_working_set_gb() / filter_for_host.
    double min_resident_gb = 0.0;
    int64_t max_context_window = 0;  // Static model-supported text context, when known
    int64_t max_output_tokens = 0;    // Static model-supported completion/output token limit, when known

    // GGUF architecture metadata (populated for llamacpp models, used for auto ctx_size)
    GgufMetadata gguf;
    RecipeOptions recipe_options;

    // Multi-model support fields
    ModelType type = ModelType::LLM;      // Model type for LRU cache management
    DeviceType device = DEVICE_NONE;      // Target device(s) for this model

    // Per-collection system prompt template (collection.omni models only).
    // When non-empty, overrides the global default in toolDefinitions.json.
    // Stays a template — {tool_list} / {tool_guidance} are substituted at runtime.
    std::string system_prompt;

    // Cloud offload (for "cloud" recipe). Names the provider to dispatch to
    // (e.g., "fireworks"). Empty for non-cloud recipes.
    std::string cloud_provider;
    // Per-token price in USD per 1,000,000 tokens, when the provider reports it
    // (OpenRouter, Together). <0 means unknown (e.g. Fireworks doesn't publish
    // pricing in /v1/models). Surfaced on /v1/models for display, and (when a
    // collection.router policy is evaluated) attached to the decision as
    // illustrative outputs.estimated_cost — not a billing figure.
    double cost_input_per_million = -1.0;
    double cost_output_per_million = -1.0;
    // Reasoning effort tiers the provider reports for this model (e.g. "low",
    // "medium", "high"), normalised to lowercase. Empty when the provider
    // doesn't report them. Cloud models only. Named for the LiteLLM
    // model_info key and the reasoning API's effort-levels key.
    std::vector<std::string> reasoning_effort_levels;
    // Input/output modalities reported by the provider (e.g. input ["text",
    // "image"], output ["text"]), or derived from the vision label (input
    // ["text", "image"]) when no list was reported. Empty when unknown.
    // Cloud models only.
    std::vector<std::string> input_modalities;
    std::vector<std::string> output_modalities;
    // Whether a modality list was reported for each direction at all — an
    // explicitly reported empty list is a decision (and is emitted as []),
    // while an unknown one is omitted. Cloud models only; false for local
    // models and entries that never went through cloud discovery.
    bool input_modalities_reported = false;
    bool output_modalities_reported = false;
    // Whether the provider reports the model accepts a "temperature"
    // parameter. nullopt when the provider reports no parameter metadata at
    // all — false and not-reported stay distinguishable for consumers.
    std::optional<bool> supports_temperature;
    // Explicit per-capability decisions cloud discovery resolved from the
    // provider's entry (any spelling: the top-level flags or the object-form
    // capabilities block). nullopt when the entry decided nothing — label
    // evidence and ID patterns are not decisions and stay out, so the
    // serializer can tell an explicit negative from an undecided capability.
    // nullopt for local models, which publish their labels directly.
    std::optional<bool> capability_vision;
    std::optional<bool> capability_tools;
    std::optional<bool> capability_reasoning;

    // Generic per-model fields a backend declares for itself. Any server_models.json
    // key not consumed by a typed field above lands here, so a new backend can read
    // custom per-model config in load() without editing this shared struct.
    std::map<std::string, json> extras;

    // Parsed routing policy for collection.router models. Populated once when the
    // models cache is built (from recipe + components + the "routing" block in
    // extras) so request-time dispatch reads it directly instead of re-parsing.
    // Null for every other recipe. shared_ptr keeps ModelInfo copies cheap.
    std::shared_ptr<const RoutePolicy> route_policy;

    // Registration identity survives projection to a public (possibly bare) name.
    bool user_registered = false;

    // Look up an extra field, returning a default when absent.
    template <typename T>
    T extra(const std::string& key, const T& fallback) const {
        auto it = extras.find(key);
        if (it == extras.end() || it->second.is_null()) return fallback;
        try { return it->second.get<T>(); } catch (...) { return fallback; }
    }

    // Utility
    std::string checkpoint(const std::string& type = "main") const { return checkpoints.count(type) ? checkpoints.at(type) : ""; }
    std::string resolved_path(const std::string& type = "main") const { return resolved_paths.count(type) ? resolved_paths.at(type) : ""; }

    std::string mmproj() const { return checkpoint("mmproj"); }
};

struct ModelFileInfo {
    std::string name;
    std::string path;
    std::string role;
    std::uint64_t size_bytes = 0;
    bool exists = false;
};

}  // namespace lemon
