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

    // Records a credential replacement for one provider (a key saved or
    // replaced): bumps the generation when a refresh is in flight, so that
    // refresh discards at publication instead of publishing over the
    // successor's rows. Refreshes started afterwards capture the new
    // generation and publish. With no refresh in flight there is nothing
    // to invalidate and no entry is created.
    void note_credential_change(const std::string& provider);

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

    // Registers a refresh and returns the generation it publishes against.
    // Registration precedes the fetch: an evict or a credential change
    // that lands while this refresh is out bumps the generation and the
    // refresh discards at publication. Refreshes that overlap without a
    // credential change both publish (last publisher reseeds).
    std::uint64_t register_refresh(const std::string& provider);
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
