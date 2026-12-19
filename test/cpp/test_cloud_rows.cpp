// The cloud rows in a store: what a refresh reseeds, what it refuses to overwrite, and
// what an evict leaves alone. The provider is a callable, so no server is involved.

#include <lemon/model_manager.h>
#include <lemon/models/alias_manager.h>
#include <lemon/models/cloud_rows.h>
#include <lemon/models/store.h>
#include <lemon/models/store_snapshot.h>

#include <algorithm>

#include <condition_variable>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

static void test_refresh_discarded_after_a_racing_evict() {
    // The listing call parks until the evict has gone through, so the refresh
    // fetches with the pre-eviction generation while holding no store lock.
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    size_t raced_result = 0;

    int calls = 0;
    CloudRows rows(store, [&](const std::string&) {
        // Captured before the wait: the newer refresh's increment must not
        // change which listing this callback returns when it resumes.
        const int call = ++calls;
        if (call == 1) {
            // Only the raced refresh parks; a newer refresh must be able to
            // publish while it waits.
            std::unique_lock<std::mutex> lock(m);
            entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
        }
        // The stale listing carries two models the provider no longer
        // lists, the fresh one a differently-named model: a stale
        // publication would be visible in the store's contents, not just
        // in the count.
        return call == 1
                   ? std::vector<ModelInfo>{listed("alpha", "p1"), listed("beta", "p1")}
                   : std::vector<ModelInfo>{listed("gamma", "p1")};
    });

    std::thread in_flight([&] { raced_result = rows.refresh("p1"); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }
    check("an evict under an in-flight refresh has nothing to take yet",
          rows.evict("p1") == 0);
    // A newer refresh publishes before the raced one resumes.
    check("a newer refresh publishes while the raced one waits",
          rows.refresh("p1") == 1);
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    in_flight.join();

    // The raced refresh discards its stale listing: only the fresh model
    // stays, and the retained count reports it.
    check("the raced refresh leaves the newer refresh's row",
          store.read()->find("gamma") != nullptr);
    check("the stale listing's models never appear",
          store.read()->find("alpha") == nullptr &&
              store.read()->find("beta") == nullptr);
    check("and reports the retained row count", raced_result == 1);

    // Without a newer refresh the discard reports zero: the evict left
    // nothing to count.
    std::mutex m2;
    std::condition_variable cv2;
    bool entered2 = false;
    bool release2 = false;
    size_t raced2_result = 1;

    int calls2 = 0;
    CloudRows rows2(store, [&](const std::string&) {
        if (++calls2 == 1) {
            std::unique_lock<std::mutex> lock(m2);
            entered2 = true;
            cv2.notify_all();
            cv2.wait(lock, [&] { return release2; });
        }
        // A distinctly-named stale listing: a discarded refresh would have
        // republished it, so its absence is the assertion.
        return std::vector<ModelInfo>{listed("stale", "p1")};
    });

    std::thread in_flight2([&] { raced2_result = rows2.refresh("p1"); });
    {
        std::unique_lock<std::mutex> lock(m2);
        cv2.wait(lock, [&] { return entered2; });
    }
    check("a second evict clears the republished rows", rows2.evict("p1") == 1);
    {
        std::lock_guard<std::mutex> lock(m2);
        release2 = true;
    }
    cv2.notify_all();
    in_flight2.join();

    check("a raced refresh without a newer one reports zero", raced2_result == 0);
    check("and the store keeps neither the evicted nor the stale rows",
          store.read()->find("gamma") == nullptr &&
              store.read()->find("stale") == nullptr);
}

static void test_newer_refresh_supersedes_without_an_evict() {
    // Refresh ordering does not need an eviction: starting a newer refresh
    // invalidates one still in flight, so a fetch holding deleted
    // credentials can never publish over its successor's listing.
    lemon::models::AliasManager aliases{""};
    ModelStore store{aliases};

    std::mutex m;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    size_t raced_result = 0;

    int calls = 0;
    CloudRows rows(store, [&](const std::string&) {
        const int call = ++calls;
        if (call == 1) {
            std::unique_lock<std::mutex> lock(m);
            entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
        }
        return call == 1
                   ? std::vector<ModelInfo>{listed("stale", "p1")}
                   : std::vector<ModelInfo>{listed("fresh", "p1")};
    });

    std::thread in_flight([&] { raced_result = rows.refresh("p1"); });
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait(lock, [&] { return entered; });
    }
    // No eviction anywhere: the newer refresh's start alone supersedes the
    // parked one.
    check("a newer refresh publishes while the older one waits",
          rows.refresh("p1") == 1);
    {
        std::lock_guard<std::mutex> lock(m);
        release = true;
    }
    cv.notify_all();
    in_flight.join();

    check("the superseded refresh discards without any eviction",
          raced_result == 1);
    check("only the newer listing stays",
          store.read()->find("fresh") != nullptr &&
              store.read()->find("stale") == nullptr);
}

int main() {
    test_refresh_reseeds_one_provider();
    test_refresh_leaves_everyone_else_alone();
    test_refresh_does_not_take_a_held_name();
    test_rows_a_listing_left_undressed();
    test_evict_and_the_empty_ask();
    test_refresh_discarded_after_a_racing_evict();
    test_newer_refresh_supersedes_without_an_evict();

    if (g_failures != 0) {
        std::printf("\n%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("\nAll cloud row checks passed\n");
    return 0;
}
