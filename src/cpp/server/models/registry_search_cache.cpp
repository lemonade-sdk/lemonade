#include "lemon/models/registry_search_cache.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <exception>
#include <iterator>
#include <utility>

namespace lemon {
namespace models {

namespace {

// Registries match queries case-insensitively, so "Qwen" and "qwen" are one search.
std::string cache_key(const RegistrySearchCache::Request& request) {
    std::string query = request.query;
    std::transform(query.begin(), query.end(), query.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return request.source.str() + '\n' + query + '\n' + std::to_string(request.limit) + '\n' +
           std::to_string(static_cast<int>(request.format)) + '\n' +
           registry_search_kind_name(request.kind);
}

}  // namespace

RegistrySearchCache::RegistrySearchCache() : RegistrySearchCache(Policy{}) {}

RegistrySearchCache::RegistrySearchCache(Policy policy, std::function<Clock::time_point()> now)
    : policy_(policy), now_(std::move(now)) {}

RegistrySearchResponse RegistrySearchCache::search(const Request& request,
                                                   const Fetch& fetch) const {
    const std::string key = cache_key(request);
    const std::string source = request.source.str();
    std::promise<RegistrySearchResponse> promise;
    std::shared_future<RegistrySearchResponse> running;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = now_();
        if (const auto hit = entries_.find(key); hit != entries_.end()) {
            if (now - hit->second.stored_at < policy_.ttl) return hit->second.response;
            entries_.erase(hit);
        }
        if (const auto shared = in_flight_.find(key); shared != in_flight_.end()) {
            running = shared->second;
        } else {
            if (const auto cooling = cooling_until_.find(source); cooling != cooling_until_.end()) {
                if (now < cooling->second) {
                    const auto left = std::chrono::ceil<std::chrono::seconds>(cooling->second - now);
                    const int seconds = static_cast<int>(std::max<std::int64_t>(left.count(), 1));
                    throw RegistrySearchError(
                        429,
                        remote_registry_display_name(request.source) +
                            " is rate-limiting searches; try again in " +
                            std::to_string(seconds) + " s",
                        seconds);
                }
                cooling_until_.erase(cooling);
            }
            in_flight_.emplace(key, promise.get_future().share());
        }
    }
    if (running.valid()) return running.get();

    try {
        RegistrySearchResponse response = fetch();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            in_flight_.erase(key);
            store_locked(key, response, now_());
        }
        promise.set_value(response);
        return response;
    } catch (const RegistrySearchError& error) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            in_flight_.erase(key);
            if (error.status_code() == 429) {
                const auto wait = error.retry_after_seconds() > 0
                    ? std::min<std::chrono::seconds>(
                          std::chrono::seconds(error.retry_after_seconds()), policy_.max_cooldown)
                    : policy_.cooldown;
                cooling_until_[source] = now_() + wait;
            }
        }
        promise.set_exception(std::current_exception());
        throw;
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            in_flight_.erase(key);
        }
        promise.set_exception(std::current_exception());
        throw;
    }
}

void RegistrySearchCache::store_locked(const std::string& key,
                                       const RegistrySearchResponse& response,
                                       Clock::time_point now) const {
    if (policy_.max_entries == 0 || policy_.ttl.count() <= 0) return;
    for (auto it = entries_.begin(); it != entries_.end();) {
        it = now - it->second.stored_at >= policy_.ttl ? entries_.erase(it) : std::next(it);
    }
    while (entries_.size() >= policy_.max_entries) {
        const auto oldest = std::min_element(
            entries_.begin(), entries_.end(), [](const auto& lhs, const auto& rhs) {
                return lhs.second.stored_at < rhs.second.stored_at;
            });
        entries_.erase(oldest);
    }
    entries_[key] = Entry{response, now};
}

}  // namespace models
}  // namespace lemon
