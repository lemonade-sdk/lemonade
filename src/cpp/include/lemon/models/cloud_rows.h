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
    // Credential-change generations, bumped by evict() so a refresh that was
    // in flight while rows were dropped can be told apart at publication.
    std::uint64_t generation(const std::string& provider);
    void bump_generation(const std::string& provider);

    ModelStore& store_;
    List list_;
    std::mutex generations_mutex_;
    std::map<std::string, std::uint64_t> generations_;
};

}  // namespace models
}  // namespace lemon
