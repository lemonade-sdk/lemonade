#pragma once

#include <lemon/models/registry_types.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <string>

namespace lemon {
namespace models {

// Remote registries rate-limit their search APIs per address or token, and one
// lemond serves every client on the machine. This answers a repeated search from
// memory, lets identical searches in flight share one upstream request, and stops
// asking a registry that answered 429 until its Retry-After has passed.
// In-memory deliberately: a restart asks the registry once.
class RegistrySearchCache {
  public:
    using Clock = std::chrono::steady_clock;
    using Fetch = std::function<RegistrySearchResponse()>;

    struct Request {
        RegistryId source;
        std::string query;
        std::size_t limit = 0;
        RegistrySearchFormat format = RegistrySearchFormat::Any;
        RegistrySearchKind kind = RegistrySearchKind::Llm;
    };

    struct Policy {
        std::chrono::seconds ttl{300};
        std::size_t max_entries = 128;
        // Applies when a 429 names no Retry-After.
        std::chrono::seconds cooldown{60};
        std::chrono::seconds max_cooldown{900};
    };

    RegistrySearchCache();
    explicit RegistrySearchCache(Policy policy,
                                 std::function<Clock::time_point()> now = Clock::now);

    // Calls `fetch` only when no fresh answer is stored, no identical search is
    // already running and the registry is not cooling down. Rethrows what `fetch`
    // threw, to the caller and to every search that waited on it; a cooling
    // registry throws RegistrySearchError(429) with the seconds left to wait.
    RegistrySearchResponse search(const Request& request, const Fetch& fetch) const;

  private:
    struct Entry {
        RegistrySearchResponse response;
        Clock::time_point stored_at;
    };

    void store_locked(const std::string& key, const RegistrySearchResponse& response,
                      Clock::time_point now) const;

    Policy policy_;
    std::function<Clock::time_point()> now_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, Entry> entries_;
    mutable std::map<std::string, std::shared_future<RegistrySearchResponse>> in_flight_;
    mutable std::map<std::string, Clock::time_point> cooling_until_;
};

}  // namespace models
}  // namespace lemon
