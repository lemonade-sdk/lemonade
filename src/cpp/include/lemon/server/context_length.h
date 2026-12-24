#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace lemon {

class ModelManager;
class Router;
struct ModelInfo;
struct RecipeOptions;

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
int64_t ollama_details_context_length(Router* router, ModelManager* model_manager,
                                      const std::string& model_id, const ModelInfo& info);

// Same, for the /api/ps listing, whose rows carry a model name, recipe,
// checkpoint, type and the captured instance's own recipe options. The field is
// emitted only for "llm" rows (the captured type string, as produced by
// model_type_to_string). `loaded_options` answers first so a row cannot pair one
// load's checkpoint with a successor's context size; the resolver's fallbacks run
// only when it holds no positive ctx_size. Returns 0 when nothing knows the
// context.
int64_t ollama_details_context_length_for_loaded(Router* router, ModelManager* model_manager,
                                                 const std::string& model_id,
                                                 const std::string& recipe,
                                                 const std::string& loaded_type,
                                                 const nlohmann::json& loaded_options);

} // namespace lemon
