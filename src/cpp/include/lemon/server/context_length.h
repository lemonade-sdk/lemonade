#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace lemon {

class ModelManager;
class Router;
class RuntimeConfig;
struct ModelInfo;
struct RecipeOptions;

enum class ContextLengthSource { Unknown, Loaded, LoadedUnknown, Configured, ModelMaximum };

struct ContextLength {
    int64_t tokens = 0;
    ContextLengthSource source = ContextLengthSource::Unknown;
};

ContextLength resolve_snapshot_context_length(Router* router, const std::string& canonical_id,
                                              const ModelInfo& info, const nlohmann::json& loaded_models,
                                              const RuntimeConfig& config);

// The models routes, the Ollama gateway and the job engine all report a model's
// effective context window, so the resolution lives here once.
//
// Effective context window, or 0 when nothing knows it: the loaded backend's own
// ctx_size, else the resolved options, else max_context_window. It skips the VRAM
// auto-tuner, which probes the system on every call and would do so once per model
// across a listing.
int64_t resolve_effective_context_length(Router* router, ModelManager* model_manager,
                                         const std::string& model_id, const ModelInfo& info);

// The context length the Ollama "details" object reports: only llama.cpp chat
// models get one; every other recipe or model type passes 0, which omits the field.
int64_t ollama_details_context_length(const ModelInfo& info, const ContextLength& context);

int64_t ollama_show_context_length(const ModelInfo& info, const ContextLength& context);

// Same, for the /api/ps listing, whose rows carry a model name, recipe,
// checkpoint, type and the captured instance's own effective context. The field
// is emitted only for "llm" rows (the captured type string, as produced by
// model_type_to_string). Returns 0 when the captured instance has no positive
// context size rather than reading live state for a successor model.
int64_t ollama_details_context_length_for_loaded(const std::string& recipe,
                                                 const std::string& loaded_type,
                                                 const nlohmann::json& loaded_options,
                                                 int64_t effective_context_length);

} // namespace lemon
