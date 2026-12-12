#include "lemon/error_types.h"
#include "lemon/server/download_manager.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

using lemon::DownloadManager;
using Clock = std::chrono::steady_clock;

static int g_failures = 0;

static void check(const char* name, bool ok) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++g_failures;
}

// Two loads need the same backend: the first waits without a cancel flag, the second
// cancels. Only the second waiter stops; the shared install and the first wait go on.
static void test_canceled_waiter_leaves_the_install_running() {
    DownloadManager downloads;
    std::atomic<bool> release{false};
    std::atomic<bool> install_finished{false};
    auto install = [&](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        install_finished.store(true);
    };

    std::atomic<bool> first_done{false};
    std::thread first([&] {
        downloads.run_tracked("backend:test", "backend", "test", install);
        first_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    std::atomic<bool> cancel{false};
    std::string second_error;
    Clock::time_point second_stopped;
    std::thread second([&] {
        try {
            downloads.run_tracked("backend:test", "backend", "test", install, &cancel);
        } catch (const std::runtime_error& e) {
            second_error = e.what();
        }
        second_stopped = Clock::now();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto canceled_at = Clock::now();
    cancel.store(true);
    second.join();

    check("wait: the canceled waiter stops with \"load cancelled\"", second_error == "load cancelled");
    check("wait: it stops within a second of the cancel",
          second_stopped - canceled_at < std::chrono::seconds(1));
    check("wait: the shared install is still running", !install_finished.load() && !first_done.load());

    release.store(true);
    first.join();
    check("wait: the install finishes for the waiter that stayed",
          install_finished.load() && first_done.load());
}

static void test_exclusive_install_rejects_joiners() {
    for (bool existing_exclusive : {false, true}) {
        DownloadManager downloads;
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        auto install = [&](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
            started.store(true);
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        downloads.start("backend:strata:rocm", "backend", "strata:rocm",
                        install, true, existing_exclusive);
        while (!started.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));

        bool rejected = false;
        try {
            downloads.run_tracked("backend:strata:rocm", "backend", "strata:rocm",
                                  install, nullptr, !existing_exclusive);
        } catch (const lemon::BackendInstallBusyException&) {
            rejected = true;
        }
        check(existing_exclusive ? "wait: ordinary install cannot join a runtime switch"
                                 : "wait: runtime switch cannot join an ordinary install",
              rejected);
        release.store(true);
        downloads.cancel_all();
    }
}

static void test_runtime_metadata_follows_job() {
    DownloadManager downloads;
    const std::string id = "backend:strata:rocm";
    try {
        downloads.run_tracked(id, "backend", "strata:rocm",
            [](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
                throw std::runtime_error("download failed");
            }, nullptr, true, "inkling");
    } catch (const std::runtime_error&) {}
    auto jobs = downloads.list();
    check("wait: failed runtime switch retains its requested runtime",
          jobs.size() == 1 && jobs[0].value("strata_runtime", "") == "inkling");

    std::atomic<bool> release{false};
    auto ordinary = [&](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
        while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };
    const auto restarted = downloads.start(id, "backend", "strata:rocm", ordinary);
    check("wait: replacement ordinary install clears old runtime metadata",
          restarted.contains("strata_runtime") && restarted["strata_runtime"] == "");
    release.store(true);
    downloads.cancel_all();
}

static void test_contention_type_survives_worker() {
    DownloadManager downloads;
    bool caught = false;
    try {
        downloads.run_tracked("backend:strata:rocm", "backend", "strata:rocm",
            [](lemon::DownloadProgressCallback, lemon::utils::CancelToken) {
                throw lemon::BackendInstallBusyException("install in progress");
            });
    } catch (const lemon::BackendInstallBusyException& e) {
        caught = std::string(e.what()) == "install in progress";
    }
    check("wait: installation contention retains its type through the worker", caught);
}

int main() {
    test_canceled_waiter_leaves_the_install_running();
    test_exclusive_install_rejects_joiners();
    test_runtime_metadata_follows_job();
    test_contention_type_survives_worker();
    if (g_failures) {
        std::printf("%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS (0 failures)\n");
    return 0;
}
