#include "lemon/server/context_length.h"

#include "lemon/model_manager.h"
#include "lemon/model_types.h"
#include "lemon/router.h"
#include "lemon/recipe_options.h"

namespace lemon {

using json = nlohmann::json;

int64_t resolve_effective_context_length(Router* router, ModelManager* model_manager,
                                         const std::string& model_id, const ModelInfo& info) {
    // ctx_size stores -1 for "size this automatically", so only a positive
    // value answers; anything else falls through to the next source.
    auto ctx_size_of = [](const RecipeOptions& options) -> int64_t {
        const json ctx_json = options.get_option("ctx_size");
        return ctx_json.is_number() ? ctx_json.get<int64_t>() : 0;
    };

    if (router && model_manager) {
        const std::string loaded_name = model_manager->resolve_alias(model_id).value_or(model_id);
        const int64_t loaded_ctx = ctx_size_of(router->get_model_recipe_options(loaded_name));
        if (loaded_ctx > 0) {
            return loaded_ctx;
        }

        const RecipeOptions no_request_options(info.recipe, json::object());
        const int64_t configured_ctx =
            ctx_size_of(router->resolve_effective_options(info, no_request_options));
        if (configured_ctx > 0) {
            return configured_ctx;
        }
    }

    return info.max_context_window > 0 ? info.max_context_window : 0;
}

int64_t ollama_details_context_length(Router* router, ModelManager* model_manager,
                                      const std::string& model_id, const ModelInfo& info) {
    if (info.recipe != "llamacpp" ||
        get_model_type_from_labels(info.labels) != ModelType::LLM) {
        return 0;
    }
    auto ctx_size_of = [](const RecipeOptions& options) -> int64_t {
        const json ctx_json = options.get_option("ctx_size");
        return ctx_json.is_number() ? ctx_json.get<int64_t>() : 0;
    };

    if (router && model_manager) {
        const std::string loaded_name =
            model_manager->resolve_alias(model_id).value_or(model_id);
        const int64_t loaded_ctx =
            ctx_size_of(router->get_model_recipe_options(loaded_name));
        if (loaded_ctx > 0) {
            return loaded_ctx;
        }

        const RecipeOptions no_request_options(info.recipe, json::object());
        const int64_t configured_ctx =
            ctx_size_of(router->resolve_effective_options(info, no_request_options));
        if (configured_ctx > 0) {
            return configured_ctx;
        }
    }
    return 0;
}

int64_t ollama_details_context_length_for_loaded(const std::string& recipe,
                                                 const std::string& loaded_type,
                                                 const json& loaded_options,
                                                 int64_t effective_context_length) {
    if (recipe != "llamacpp") {
        return 0;
    }
    if (loaded_type != model_type_to_string(ModelType::LLM)) {
        return 0;
    }
    if (effective_context_length > 0) {
        return effective_context_length;
    }
    const json ctx_json = loaded_options.value("ctx_size", json());
    if (ctx_json.is_number() && ctx_json.get<int64_t>() > 0) {
        return ctx_json.get<int64_t>();
    }
    return 0;
}

} // namespace lemon
