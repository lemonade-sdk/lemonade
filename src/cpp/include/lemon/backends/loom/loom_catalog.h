#pragma once

#include "lemon/backends/loom/loom_bundle.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lemon {
namespace backends {
namespace loom {

inline constexpr const char* kBundleOrganization = "loom-fun";

struct TextResponse {
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers;
};

struct CatalogTransport {
    std::string list_url;
    std::function<TextResponse(const std::string& url, std::atomic<bool>* stop)> get;
    std::function<std::string(const std::string& repo_id, const std::string& revision,
                              const std::string& path)> file_url;
    std::function<std::string(const std::string& repo_id)> refs_url;
};

struct CatalogOptions {
    std::chrono::seconds ttl{900};
    std::chrono::seconds retry_after{120};
    std::chrono::seconds deadline{60};
    int workers = 8;
};

std::string organization_list_url(const std::string& endpoint, const std::string& organization);

class BundleCatalog {
public:
    using Notify = std::function<void()>;

    explicit BundleCatalog(std::filesystem::path cache_file, CatalogOptions options = {});
    ~BundleCatalog();

    BundleCatalog(const BundleCatalog&) = delete;
    BundleCatalog& operator=(const BundleCatalog&) = delete;

    std::vector<ListedBundle> refresh(const CatalogTransport& transport);
    bool refresh_due();
    std::vector<ListedBundle> poll(const CatalogTransport& transport, Notify on_change);
    std::vector<ListedBundle> cached();
    void wait_idle();
    void quiesce();

private:
    struct Entry {
        std::string sha;
        std::optional<ListedBundle> bundle;
    };

    void load_locked();
    bool save_locked() const;
    std::vector<ListedBundle> snapshot_locked() const;
    std::string fingerprint_locked() const;
    bool refresh_due_locked() const;
    bool worker_busy_locked() const;
    void run_background(CatalogTransport transport);

    std::filesystem::path cache_file_;
    CatalogOptions options_;
    std::mutex mutex_;
    std::mutex refresh_mutex_;
    bool loaded_ = false;
    bool unsaved_ = false;
    std::map<std::string, Entry> entries_;
    std::chrono::steady_clock::time_point fresh_until_{};
    std::chrono::steady_clock::time_point retry_at_{};
    std::thread worker_;
    std::shared_future<void> worker_done_;
    bool accepting_notifications_ = false;
    Notify pending_notify_;
    std::atomic<bool> stopping_{false};
};

}  // namespace loom
}  // namespace backends
}  // namespace lemon
