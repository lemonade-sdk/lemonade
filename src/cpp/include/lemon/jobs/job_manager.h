#pragma once

#include "lemon/jobs/job_ops.h"
#include "lemon/jobs/job_types.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lemon {
namespace jobs {

class JobManager {
public:
    JobManager(std::string cache_dir, std::string config_dir, OpRegistry registry);
    ~JobManager();

    // Interrupts the active job and stops the worker. Call it before unloading models:
    // the active job holds the router's exclusive slot, which an unload waits for.
    void shutdown();

    std::string create(const std::string& name, std::vector<StepRecord> steps, json inputs, bool mesh_peer = false);
    json list() const;
    std::optional<Job> get(const std::string& id) const;
    bool is_mesh_peer(const std::string& id) const;
    bool pause(const std::string& id);
    bool interrupt(const std::string& id);
    bool resume(const std::string& id);
    bool remove(const std::string& id, bool& active_out);

private:
    struct Control {
        std::atomic<bool> pause_requested{false};
        std::atomic<bool> interrupt_requested{false};
        std::atomic<bool> delete_requested{false};
        CancelFlag cancel{false};
    };

    void worker_main();
    void execute(const std::string& id, const std::shared_ptr<Control>& ctrl);
    void persist_locked();
    void load_from_disk();
    void enqueue_locked(const std::string& id);
    std::shared_ptr<Control> control_for_locked(const std::string& id);

    std::string storage_path_;
    OpRegistry registry_;

    mutable std::mutex mutex_;
    // Held for the whole of shutdown(): two callers must not both join worker_.
    std::mutex shutdown_mutex_;
    std::condition_variable cv_;
    std::map<std::string, Job> jobs_;
    std::map<std::string, std::shared_ptr<Control>> controls_;
    std::vector<std::string> order_;
    std::deque<std::string> queue_;
    std::string active_id_;
    uint64_t id_counter_ = 0;
    bool stop_ = false;
    std::thread worker_;
};

}
}
