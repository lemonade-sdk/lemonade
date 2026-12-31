// The auth-transition lock orders the routes' credential operations against
// each other: the uninstall route's registry removal + row eviction and the
// install route's registration + key storage are each one atomic transition,
// so an uninstall/reinstall pair of the same provider linearizes — a
// reinstall sequenced after an uninstall registers past the eviction and its
// discovery publishes, instead of a stale generation bump discarding a valid
// listing beside an installed, authenticated provider. The provider is a
// loopback HTTP server, so the discovery fetch is real.

#include <lemon/cloud_provider_registry.h>
#include <lemon/model_manager.h>

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

using lemon::CloudProviderRegistry;
using lemon::ModelManager;
using lemon::ModelManagerConfig;

static int g_failures = 0;

static void check(const std::string& name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name.c_str());
    if (!ok) ++g_failures;
}

int main() {
    std::printf("=== Cloud auth transition Unit Tests ===\n\n");

    httplib::Server svr;
    std::atomic<int> listing_calls{0};
    std::atomic<bool> park_enabled{false};
    std::mutex park_m;
    std::condition_variable park_cv;
    bool parked = false;
    bool release = false;

    const int port = svr.bind_to_any_port("127.0.0.1");
    check("loopback provider bound", port > 0);
    svr.Get("/v1/models", [&](const httplib::Request&, httplib::Response& res) {
        if (park_enabled.exchange(false)) {
            std::unique_lock<std::mutex> lock(park_m);
            parked = true;
            park_cv.notify_all();
            // Bounded so a failed discovery can never hang the test.
            park_cv.wait_for(lock, std::chrono::seconds(10), [&] { return release; });
        }
        ++listing_calls;
        res.set_content(R"json({"data": [
            {"id": "acme-model", "owned_by": "acme", "supports_chat": true}
        ]})json", "application/json");
    });
    svr.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
        res.status = 404;
        res.set_content("not found", "text/plain");
    });
    std::thread server_thread([&svr]() { svr.listen_after_bind(); });
    svr.wait_until_ready();
    const std::string base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1";

    CloudProviderRegistry registry;
    ModelManagerConfig config;
    config.cloud_providers = &registry;
    ModelManager manager(config);

    const auto install_op = [&](const std::string& key) {
        // The install route's transition: registration + optional key
        // storage under one lock; discovery after it.
        manager.with_auth_transition([&] {
            registry.install("acme", base_url);
            registry.set_allow_insecure_http("acme", true);
            registry.set_runtime_key("acme", key);
        });
    };
    const auto uninstall_op = [&] {
        // The uninstall route's transition: registry removal + row eviction
        // under one lock.
        bool removed = false;
        size_t evicted = 0;
        manager.with_auth_transition([&] {
            removed = registry.uninstall("acme");
            if (removed) evicted = manager.evict_cloud_models("acme");
        });
        return std::pair<bool, size_t>{removed, evicted};
    };

    // Setup: an installed, authenticated provider with one row published.
    install_op("k1");
    check("setup: the provider is installed and authenticated",
          registry.is_installed("acme") && registry.auth_state("acme").runtime_key_set);
    check("setup: discovery publishes the listing",
          manager.refresh_cloud_models("acme") == 1);
    check("setup: the row is in the catalog", manager.count_cloud_models("acme") == 1);

    // Scenario 1 — the uninstall lands while the reinstall's discovery is
    // parked mid-fetch: the raced refresh discards (nothing retained) and
    // the final state is a consistently uninstalled provider with an empty
    // catalog.
    {
        park_enabled = true;
        size_t raced_result = 99;
        std::thread reinstall([&] {
            install_op("k2");
            raced_result = manager.refresh_cloud_models("acme");
        });
        bool got_park = false;
        {
            std::unique_lock<std::mutex> lock(park_m);
            got_park = park_cv.wait_for(lock, std::chrono::seconds(10),
                                        [&] { return parked; });
        }
        check("uninstall mid-flight: the reinstall's discovery reached the parked fetch",
              got_park);
        const auto [removed, evicted] = uninstall_op();
        check("uninstall mid-flight: the registry entry is removed", removed);
        check("uninstall mid-flight: the published row is evicted", evicted == 1);
        {
            std::lock_guard<std::mutex> lock(park_m);
            release = true;
        }
        park_cv.notify_all();
        reinstall.join();
        check("uninstall mid-flight: the raced discovery discards", raced_result == 0);
        check("uninstall mid-flight: the catalog is empty",
              manager.count_cloud_models("acme") == 0);
        check("uninstall mid-flight: the provider stays uninstalled",
              !registry.is_installed("acme") && !registry.auth_state("acme").runtime_key_set);
    }

    // Scenario 2 — the reinstall is sequenced after the uninstall: its
    // discovery starts past the eviction and publishes. This is the
    // interleaving the atomic transitions exist to protect: the end state
    // must be an installed, authenticated provider WITH its rows.
    {
        install_op("k3");
        const size_t discovered = manager.refresh_cloud_models("acme");
        check("reinstall after uninstall: discovery publishes",
              discovered == 1 && manager.count_cloud_models("acme") == 1);
        check("reinstall after uninstall: the provider is installed and authenticated",
              registry.is_installed("acme") && registry.auth_state("acme").runtime_key_set);
    }

    // Scenario 3 — a reinstall that moves the endpoint invalidates a
    // refresh still fetching from the old one: the stale listing cannot
    // publish over the new endpoint's rows.
    {
        httplib::Server svr2;
        const int port2 = svr2.bind_to_any_port("127.0.0.1");
        check("endpoint-reinstall: second loopback provider bound", port2 > 0);
        svr2.Get("/v1/models", [&](const httplib::Request&, httplib::Response& res) {
            res.set_content(R"json({"data": [
                {"id": "acme-model-2", "owned_by": "acme", "supports_chat": true},
                {"id": "acme-model-3", "owned_by": "acme", "supports_chat": true}
            ]})json", "application/json");
        });
        svr2.Get("/v1/model/info", [](const httplib::Request&, httplib::Response& res) {
            res.status = 404;
            res.set_content("not found", "text/plain");
        });
        std::thread server2_thread([&svr2]() { svr2.listen_after_bind(); });
        svr2.wait_until_ready();
        const std::string base_url2 = "http://127.0.0.1:" + std::to_string(port2) + "/v1";

        // The provider is installed on the first URL with one published row.
        install_op("k4");
        check("endpoint-reinstall: setup row published",
              manager.refresh_cloud_models("acme") == 1);

        // Park a refresh fetching from the old URL, then move the endpoint
        // under the install route's transition (endpoint read before and
        // after registration, invalidation when it changed).
        {
            std::lock_guard<std::mutex> lock(park_m);
            parked = false;
            release = false;
        }
        park_enabled = true;
        size_t raced_result = 99;
        std::thread stale_refresh([&] { raced_result = manager.refresh_cloud_models("acme"); });
        bool got_park = false;
        {
            std::unique_lock<std::mutex> lock(park_m);
            got_park = park_cv.wait_for(lock, std::chrono::seconds(10),
                                        [&] { return parked; });
        }
        check("endpoint-reinstall: the stale refresh reached the parked fetch", got_park);
        // URL-only reinstall: the key is untouched, so only the endpoint
        // change can drive the invalidation.
        manager.with_auth_transition([&] {
            const std::string previous_base_url = registry.base_url_for("acme");
            registry.install("acme", base_url2);
            registry.set_allow_insecure_http("acme", true);
            const bool endpoint_changed =
                !previous_base_url.empty() && registry.base_url_for("acme") != previous_base_url;
            check("endpoint-reinstall: the endpoint change was detected", endpoint_changed);
            if (endpoint_changed) {
                manager.note_credential_change("acme");
            }
        });

        // Publish the new endpoint's listing before releasing the parked
        // fetch: the stale refresh must discard and report the successor's
        // rows, not republish its own listing over them.
        const size_t successor = manager.refresh_cloud_models("acme");
        check("endpoint-reinstall: the successor listing publishes", successor == 2);
        {
            std::lock_guard<std::mutex> lock(park_m);
            release = true;
        }
        park_cv.notify_all();
        stale_refresh.join();
        // A discard after the successor published reports the successor's
        // two rows; a stale publication would reseed with its one row.
        check("endpoint-reinstall: the stale fetch discards and reports the successor's rows",
              raced_result == 2);
        check("endpoint-reinstall: only the successor's listing remains",
              manager.count_cloud_models("acme") == 2);

        svr2.stop();
        server2_thread.join();
    }

    // The transition is mutually exclusive: a second participant's
    // transition cannot run while one is in progress — this is what orders
    // the uninstall's removal+eviction against the reinstall's
    // registration+key storage.
    {
        std::mutex m;
        std::condition_variable cv;
        bool holder_locked = false;  // under m
        bool holder_done = false;    // under m
        std::atomic<bool> other_entered{false};
        std::thread holder([&] {
            manager.with_auth_transition([&] {
                // Signal that the transition lock is held before the
                // competitor thread is even launched.
                {
                    std::lock_guard<std::mutex> lock(m);
                    holder_locked = true;
                }
                cv.notify_all();
                std::unique_lock<std::mutex> lock(m);
                cv.wait_for(lock, std::chrono::seconds(10),
                            [&] { return holder_done; });
            });
        });
        {
            std::unique_lock<std::mutex> lock(m);
            const bool acquired = cv.wait_for(lock, std::chrono::seconds(10),
                                              [&] { return holder_locked; });
            check("transition: the holder acquired the lock before the competitor starts",
                  acquired);
        }
        std::thread other([&] {
            manager.with_auth_transition([&] { other_entered = true; });
        });
        // Give `other` a fair chance to run while the holder blocks; a
        // broken lock would let it through immediately.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check("transition: a second transition waits while one holds the lock",
              !other_entered.load());
        {
            std::lock_guard<std::mutex> lock(m);
            holder_done = true;
        }
        cv.notify_all();
        holder.join();
        other.join();
        check("transition: the waiting transition runs after release", other_entered.load());
    }

    svr.stop();
    server_thread.join();

    std::printf("\n=== %s ===\n", g_failures == 0 ? "all passed" : "FAILURES PRESENT");
    return g_failures == 0 ? 0 : 1;
}