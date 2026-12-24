// The cloud rows in a store: what a refresh reseeds, what it refuses to overwrite, and
// what an evict leaves alone. The provider is a callable, so no server is involved.

#include <lemon/model_manager.h>
#include <lemon/models/alias_manager.h>
#include <lemon/models/cloud_rows.h>
#include <lemon/models/store.h>
#include <lemon/models/store_snapshot.h>

#include <algorithm>

#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

using lemon::ModelInfo;
using lemon::models::CloudRows;
using lemon::models::ModelStore;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

static ModelInfo listed(const std::string& name, const std::string& provider) {
    ModelInfo info;
    info.model_name = name;
    info.recipe = "cloud";
    info.cloud_provider = provider;
    return info;
}

static ModelInfo listed_as(const std::string& name, const std::string& provider,
                           const std::string& upstream_id) {
    ModelInfo info = listed(name, provider);
    info.checkpoints["main"] = upstream_id;
    return info;
}

// Publish `rows`, as a build would have.
static void publish(ModelStore& store, std::map<std::string, ModelInfo> rows) {
    ModelStore::Build build(store);
    build.commit(std::move(rows), nullptr, {});
}

static std::vector<std::string> names_of(const ModelStore& store) {
    std::vector<std::string> names;
    for (const auto& [name, info] : store.read()->models) {
        names.push_back(name);
    }
    return names;
}

static void test_refresh_reseeds_one_provider() {
    std::vector<std::vector<ModelInfo>> listings{{listed("alpha", "p1"), listed("beta", "p1")},
                                                 {listed("beta", "p1")}};
    size_t calls = 0;
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows rows(store, [&listings, &calls](const std::string&) {
        return listings[std::min(calls++, listings.size() - 1)];
    });

    check("a refresh puts the provider's listing in the store",
          rows.refresh("p1") == 2 && names_of(store).size() == 2);
    check("and counting reads the same rows", rows.count("p1") == 2);

    // The second listing no longer carries alpha.
    check("a refresh drops what the provider stopped listing", rows.refresh("p1") == 1);
    check("the stopped model is gone rather than stale",
          store.read()->find("alpha") == nullptr && store.read()->find("beta") != nullptr);
}

static void test_refresh_leaves_everyone_else_alone() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    publish(store, {
        {"alpha", listed("alpha", "p1")},
        {"other", listed("other", "p2")},
        {"local", [] { ModelInfo info; info.model_name = "local"; info.recipe = "llamacpp"; return info; }()},
    });
    CloudRows rows(store, [](const std::string&) { return std::vector<ModelInfo>{}; });

    check("a provider that lists nothing reseeds to none", rows.refresh("p1") == 0);
    check("another provider's rows survive it", store.read()->find("other") != nullptr);
    check("and so does a local model's", store.read()->find("local") != nullptr);
}

static void test_refresh_does_not_take_a_held_name() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    publish(store, {{"shared", [] {
        ModelInfo info;
        info.model_name = "shared";
        info.recipe = "llamacpp";
        return info;
    }()}});
    CloudRows rows(store, [](const std::string&) {
        return std::vector<ModelInfo>{listed("shared", "p1")};
    });

    check("a name another source holds is not overwritten", rows.refresh("p1") == 0);
    check("the holder keeps its recipe", store.read()->find("shared")->recipe == "llamacpp");
}

static void test_rows_a_listing_left_undressed() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows rows(store, [](const std::string&) {
        return std::vector<ModelInfo>{listed("bare", "p1")};
    });
    rows.refresh("p1");

    const ModelInfo* added = store.read()->find("bare");
    check("a row with no options still gets the recipe's own so Router can build it",
          added != nullptr && added->recipe_options.get_recipe() == "cloud");
}

static void test_evict_and_the_empty_ask() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    publish(store, {
        {"alpha", listed("alpha", "p1")},
        {"beta", listed("beta", "p1")},
        {"other", listed("other", "p2")},
    });
    CloudRows rows(store, [](const std::string&) { return std::vector<ModelInfo>{}; });

    check("an evict takes one provider and reports how many", rows.evict("p1") == 2);
    check("the other provider is untouched",
          store.read()->find("other") != nullptr && rows.count("p2") == 1);
    check("evicting nobody answers nothing and changes nothing",
          rows.evict("nope") == 0 && rows.evict("") == 0);
    check("an empty provider name never asks the provider", rows.refresh("") == 0);
    check("and a provider with no way to list is not an error",
          CloudRows(store, nullptr).refresh("p1") == 0);
}

// A listing takes as long as the provider does, so a refresh asked for later can publish
// first. The nested call stands in for it: it starts and finishes inside the first one's
// listing.
static void test_an_overtaken_refresh_publishes_nothing() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows* later = nullptr;
    size_t calls = 0;
    CloudRows rows(store, [&later, &calls](const std::string& provider) {
        if (calls++ == 0) {
            later->refresh(provider);
            return std::vector<ModelInfo>{listed("cleared", "p1")};
        }
        return std::vector<ModelInfo>{listed("current", "p1")};
    });
    later = &rows;

    check("an overtaken refresh reports the rows the later one published",
          rows.refresh("p1") == 1);
    check("and leaves its own older listing out",
          store.read()->find("cleared") == nullptr && store.read()->find("current") != nullptr);
    check("the refresh after it publishes as usual",
          rows.refresh("p1") == 1 && store.read()->find("current") != nullptr);
}

static void test_another_provider_overtakes_nobody() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows* other = nullptr;
    CloudRows rows(store, [&other](const std::string& provider) {
        if (provider == "p1") {
            other->refresh("p2");
        }
        return std::vector<ModelInfo>{listed(provider + ".model", provider)};
    });
    other = &rows;

    check("a refresh of another provider in the meantime is no reason to hold back",
          rows.refresh("p1") == 1 && store.read()->find("p1.model") != nullptr &&
              store.read()->find("p2.model") != nullptr);
}

static void test_refresh_names_what_changed_upstream_id() {
    std::vector<std::vector<ModelInfo>> listings{
        {listed_as("kept", "p1", "kept-id"), listed_as("moved", "p1", "old-id")},
        {listed_as("kept", "p1", "kept-id"), listed_as("moved", "p1", "new-id"),
         listed_as("fresh", "p1", "fresh-id")}};
    size_t calls = 0;
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows rows(store, [&listings, &calls](const std::string&) {
        return listings[std::min(calls++, listings.size() - 1)];
    });

    std::vector<std::string> rebound;
    rows.refresh("p1", &rebound);
    check("a first listing rebinds nothing", rebound.empty());

    rows.refresh("p1", &rebound);
    check("a name that now stands for another upstream id is reported, and only that one",
          rebound == std::vector<std::string>{"moved"});
    check("the row carries the new id", store.read()->find("moved")->checkpoint() == "new-id");
}

// Clearing a key drops the rows but leaves a loaded model running on its old id.
static void test_a_changed_upstream_id_is_named_across_an_eviction() {
    std::vector<std::vector<ModelInfo>> listings{
        {listed_as("kept", "p1", "kept-id"), listed_as("moved", "p1", "old-id")},
        {listed_as("kept", "p1", "kept-id"), listed_as("moved", "p1", "new-id")}};
    size_t calls = 0;
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows rows(store, [&listings, &calls](const std::string&) {
        return listings[std::min(calls++, listings.size() - 1)];
    });

    rows.refresh("p1");
    rows.evict("p1");

    std::vector<std::string> rebound;
    rows.refresh("p1", &rebound);
    check("an eviction in between does not hide the change, and an unchanged name stays quiet",
          rebound == std::vector<std::string>{"moved"});
}

// After a restart the rows come from a build, and no refresh has seen them yet.
static void test_a_changed_upstream_id_is_named_after_a_build() {
    const std::vector<ModelInfo> now{listed_as("kept", "p1", "kept-id"),
                                     listed_as("moved", "p1", "new-id")};
    const std::map<std::string, ModelInfo> built{{"kept", listed_as("kept", "p1", "kept-id")},
                                                 {"moved", listed_as("moved", "p1", "old-id")}};
    {
        lemon::models::AliasManager aliases{""};
        ModelStore store{aliases};
        publish(store, built);
        CloudRows rows(store, [&now](const std::string&) { return now; });

        std::vector<std::string> rebound;
        rows.refresh("p1", &rebound);
        check("a row a build published is compared with the first listing after it",
              rebound == std::vector<std::string>{"moved"});
    }
    {
        lemon::models::AliasManager aliases{""};
        ModelStore store{aliases};
        publish(store, built);
        CloudRows rows(store, [&now](const std::string&) { return now; });

        rows.evict("p1");
        std::vector<std::string> rebound;
        rows.refresh("p1", &rebound);
        check("dropping a build's rows first does not hide the change either",
              rebound == std::vector<std::string>{"moved"});
    }
}

// A build can publish another id between two refreshes that agree with each other, and
// a model loaded in between forwards the build's id.
static void test_a_build_between_two_refreshes_is_not_forgotten() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows rows(store, [](const std::string&) {
        return std::vector<ModelInfo>{listed_as("kept", "p1", "kept-id"),
                                      listed_as("moved", "p1", "first-id")};
    });

    rows.refresh("p1");
    publish(store, {{"kept", listed_as("kept", "p1", "kept-id")},
                    {"moved", listed_as("moved", "p1", "build-id")}});

    std::vector<std::string> rebound;
    rows.refresh("p1", &rebound);
    check("an id a build published in between is compared too",
          rebound == std::vector<std::string>{"moved"});

    rebound.clear();
    rows.refresh("p1", &rebound);
    check("and once reported it is not reported again", rebound.empty());
}

// Clearing a key evicts; a listing asked for with the old key can still be on its way.
static void test_a_listing_that_returns_after_an_eviction_publishes_nothing() {
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};
    CloudRows* self = nullptr;
    size_t calls = 0;
    CloudRows rows(store, [&self, &calls](const std::string& provider) {
        if (calls++ == 0) {
            self->evict(provider);
        }
        return std::vector<ModelInfo>{listed("stale", "p1")};
    });
    self = &rows;

    check("a listing an eviction overtook publishes nothing",
          rows.refresh("p1") == 0 && store.read()->find("stale") == nullptr);
    check("the refresh after the eviction publishes as usual",
          rows.refresh("p1") == 1 && store.read()->find("stale") != nullptr);
}

int main() {
    test_refresh_reseeds_one_provider();
    test_refresh_leaves_everyone_else_alone();
    test_refresh_does_not_take_a_held_name();
    test_rows_a_listing_left_undressed();
    test_evict_and_the_empty_ask();
    test_an_overtaken_refresh_publishes_nothing();
    test_another_provider_overtakes_nobody();
    test_refresh_names_what_changed_upstream_id();
    test_a_changed_upstream_id_is_named_across_an_eviction();
    test_a_changed_upstream_id_is_named_after_a_build();
    test_a_build_between_two_refreshes_is_not_forgotten();
    test_a_listing_that_returns_after_an_eviction_publishes_nothing();

    if (g_failures != 0) {
        std::printf("\n%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nAll cloud row checks passed\n");
    return 0;
}
