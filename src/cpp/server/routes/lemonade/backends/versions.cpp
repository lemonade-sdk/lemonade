#include <string>
#include <vector>

#include <lemon/utils/aixlog.hpp>

#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/recipe_backend_def.h"
#include "lemon/runtime_config.h"
#include "lemon/server/api_route.h"
#include "lemon/server/shared_args.h"
#include "lemon/utils/container_registry.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

const RouteArg kRecipeQuery{"recipe", ArgIn::Query, {{"type", "string"}, {"minLength", 1}}, true,
                            Support::Available, "The recipe to list versions for, e.g. `gufo`."};
const RouteArg kBackendQuery{
    "backend", ArgIn::Query, {{"type", "string"}, {"minLength", 1}}, true, Support::Available,
    "The backend to list versions for, e.g. `rocm`."};

// The backend's packaging format on this machine. The container map is compiled
// per OS, so a policy answers "container" exactly where the backend runs from an
// image; other rows report the descriptor's native/python format.
std::string backend_format(const std::string& recipe, const std::string& backend) {
    if (lemon::backends::BackendUtils::get_container_policy(recipe, backend)) {
        return "container";
    }
    const auto* desc = lemon::backends::descriptor_for(recipe);
    if (!desc) {
        return "";
    }
    for (const auto& row : desc->support) {
        if (row.backend == backend) {
            return backend_format_to_string(row.format);
        }
    }
    return "";
}

class BackendVersionsRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.backend_versions";
        s.methods = {"GET"};
        s.paths = {"backends/versions"};
        s.summary = "List the published versions of a backend";
        s.experimental = true;
        s.description =
            "Lists the versions a person can select by setting the backend's `*_bin` config key. A "
            "container backend lists the tags its registry image publishes, newest first, so the "
            "list includes versions newer than the one this Lemonade release pins. Listing needs "
            "`custom_backend_versions` on; with it off, or for a backend that is not a container, "
            "`available` is `false` and only `pinned` is meaningful.";
        s.args = {kRecipeQuery, kBackendQuery};

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"({
            "type": "object",
            "required": ["recipe", "backend", "format", "custom_allowed", "pinned", "available"],
            "properties": {
                "recipe": {"type": "string", "description": "The recipe from the request."},
                "backend": {"type": "string", "description": "The backend from the request."},
                "format": {"type": "string", "description": "How the backend runs: `native`, `python`, `container`, or `\"\"` when the recipe/backend is unknown."},
                "custom_allowed": {"type": "boolean", "description": "Whether `custom_backend_versions` is on, so a `*_bin` other than `builtin` is honored."},
                "selected": {"type": "string", "description": "The backend's current `*_bin` value: `\"\"`/`builtin`, `latest`, or a version tag."},
                "pinned": {"type": "string", "description": "The version this Lemonade release pins, `tag@digest` shortened for a container."},
                "latest": {"type": "string", "description": "The newest published version, or `pinned` when none could be listed."},
                "available": {"type": "boolean", "description": "Whether `versions` was populated from the registry."},
                "versions": {"type": "array", "items": {"type": "string"}, "description": "Published version tags, newest first; empty when `available` is `false` or the backend is not a container backend."},
                "error": {"type": "string", "description": "Why `versions` is empty, present only when `available` is `false` and a reason is known."}
            }
        })");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.args = {{"recipe", "gufo"}, {"backend", "rocm"}};
        s.examples = {example};
        s.errors = {kBodyNotJson, kArgMissing, kArgInvalid, kUnexpectedException};
        s.request_format = RequestFormat::OptionalJson;
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        const std::string recipe = req.value(kRecipeQuery, std::string());
        const std::string backend = req.value(kBackendQuery, std::string());
        if (recipe.empty() || backend.empty()) {
            write_plain_error(res, kArgMissing,
                              "Missing required argument 'recipe' and 'backend'");
            return;
        }

        json response = {
            {"recipe", recipe},
            {"backend", backend},
            {"format", backend_format(recipe, backend)},
            {"custom_allowed", ctx_.config && ctx_.config->custom_backend_versions()},
            {"selected", backends::BackendUtils::get_bin_config_value(recipe, backend)},
            {"available", false},
            {"versions", json::array()},
        };
        std::string pinned;
        try {
            pinned = backends::BackendUtils::get_backend_version(recipe, backend);
        } catch (const std::exception&) {
            pinned = "";
        }
        response["pinned"] = backends::short_container_pin(pinned);
        response["latest"] = response["pinned"];

        const bool is_container =
            backends::BackendUtils::get_container_policy(recipe, backend) != nullptr;
        const bool custom_allowed = response["custom_allowed"].get<bool>();
        if (!is_container) {
            response["error"] = "the backend does not run from a container image";
            res.set_content(response.dump(), "application/json");
            return;
        }
        if (!custom_allowed) {
            // Custom versions are off, so no client is choosing from a list and
            // there is no reason to reach the registry.
            response["error"] = "set custom_backend_versions to choose a version";
            res.set_content(response.dump(), "application/json");
            return;
        }
        if (ctx_.config && (ctx_.config->offline() || ctx_.config->no_fetch_executables())) {
            // The same short circuit get_effective_container_pin applies: an
            // environment that blocks fetching answers immediately instead of
            // paying a registry timeout on every request.
            response["error"] =
                ctx_.config->offline() ? "offline mode"
                                       : "fetching executable artifacts is disabled";
            res.set_content(response.dump(), "application/json");
            return;
        }
        try {
            const std::vector<std::string> versions =
                backends::BackendUtils::list_container_versions(recipe, backend);
            response["versions"] = versions;
            response["available"] = true;
            if (!versions.empty()) {
                // Same answer a `*_bin` of "latest" resolves to, newest_tag's
                // tie-breaks included, so the picker and the server agree.
                response["latest"] = utils::ContainerRegistry::newest_tag(versions);
            }
        } catch (const std::exception& e) {
            // A registry that cannot be reached still answers, with just the pin,
            // so a client can render the current version and offer a retry.
            response["error"] = e.what();
            LOG(WARNING, "Server") << "backend versions for " << recipe << ":" << backend
                                   << ": " << e.what() << std::endl;
        }
        res.set_content(response.dump(), "application/json");
    }
};

}  // namespace

std::unique_ptr<ApiRoute> make_backend_versions_route(ServerContext& ctx) {
    return std::make_unique<BackendVersionsRoute>(ctx);
}

}  // namespace lemon
