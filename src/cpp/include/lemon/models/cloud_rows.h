#pragma once

#include <lemon/models/store.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace lemon {

struct ModelInfo;

namespace models {

// The rows a cloud provider's listing put in the store. A build picks the listing up by
// asking the provider; these are for the moments that cannot wait for a build — a client
// added or removed a key, or asked what a provider has right now.
class CloudRows {
public:
    // The provider's current listing. It must not throw: no key, a plaintext-only policy
    // or an upstream failure all mean "nothing listed".
    using List = std::function<std::vector<ModelInfo>(const std::string& provider)>;

    CloudRows(ModelStore& store, List list);

    // Reseeds one provider: what it stopped listing disappears, other providers are
    // untouched. Returns how many rows it holds. A refresh that raced a credential
    // change or eviction discards its result instead of republishing dropped rows.
    std::size_t refresh(const std::string& provider);

    // Drops one provider's rows, leaving every other source alone. Returns how many went.
    std::size_t evict(const std::string& provider);

    std::size_t count(const std::string& provider) const;

private:
    // Bookkeeping for the refreshes currently in flight on one provider:
    // the generation they fetched under, and how many are still out. An
    // evict bumps the generation so a raced refresh discards at
    // publication; the entry dies with the last refresh, so the map stays
    // bounded by the providers being refreshed right now rather than by
    // every name an eviction ever saw.
    struct InFlight {
        std::uint64_t generation = 0;
        std::size_t refreshes = 0;
    };

    // Starts a refresh: bumps the provider's generation and registers the
    // refresh under it, so any refresh still in flight from before this
    // one discards at publication — latest listing wins, and one holding
    // deleted credentials can never publish over a successor's rows.
    std::uint64_t start_refresh(const std::string& provider);
    // The generation the provider's registered refreshes publish against.
    std::uint64_t generation(const std::string& provider);
    void bump_generation(const std::string& provider);
    // Ends one registration; the provider's entry is released when the
    // last in-flight refresh completes.
    void release_refresh(const std::string& provider);

    ModelStore& store_;
    List list_;
    std::mutex generations_mutex_;
    std::map<std::string, InFlight> generations_;
};

}  // namespace models
}  // namespace lemon
