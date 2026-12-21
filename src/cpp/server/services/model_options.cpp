#include "lemon/server/model_options.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>

#include <lemon/utils/aixlog.hpp>

#include "lemon/auto_tune.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/llamacpp/llamacpp_rulehead.h"
#include "lemon/backends/llamacpp/llamacpp_systemone.h"
#include "lemon/model_manager.h"
#include "lemon/router.h"
#include "lemon/server/api_route.h"
#include "lemon/server/model_loader.h"
#include "lemon/utils/model_name_utils.h"

namespace lemon {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

namespace {

const RouteError kOptionsUpdateFailed{
    500, "internal_error",
    "Reading or saving the model's options fails, for example on an unwritable options file"};

// Fill in every option the recipe accepts, resolving unset keys through the
// default chain, so a client can render a complete form from one response.
// `pinned` is live-process state that /v1/load and /internal/pin own, so it is left out.
json resolve_all_recipe_options(const RecipeOptions& options) {
    json resolved = options.to_resolved_json();
    resolved.erase("pinned");
    return resolved;
}

} // namespace

std::vector<RouteError> model_options_errors() {
    return {ModelLoader::kModelNotSupported, ModelLoader::kModelNotFound, kOptionsUpdateFailed};
}

ordered_json model_options_schema() {
    return ordered_json::parse(R"({
        "type": "object",
        "required": ["model_name", "recipe", "saved", "effective", "defaults", "resolved_ctx_size"],
        "properties": {
            "model_name": {"type": "string", "description": "The id from the URL. It appears again inside `effective` and `defaults` so that each one is a complete `/v1/load` body."},
            "recipe": {"type": "string", "description": "The recipe the option names belong to."},
            "saved": {"type": "object", "description": "The model's own entry in `recipe_options.json`: only what was explicitly saved, or `{}` when nothing is. It can also hold keys this endpoint does not accept, such as `pinned` written by `/v1/load`, so replay `effective` rather than `saved`."},
            "effective": {"type": "object", "description": "The body a [`POST /v1/load`](./lemonade.md#post-v1load) for this model uses now: every option the recipe accepts, resolved through the full priority chain. Posting it back whole saves every resolved value as an override, so send only the options that changed."},
            "defaults": {"type": "object", "description": "What `effective` becomes if `saved` is erased, in the same shape. A `ctx_size` of `-1` means the server picks the context size automatically."},
            "resolved_ctx_size": {"type": "integer", "description": "The context size a load right now would use: the effective `ctx_size`, or the automatically computed size when that is `-1`."}
        }
    })");
}

void respond_with_model_options(ServerContext& ctx, const std::string& id,
                                httplib::Response& res, const ModelOptionsMutation& mutation) {
    ModelManager& model_manager = *ctx.model_manager;
    const std::string model_id = utils::normalize_model_name(id);
    std::string model_key = model_id;

    if (auto resolved = model_manager.resolve(model_id)) {
        model_key = resolved->canonical_id;
    } else {
        ctx.model_loader->write_load_error(res, model_id, "Model not found");
        return;
    }

    // Work in canonical names from here on: a user model's requested id is its
    // bare public name, which not every downstream lookup resolves for itself.
    model_key = model_manager.resolve_model_name(model_key);

    try {
        ModelInfo info = model_manager.get_model_info(model_key);
        if (mutation && !mutation(model_key, info, res)) return;

        const RecipeOptions no_request_options(info.recipe, json::object());
        RecipeOptions effective = ctx.router->resolve_effective_options(info, no_request_options);

        const json opts = model_manager.options(model_key);
        ModelInfo without_saved = info;
        without_saved.recipe_options = RecipeOptions(info.recipe, opts["defaults"]);
        RecipeOptions defaults = ctx.router->resolve_effective_options(without_saved, no_request_options);

        // `effective` and `defaults` double as replayable /v1/load bodies.
        json effective_json = resolve_all_recipe_options(effective);
        json defaults_json = resolve_all_recipe_options(defaults);
        effective_json["model_name"] = model_id;
        defaults_json["model_name"] = model_id;

        const auto* desc = backends::descriptor_for(info.recipe);
        int64_t resolved_ctx = -1;
        if (desc != nullptr && !desc->uses_ctx_size) {
            resolved_ctx = info.max_context_window > 0 ? info.max_context_window : -1;
        } else {
            int64_t auto_ctx = -1;
            try {
                auto_ctx = per_request_auto_ctx_size(effective, info);
            } catch (const std::invalid_argument&) {
                // The load reports why; the options view shows the context as unresolved.
            }
            // The running model holds the memory the estimate starts from. A load
            // keeps it as it runs, or frees that memory first when options changed.
            if (auto_ctx != -2) {
                if (const auto running = ctx.router->running_auto_context(model_key, effective)) {
                    if (running->kept) {
                        auto_ctx = running->tokens;
                    } else if (const auto limit = backends::ops_for(info.recipe)->auto_context_tokens(
                                   info, effective, 0.0, 0.0)) {
                        auto_ctx = std::max(auto_ctx, std::min(*limit, running->tokens));
                    }
                }
            }
            const json effective_ctx = effective.get_option("ctx_size");
            resolved_ctx = auto_ctx != -2 ? auto_ctx
                : (effective_ctx.is_number() ? effective_ctx.get<int64_t>() : -1);
        }
        // LlamaCppServer::load caps it there; the Router cannot, because the
        // stored options must keep matching later requests or every load reloads.
        if (is_encoder_decision_model(info)) {
            resolved_ctx = backends::llamacpp::encoder_decision_ctx_size(
                static_cast<int>(std::min<int64_t>(resolved_ctx, std::numeric_limits<int>::max())),
                info.max_context_window);
        }
        if (is_rule_head_router_model(info)) {
            resolved_ctx = backends::llamacpp::rule_head_ctx_size(
                static_cast<int>(std::min<int64_t>(resolved_ctx, std::numeric_limits<int>::max())));
        }

        json response = {
            {"model_name", model_id},
            {"recipe", info.recipe},
            {"saved", opts["saved"]},
            {"effective", effective_json},
            {"defaults", defaults_json},
            {"resolved_ctx_size", resolved_ctx}
        };
        res.set_content(response.dump(), "application/json");
    } catch (const BackendArgsAuthorizationError& e) {
        write_plain_error(res, kBackendArgsAdminRequired, e.what());
    } catch (const std::exception& e) {
        LOG(ERROR, "Server") << "Failed to handle options for '" << model_id
                             << "': " << e.what() << std::endl;
        if (!model_manager.model_exists(model_key)) {
            // The model went away between the existence check and the read.
            ctx.model_loader->write_load_error(res, model_key, e.what());
            return;
        }
        // Anything else is server-side, most often an unwritable options file, so it
        // must not be reported as a model load error.
        write_openai_error(res, kOptionsUpdateFailed,
                           "Failed to read or update options for '" + model_id + "': " + e.what(),
                           "server_error");
    }
}

} // namespace lemon
