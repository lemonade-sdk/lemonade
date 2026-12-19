#include "lemon/server/model_json.h"

#include <vector>

#include "lemon/model_manager.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/models/registry_types.h"
#include "lemon/router.h"
#include "lemon/routing_classifier_services.h"

namespace lemon {

using json = nlohmann::json;

namespace {

// Collection components are normally leaf models, but nothing prevents registering a
// collection as a component of another, even cyclically, so embedding stops here.
constexpr int kMaxCollectionEmbedDepth = 3;

std::string public_source(const ModelInfo& info) {
    return info.source.empty()
        ? remote_registry_source_name(parse_remote_registry_source(info.registry_source))
        : info.source;
}

} // namespace

ModelJson::ModelJson(ModelManager* model_manager, Router* router)
    : model_manager_(model_manager), router_(router) {}

int64_t ModelJson::resolve_context_length(const std::string& model_id, const ModelInfo& info) const {
    // ctx_size stores -1 for "size this automatically", so only a positive
    // value answers; anything else falls through to the next source.
    auto ctx_size_of = [](const RecipeOptions& options) -> int64_t {
        const json ctx_json = options.get_option("ctx_size");
        return ctx_json.is_number() ? ctx_json.get<int64_t>() : 0;
    };

    if (router_) {
        const std::string loaded_name = model_manager_->resolve_alias(model_id).value_or(model_id);
        const int64_t loaded_ctx = ctx_size_of(router_->get_model_recipe_options(loaded_name));
        if (loaded_ctx > 0) {
            return loaded_ctx;
        }

        const RecipeOptions no_request_options(info.recipe, json::object());
        const int64_t configured_ctx =
            ctx_size_of(router_->resolve_effective_options(info, no_request_options));
        if (configured_ctx > 0) {
            return configured_ctx;
        }
    }

    return info.max_context_window > 0 ? info.max_context_window : 0;
}

json ModelJson::to_json(const std::string& model_id, const ModelInfo& info, int depth,
                       bool include_paths) const {
    std::vector<std::string> public_components;
    public_components.reserve(info.components.size());
    for (const auto& component : info.components) {
        public_components.push_back(model_manager_->get_public_model_name(component));
    }
    json model_json = {
        {"id", model_id},
        {"object", "model"},
        {"created", 1234567890},
        {"owned_by", "lemonade"},
        {"checkpoint", info.checkpoint()},
        {"checkpoints", info.checkpoints},
        {"recipe", info.recipe},
        {"downloaded", info.downloaded},
        {"update_available", info.update_available},
        {"suggested", info.suggested},
        {"user_registered", info.user_registered},
        {"source", public_source(info)},
        {"registry_source", remote_registry_source_name(
            parse_remote_registry_source(info.registry_source))},
        {"labels", info.labels},
        {"components", public_components},
        {"recipe_options", info.recipe_options.to_json()},
    };

    if (const auto supported = backends::ops_for(info.recipe)->model_backends(info)) {
        model_json["supported_backends"] = *supported;
    }

    json checkpoint_status = json::array();
    for (const auto& status : model_manager_->checkpoint_status(info)) {
        json entry{
            {"type", status.type},
            {"present", status.present},
            {"required", status.required},
            {"registry", status.registry.empty()
                ? std::string()
                : remote_registry_source_name(
                    parse_remote_registry_source(status.registry.str()))},
        };
        if (include_paths && status.present) {
            entry["path"] = status.path;
        }
        checkpoint_status.push_back(std::move(entry));
    }
    model_json["checkpoint_status"] = std::move(checkpoint_status);

    // The Model Manager buckets cloud models by provider. Local models omit the
    // field rather than carry an empty one.
    if (!info.cloud_provider.empty()) {
        model_json["cloud_provider"] = info.cloud_provider;
    }

    if (info.size > 0.0) {
        model_json["size"] = info.size;
    }

    if (info.max_context_window > 0) {
        model_json["max_context_window"] = info.max_context_window;
    }

    // OpenAI-compatible clients use context_length to set token limits.
    const int64_t context_length = resolve_context_length(model_id, info);
    if (context_length > 0) {
        model_json["context_length"] = context_length;
    }

    if (info.max_output_tokens > 0) {
        model_json["max_output_tokens"] = info.max_output_tokens;
        model_json["max_completion_tokens"] = info.max_output_tokens;
    }

    // Capability block for OpenAI-compatible discovery clients (e.g. the
    // opencode models-discovery plugin's omniroute format): reasoning flag,
    // tool-calling, vision, temperature and reasoning effort tiers, derived
    // from the same labels/extraction the rest of the server uses. Each
    // capability is written only when the server holds a decision for it —
    // an explicit provider decision recorded by discovery, or a positive
    // derived from the labels — so an explicit negative survives the hop
    // while an undecided one never becomes a fabricated false (which would
    // wrongly suppress a reader's own inference).
    const bool has_reasoning = has_label(info.labels, "reasoning");
    const bool has_tools = has_label(info.labels, "tool-calling") || has_label(info.labels, "tools");
    const bool has_vision = has_label(info.labels, "vision");
    auto decide = [](const std::optional<bool>& decision, bool label_positive)
        -> std::optional<bool> {
        if (decision.has_value()) return decision;
        return label_positive ? std::optional<bool>(true) : std::nullopt;
    };
    const std::optional<bool> reasoning_out =
        decide(info.capability_reasoning, has_reasoning || !info.reasoning_effort_levels.empty());
    const std::optional<bool> tools_out = decide(info.capability_tools, has_tools);
    const std::optional<bool> vision_out = decide(info.capability_vision, has_vision);
    // Tri-state: an explicit provider "unsupported" must survive as
    // temperature:false, not collapse into the unreported case.
    const bool has_temperature = info.supports_temperature.has_value();
    if (reasoning_out.has_value() || tools_out.has_value() || vision_out.has_value() ||
        has_temperature || !info.reasoning_effort_levels.empty()) {
        json caps = json::object();
        if (reasoning_out.has_value()) caps["reasoning"] = *reasoning_out;
        if (tools_out.has_value()) caps["tool_calling"] = *tools_out;
        if (vision_out.has_value()) caps["vision"] = *vision_out;
        if (has_temperature) caps["temperature"] = *info.supports_temperature;
        if (!info.reasoning_effort_levels.empty()) caps["effort_tiers"] = info.reasoning_effort_levels;
        model_json["capabilities"] = caps;

        // Legacy-readable hints: a discovery reader that predates the
        // object format still parses these top-level flags as explicit
        // decisions, so a re-served listing keeps its capabilities while a
        // publisher and a reader run different versions.
        if (vision_out.has_value()) model_json["supports_vision"] = *vision_out;
        if (tools_out.has_value()) model_json["supports_tools"] = *tools_out;
        if (reasoning_out.has_value()) model_json["supports_reasoning"] = *reasoning_out;
    }

    // Modalities, top-level, for the same discovery clients. An explicitly
    // reported empty list is a decision (it stops the second hop's
    // vision-based derivation) and is emitted as []; an unknown one stays
    // omitted.
    if (!info.input_modalities.empty() || info.input_modalities_reported) {
        model_json["input_modalities"] = info.input_modalities;
    }
    if (!info.output_modalities.empty() || info.output_modalities_reported) {
        model_json["output_modalities"] = info.output_modalities;
    }

    model_json.update(resolve_model_cost_info(info).to_json());

    if (!info.system_prompt.empty()) {
        model_json["system_prompt"] = info.system_prompt;
    }

    if (is_router_collection_recipe(info.recipe)) {
        // The parser requires a root "version"; surface it alongside "routing"
        // so an exported router collection can be re-imported through /pull.
        auto version_it = info.extras.find("version");
        if (version_it != info.extras.end()) {
            model_json["version"] = version_it->second;
        }
        auto routing_it = info.extras.find("routing");
        if (routing_it != info.extras.end() && routing_it->second.is_object()) {
            model_json["routing"] = routing_it->second;
        }
    }

    // Collections embed each component's full model object, in component order, so an
    // exported collection imports elsewhere without its components' definitions.
    if (is_model_collection_recipe(info.recipe) && depth < kMaxCollectionEmbedDepth) {
        json component_models = json::array();
        for (const auto& component : info.components) {
            if (!model_manager_->model_exists(component)) {
                continue;
            }
            auto comp_info = model_manager_->get_model_info(component);
            component_models.push_back(to_json(
                model_manager_->get_public_model_name(component), comp_info, depth + 1,
                include_paths));
        }
        model_json["models"] = component_models;
    }

    return model_json;
}

json ModelJson::status_page_json(const std::string& model_id, const ModelInfo& info) const {
    std::vector<std::string> public_components;
    public_components.reserve(info.components.size());
    for (const auto& component : info.components) {
        public_components.push_back(model_manager_->get_public_model_name(component));
    }
    json model_json = {
        {"model_name", model_id},
        {"checkpoint", info.checkpoint()},
        {"recipe", info.recipe},
        {"labels", info.labels},
        {"suggested", info.suggested},
        {"source", public_source(info)},
        {"registry_source", remote_registry_source_name(
            parse_remote_registry_source(info.registry_source))},
        {"components", public_components},
        {"mmproj", info.mmproj()}
    };
    if (info.size > 0.0) {
        model_json["size"] = info.size;
    }
    return model_json;
}

nlohmann::ordered_json ModelJson::schema() {
    return nlohmann::ordered_json::parse(R"json({
        "type": "object",
        "required": ["id", "object", "created", "owned_by", "checkpoint", "checkpoints", "recipe",
                     "downloaded", "update_available", "suggested", "source", "registry_source",
                     "labels", "components", "recipe_options", "user_registered"],
        "properties": {
            "id": {"type": "string", "description": "Model identifier for loading and inference requests."},
            "created": {"type": "integer", "description": "Always `1234567890`, for OpenAI compatibility."},
            "object": {"const": "model", "description": "Always `\"model\"`."},
            "owned_by": {"const": "lemonade", "description": "Always `\"lemonade\"`."},
            "checkpoint": {"type": "string", "description": "The main checkpoint in the model's registry; see `registry_source`."},
            "recipe": {"type": "string", "description": "Recipe used to load the model, e.g. `llamacpp` or `flm`."},
            "supported_backends": {"type": "array", "items": {"type": "string"}, "description": "Allowed backends for this model; omitted when the recipe has no per-model backend restriction."},
            "size": {"type": "number", "description": "Size in GB; omitted when unknown."},
            "max_context_window": {"type": "integer", "description": "Largest text context the model supports, read from local metadata: downloaded GGUF models and installed FLM text models."},
            "context_length": {"type": "integer", "description": "Tokens the model handles in one request: the loaded `ctx_size` while it runs, else the configured `ctx_size`, else `max_context_window`; omitted when none is known."},
            "max_output_tokens": {"type": "integer", "description": "Cloud models only: the most tokens one completion can generate, when the provider reports it."},
            "max_completion_tokens": {"type": "integer", "description": "Cloud models only: `max_output_tokens` under its OpenAI name."},
            "capabilities": {
                "type": "object",
                "description": "Capability flags for OpenAI-compatible discovery clients: `reasoning`, `tool_calling` and `vision` (booleans; each appears only when the server holds a decision, either an explicit provider decision or a label-derived positive, so an explicit negative is preserved and an undecided capability is omitted), `temperature` (bool, cloud models only: `false` when the provider reports temperature as unsupported, omitted when it reports no parameter metadata) and `effort_tiers` (array of reasoning effort strings, cloud models only).",
                "properties": {
                    "reasoning": {"type": "boolean"},
                    "tool_calling": {"type": "boolean"},
                    "vision": {"type": "boolean"},
                    "temperature": {"type": "boolean"},
                    "effort_tiers": {"type": "array", "items": {"type": "string"}}
                }
            },
            "supports_vision": {"type": "boolean", "description": "Legacy-readable mirror of `capabilities.vision`, present whenever that flag is; discovery readers that predate the `capabilities` object parse it as an explicit decision."},
            "supports_tools": {"type": "boolean", "description": "Legacy-readable mirror of `capabilities.tool_calling`, present whenever that flag is; discovery readers that predate the `capabilities` object parse it as an explicit decision."},
            "supports_reasoning": {"type": "boolean", "description": "Legacy-readable mirror of `capabilities.reasoning`, present whenever that flag is; discovery readers that predate the `capabilities` object parse it as an explicit decision."},
            "input_modalities": {"type": "array", "items": {"type": "string"}, "description": "Cloud models only: input modalities the provider reports, e.g. [\"text\", \"image\"]; an explicitly reported empty list is preserved as []."},
            "output_modalities": {"type": "array", "items": {"type": "string"}, "description": "Cloud models only: output modalities the provider reports, e.g. [\"text\"]."},
            "downloaded": {"type": "boolean", "description": "Whether the model is downloaded."},
            "update_available": {"type": "boolean", "description": "Whether the model's registry has a newer commit; `false` except for downloaded registry models."},
            "suggested": {"type": "boolean", "description": "Whether the model is recommended for general use."},
            "user_registered": {"type": "boolean", "description": "Whether the model is a user registration, even when its public ID has no `user.` prefix."},
            "labels": {"type": "array", "items": {"type": "string"}, "description": "The model's capabilities and characteristics; see [Model Labels](./openai.md#model-labels)."},
            "components": {"type": "array", "items": {"type": "string"}, "description": "The names of a collection's component models, in order; empty for other models."},
            "models": {"type": "array", "items": {"type": "object"},
                       "description": "Omni collections only: each component's full model object, in the order of `components`, so an exported collection can be imported elsewhere through [`/v1/pull`](./lemonade.md#post-v1pull)."},
            "checkpoints": {"type": "object", "description": "Every checkpoint by role, such as `main`, `mmproj`, `draft`, `text_encoder` or `vae`.",
                            "additionalProperties": {"type": "string", "description": "The checkpoint that fills the role named by its key."}},
            "checkpoint_status": {"type": "array", "description": "One entry per checkpoint of the model, answering whether its bytes are there.",
                "items": {
                    "type": "object",
                    "properties": {
                        "type": {"type": "string", "description": "Checkpoint slot, e.g. `main`, `mmproj`, `vae`."},
                        "present": {"type": "boolean", "description": "`true` only when the checkpoint's bytes are complete and readable."},
                        "required": {"type": "boolean", "description": "A missing required checkpoint keeps the model undownloaded; an optional one, loaded lazily, does not."},
                        "registry": {"type": "string", "description": "Registry hosting the checkpoint; empty for local files and directories."},
                        "path": {"type": "string", "description": "Absolute path to the checkpoint file; present only with `include_paths=true` and when `present` is `true`."}
                    }
                }},
            "source": {"type": "string", "description": "Where the model came from: a registry name, `local_upload`, `local_path` or `extra_models_dir`."},
            "registry_source": {"type": "string", "description": "Remote registry the checkpoint downloads from: `huggingface` or `modelscope`."},
            "recipe_options": {"type": "object", "description": "The model's own options: those its registry row authors, with what was saved in `recipe_options.json` on top."},
            "cloud_provider": {"type": "string", "description": "Cloud models only: the provider that serves the model."},
            "cost_tier": {"type": "string", "description": "`free`, `low`, `medium` or `high`, when the model's entry sets it."},
            "cost_input_per_million": {"type": "number", "description": "USD per million input tokens: the provider's price for a cloud model, or the model entry's own."},
            "cost_output_per_million": {"type": "number", "description": "USD per million output tokens: the provider's price for a cloud model, or the model entry's own."},
            "latency_ms_hint": {"type": "number", "description": "Expected latency in milliseconds, when the model's entry sets it."},
            "system_prompt": {"type": "string", "description": "Omni collections only: the collection's system prompt override."},
            "version": {"description": "Router collections only: the policy document's version."},
            "routing": {"type": "object", "description": "Router collections only: the routing policy."}
        }
    })json");
}

} // namespace lemon
