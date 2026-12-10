#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "lemon/models/download_progress.h"
#include "lemon/server/route_error.h"
#include "lemon/utils/cancel_token.h"

namespace lemon {

// A desktop client that reloads or opens a new tab must find a model or backend
// download still running, so the server owns those jobs and their threads. Pull and
// install also send their progress as an event stream built here.
class DownloadManager {
public:
    using Operation = std::function<void(DownloadProgressCallback, utils::CancelToken)>;

    ~DownloadManager();

    // Starts operation on a worker thread under id, or returns the job already running
    // under that id. Exclusive operations reject an existing job and cannot be joined.
    nlohmann::json start(const std::string& id, const std::string& type,
                         const std::string& display_name, Operation operation,
                         bool show_before_progress = true, bool exclusive = false,
                         const std::string& strata_runtime = {});

    // Same server-owned job, but waits for an install required by a model load.
    // No-op installations without a download stay hidden from the download list.
    // A set `cancel` stops this caller's wait with "load cancelled"; the job itself
    // goes on, since other callers may be waiting for the same install.
    void run_tracked(const std::string& id, const std::string& type,
                     const std::string& display_name, Operation operation,
                     std::atomic<bool>* cancel = nullptr, bool exclusive = false,
                     const std::string& strata_runtime = {});

    // Snapshots of every visible job, expiring completed jobs past their grace period.
    nlohmann::json list();

    // Applies a pause, cancel or remove action. Sets status to 404 for an unknown job
    // and to ApiRoute::kArgInvalid's 400 for an unknown action; the returned body is the
    // response either way.
    nlohmann::json control(const std::string& id, const std::string& action, int& status);
    static const RouteError kDownloadNotFound;

    // Asks every worker to stop and joins it. Workers capture this object, so they must
    // never outlive it.
    void cancel_all();

    // Runs operation on the calling thread, writing its progress to sink as
    // progress/complete/error server-sent events.
    static void stream(const Operation& operation, httplib::DataSink& sink);

    static nlohmann::ordered_json job_schema();
    static nlohmann::ordered_json event_schema();

private:
    struct Job {
        std::string id;
        std::string type;
        std::string display_name;
        std::string status;
        std::string cancel_action;
        std::string error;
        std::string strata_runtime;
        bool install_busy = false;
        nlohmann::json progress;
        uint64_t completed_files_bytes = 0;
        uint64_t current_file_bytes_total = 0;
        int current_file_index = -1;
        bool cancel_requested = false;
        // The worker hands this flag to the transfer as a CancelToken, so a cancel
        // stops bytes on the next socket tick, not only at the next progress report.
        std::atomic<bool> cancel_flag{false};
        // Set by the worker's progress callback once the downloader has actually
        // observed a pause/cancel request and stopped before completion. This
        // prevents a late UI request from overriding a successful operation that
        // already returned normally.
        bool stop_acknowledged = false;
        bool running = false;
        bool visible = true;
        bool exclusive = false;
        std::chrono::steady_clock::time_point terminal_since;
        // Protects worker publication/join. A job can be visible in the registry
        // while start() is still joining the previous worker; removals and
        // shutdown must wait until the new worker thread is either assigned or
        // known to be absent before deciding whether to join.
        mutable std::mutex worker_mutex;
        std::thread worker;
    };

    std::shared_ptr<Job> start_job(const std::string& id, const std::string& type,
                                   const std::string& display_name, Operation operation,
                                   bool show_before_progress, bool exclusive,
                                   const std::string& strata_runtime);
    static nlohmann::json progress_to_json(const DownloadProgress& progress);
    static nlohmann::json job_to_json(const std::shared_ptr<Job>& job);
    static bool is_visible(const std::shared_ptr<Job>& job);
    static void join(const std::shared_ptr<Job>& job);

    std::mutex mutex_;
    std::condition_variable completed_cv_;
    std::map<std::string, std::shared_ptr<Job>> jobs_;
};

} // namespace lemon
