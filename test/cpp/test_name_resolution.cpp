#include <lemon/config_file.h>
#include <lemon/model_manager.h>
#include <lemon/models/alias_manager.h>
#include <lemon/models/catalog.h>
#include <lemon/models/registry_descriptors.h>
#include <lemon/models/store_snapshot.h>
#include <lemon/router.h>
#include <lemon/server/api_route.h>
#include <lemon/server/context_length.h>
#include <lemon/utils/path_utils.h>
#include <nlohmann/json.hpp>

#include "support/test_state_isolation.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using lemon::ModelInfo;
using lemon::ModelManager;
using lemon::ModelManagerConfig;
using nlohmann::json;

namespace lemon {
std::unique_ptr<ApiRoute> make_ollama_show_route(ServerContext& ctx);
}

// The chain length the resolver stops at.
constexpr int kChainLimit =
    static_cast<int>(lemon::models::AliasManager::MAX_ALIAS_CHAIN_DEPTH);

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

namespace {

ModelInfo row(const std::string& name, std::vector<std::string> input_aliases = {}) {
    ModelInfo info;
    info.model_name = name;
    info.recipe = "llamacpp";
    info.checkpoints["main"] = "org/" + name + ":a.gguf";
    info.suggested = true;
    info.labels = {"chat"};
    info.input_aliases = std::move(input_aliases);
    return info;
}

// One catalog, three rows: a plain model, a model claiming somebody else's bare
// name as an input alias, and the model whose name it claims.
lemon::models::EnumeratedCatalog::Discover fixture_rows() {
    return [](const lemon::models::CatalogAccumulator&) {
        return std::vector<ModelInfo>{row("Resolution-Model"),
                                      row("Claimant-Model",
                                          {"Contested-Name", "extra.Claimant-Nickname"}),
                                      row("Contested-Name")};
    };
}

// A declared machine, so a build box with no accelerator still publishes the fixture
// rows this test resolves against.
ModelManagerConfig fixture_config(const fs::path& cache_dir) {
    ModelManagerConfig config;
    config.cache_dir = cache_dir.string();
    config.extra_catalogs = {std::make_shared<lemon::models::EnumeratedCatalog>(
        lemon::models::CatalogDescriptor{"resolution"}, fixture_rows())};
    config.availability = [](const std::map<std::string, ModelInfo>&) {
        lemon::models::BackendAvailability declared;
        declared.system_ram_gb = 64.0;
        declared.largest_mem_pool_gb = 48.0;
        return declared;
    };
    return config;
}

bool resolves_to(ModelManager& manager, const std::string& requested,
                 const std::string& expected_canonical) {
    const auto resolved = manager.resolve(requested);
    return resolved && resolved->canonical_id == expected_canonical;
}

// Alias keys a1..aN, the last pointing at the model. Set end-first so each
// binding's own chain check walks a chain that already terminates.
void chain_to(ModelManager& manager, const std::string& first, int links) {
    std::string target = "Resolution-Model";
    for (int link = links; link >= 1; --link) {
        const std::string alias = first + "-" + std::to_string(link);
        std::string err;
        if (!manager.set_alias(alias, target, err)) {
            std::printf("    [chain set failed at %s] %s\n", alias.c_str(), err.c_str());
        }
        target = alias;
    }
}

}  // namespace

int main() {
    const fs::path scratch = lemon::test::make_scratch_dir("name_resolution");
    lemon::utils::set_models_dir((scratch / "models").string());

    ModelManager manager(fixture_config(scratch));

    const auto plain = manager.resolve("Resolution-Model");
    check("a model resolves under its own name",
          plain && plain->canonical_id == "Resolution-Model" && !plain->via_alias);
    check("and is answered with the name it is listed under",
          plain && plain->wire_id == "Resolution-Model");
    check(":latest is the same model",
          resolves_to(manager, "Resolution-Model:latest", "Resolution-Model"));

    std::string tagged_err;
    check("an alias may carry the :latest tag",
          manager.set_alias("ollama-ish:latest", "Resolution-Model", tagged_err));
    const auto tagged = manager.resolve("ollama-ish:latest");
    check("and answers the client that asks for it",
          tagged && tagged->canonical_id == "Resolution-Model" && tagged->via_alias);
    check("answered with the tagged alias the client used",
          tagged && tagged->wire_id == "ollama-ish:latest");
    check("the shortened name is not an alias of its own",
          !manager.resolve("ollama-ish").has_value());
    check("and it settles to the model behind it for a caller that acts on names",
          manager.canonical_for_request("ollama-ish:latest") == "Resolution-Model");

    check("an input alias resolves to the model that claimed it",
          resolves_to(manager, "Contested-Name", "Claimant-Model"));
    check("and the model it displaced keeps its canonical id",
          resolves_to(manager, "builtin.Contested-Name", "Contested-Name"));
    check("a prefixed input alias resolves too",
          resolves_to(manager, "extra.Claimant-Nickname", "Claimant-Model"));
    bool listed_under_alias = false;
    for (const auto& [key, info] : manager.store().read()->models) {
        static_cast<void>(info);
        if (manager.get_public_model_name(key) == "Contested-Name") listed_under_alias = true;
    }
    check("an input alias is accepted but never listed", !listed_under_alias);

    std::string err;
    check("a user alias is accepted", manager.set_alias("my-shortcut", "Resolution-Model", err));
    const auto via_alias = manager.resolve("my-shortcut");
    check("and resolves to its target",
          via_alias && via_alias->canonical_id == "Resolution-Model" && via_alias->via_alias);
    check("answered with the alias the client asked for",
          via_alias && via_alias->wire_id == "my-shortcut");

    check("a name that exists beats an alias pointing elsewhere",
          manager.set_alias("Resolution-Model", "Claimant-Model", err));
    check("so the snapshot answers, not the alias",
          resolves_to(manager, "Resolution-Model", "Resolution-Model"));
    int matching_rows = 0;
    for (const auto& entry : manager.listing_rows(true)) {
        if (entry.public_name == "Resolution-Model") {
            ++matching_rows;
            check("the listing gives the real model precedence over an alias",
                  entry.canonical_id == "Resolution-Model");
        }
    }
    check("the listing does not duplicate a name shadowing an alias", matching_rows == 1);
    manager.remove_alias("Resolution-Model");

    check("an alias to a model nobody has yields no target",
          manager.set_alias("dangling", "Nowhere-Model", err) &&
              !manager.resolve("dangling").has_value());

    chain_to(manager, "chain", kChainLimit);
    const auto chained = manager.resolve("chain-1");
    check("a chain of the maximum length still resolves",
          chained && chained->canonical_id == "Resolution-Model" && chained->via_alias);
    check("and answers with the alias it was asked under",
          chained && chained->wire_id == "chain-1");

    check("an alias can target a model's input alias",
          manager.set_alias("input-shortcut", "Contested-Name", err));
    const auto listing = manager.listing_rows(true);
    auto listed_as = [&listing](const std::string& name, const std::string& canonical) {
        for (const auto& entry : listing) {
            if (entry.public_name == name) return entry.canonical_id == canonical;
        }
        return false;
    };
    check("a listing includes aliases through a chain",
          listed_as("chain-1", "Resolution-Model"));
    check("a listing resolves an input alias to the same target as requests",
          listed_as("input-shortcut", "Claimant-Model"));
    check("a shadowed model's listing retains its canonical identity",
          listed_as("builtin.Contested-Name", "Contested-Name"));
    check("the listing keeps its target when an alias is reassigned",
          manager.set_alias("my-shortcut", "Claimant-Model", err) &&
              listed_as("my-shortcut", "Resolution-Model"));

    ModelInfo context_model = row("Resolution-Model");
    context_model.max_context_window = 32768;
    context_model.recipe_options = lemon::RecipeOptions("llamacpp", {{"ctx_size", 4096}});
    lemon::RuntimeConfig config(lemon::ConfigFile::base_defaults());
    lemon::RuntimeConfig::set_global(&config);
    auto router = std::make_unique<lemon::Router>(&config, &manager, nullptr);
    const lemon::RuntimeConfig captured_config(config.snapshot());
    json loaded = json::array({{
        {"canonical_model_name", "Resolution-Model"},
        {"checkpoint", context_model.checkpoint()},
        {"recipe", "llamacpp"},
        {"effective_context_length", 2048},
    }});
    const json captured = loaded;
    loaded[0]["effective_context_length"] = 8192;
    const auto captured_context = lemon::resolve_snapshot_context_length(
        router.get(), "Resolution-Model", context_model, captured, captured_config);
    check("captured context stays with the original loaded instance",
          captured_context.source == lemon::ContextLengthSource::Loaded &&
              captured_context.tokens == 2048);
    check("loaded context takes precedence over configured context",
          router->resolve_configured_context_size(context_model, captured_config) == 4096);
    config.set({{"ctx_size", 8192}});
    const lemon::RuntimeConfig old_config(config.snapshot());
    config.set({{"ctx_size", 16384}});
    ModelInfo default_context_model = row("Resolution-Model");
    default_context_model.recipe_options = lemon::RecipeOptions("llamacpp", json::object());
    check("configured context uses the captured runtime defaults",
          router->resolve_configured_context_size(default_context_model, old_config) == 8192 &&
              router->resolve_configured_context_size(default_context_model, config) == 16384);
    config.set({{"ctx_size", -1}});
    check("Ollama details report a captured loaded context",
          lemon::ollama_details_context_length(context_model, captured_context) == 2048);
    loaded[0]["checkpoint"] = "org/replacement:other.gguf";
    const auto replaced_context = lemon::resolve_snapshot_context_length(
        router.get(), "Resolution-Model", context_model, loaded, captured_config);
    check("a replacement checkpoint cannot supply another model's context",
          replaced_context.source == lemon::ContextLengthSource::Configured &&
              replaced_context.tokens == 4096);
    context_model.recipe_options = lemon::RecipeOptions("llamacpp", {{"ctx_size", -1}});
    const auto maximum_context = lemon::resolve_snapshot_context_length(
        router.get(), "Resolution-Model", context_model, loaded, captured_config);
    check("the static maximum is not presented as an effective Ollama context",
          maximum_context.source == lemon::ContextLengthSource::ModelMaximum &&
              maximum_context.tokens == 32768 &&
              lemon::ollama_details_context_length(context_model, maximum_context) == 0);
    check("Ollama show uses the static maximum for an unloaded auto-sized model",
          lemon::ollama_show_context_length(context_model, maximum_context) == 32768);
    loaded[0]["checkpoint"] = context_model.checkpoint();
    loaded[0].erase("effective_context_length");
    context_model.recipe_options = lemon::RecipeOptions("llamacpp", {{"ctx_size", 4096}});
    const auto unknown_context = lemon::resolve_snapshot_context_length(
        router.get(), "Resolution-Model", context_model, loaded, captured_config);
    check("an unknown running context does not borrow configured or static values",
          unknown_context.source == lemon::ContextLengthSource::LoadedUnknown);
    check("Ollama show reports an unknown running context rather than a saved value",
          lemon::ollama_show_context_length(context_model, unknown_context) == -1);
    context_model.labels = {"embedding"};
    check("a non-chat model does not expose Ollama details context",
          lemon::ollama_details_context_length(context_model, captured_context) == 0);

    manager.set_options("Resolution-Model", {{"ctx_size", 4096}});
    lemon::ServerContext server_context;
    server_context.router = router.get();
    server_context.model_manager = &manager;
    server_context.config = &config;
    auto show = lemon::make_ollama_show_route(server_context);
    const auto show_spec = show->spec();
    httplib::Request http;
    lemon::RouteRequest show_request{http, show_spec};
    show_request.body = {{"model", "chain-1:latest"}};
    httplib::Response show_response;
    show_response.status = 200;
    show->handle(show_request, show_response);
    const json shown = json::parse(show_response.body);
    check("Ollama show resolves a tagged alias and reports its configured context",
          show_response.status == 200 && shown["parameters"] == "num_ctx 4096" &&
              shown["details"]["context_length"] == 4096);
    show_request.body = {{"model", "missing-model:latest"}};
    httplib::Response missing_response;
    show->handle(show_request, missing_response);
    check("Ollama show returns not found for a missing tagged model",
          missing_response.status == 404);
    router.reset();
    lemon::RuntimeConfig::set_global(nullptr);

    chain_to(manager, "deep", kChainLimit + 1);
    check("a chain still naming an alias at the limit yields no target",
          !manager.resolve("deep-1").has_value());
    // The end-to-end check above cannot tell a refused chain from a chain that ran off
    // the map, so ask the map itself.
    check("and the alias map refuses it rather than answering mid-chain",
          !manager.resolve_alias("deep-1").has_value());

    check("a cycle is refused where it closes",
          manager.set_alias("ring-a", "ring-b", err) &&
              !manager.set_alias("ring-b", "ring-a", err) && !err.empty());
    check("so the binding that would close it was never stored",
          manager.aliases().count("ring-b") == 0);

    // A ring that arrives from disk never enters the map, so the guard is not
    // only the one at set time.
    const fs::path planted = scratch / "planted";
    fs::create_directories(planted);
    {
        std::ofstream out(planted / "aliases.json", std::ios::binary);
        out << R"({"p-a":"p-b","p-b":"p-a","p-ok":"Resolution-Model"})";
    }
    ModelManager from_disk(fixture_config(planted));
    check("a ring loaded from disk is pruned", from_disk.aliases().size() == 1);
    check("and nothing on the ring resolves", !from_disk.resolve("p-a").has_value());
    check("a sound binding beside it survives",
          resolves_to(from_disk, "p-ok", "Resolution-Model"));

    if (g_failures > 0) {
        std::printf("\n%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nAll name-resolution checks passed\n");
    return 0;
}
