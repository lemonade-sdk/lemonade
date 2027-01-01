#pragma once

#include <lemon/models/store.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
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
    // untouched. Returns how many rows it holds. A refresh that a later one for the same
    // provider, or an evict() of it, overtook publishes nothing. `rebound` receives the names that now stand
    // for another upstream id, which a model loaded under the old one still forwards.
    std::size_t refresh(const std::string& provider,
                        std::vector<std::string>* rebound = nullptr);

    // Drops one provider's rows, leaving every other source alone. Returns how many went.
    std::size_t evict(const std::string& provider);

    std::size_t count(const std::string& provider) const;

private:
    ModelStore& store_;
    List list_;
    std::mutex refresh_mutex_;
    std::map<std::string, std::uint64_t> latest_refresh_;
    // Every upstream id a name stood for since refresh() last published it, whether
    // refresh() or a build published the row: a model may have been loaded under any of
    // them. Kept across evict(): a model loaded before its row was dropped still forwards
    // its id.
    std::map<std::string, std::set<std::string>> bound_checkpoints_;
};

}  // namespace models
}  // namespace lemon
