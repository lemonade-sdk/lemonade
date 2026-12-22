#include <lemon/models/cloud_rows.h>

#include <lemon/models/model_info.h>
#include <lemon/models/store_snapshot.h>
#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

namespace lemon {
namespace models {

namespace {
// The recipe a provider's listing reports, and the only one these rows own.
constexpr const char* kCloudRecipe = "cloud";
}  // namespace

CloudRows::CloudRows(ModelStore& store, List list) : store_(store), list_(std::move(list)) {}

std::size_t CloudRows::refresh(const std::string& provider,
                               std::vector<std::string>* rebound) {
    if (provider.empty() || !list_) {
        return 0;
    }

    std::uint64_t ticket = 0;
    {
        std::lock_guard<std::mutex> lock(refresh_mutex_);
        ticket = ++latest_refresh_[provider];
    }

    // The same listing the catalogs enumerate, so a refresh and a build cannot disagree
    // about what a provider has. Runs outside the writer lock because a slow provider can
    // take 15 s.
    const std::vector<ModelInfo> models = list_(provider);

    // Listings can come back in the reverse of the order they were asked for, and only
    // the last one asked for saw the provider as it is configured now.
    std::lock_guard<std::mutex> lock(refresh_mutex_);
    if (latest_refresh_[provider] != ticket) {
        LOG(INFO, "CloudRows") << "Dropped a listing for provider '" << provider
                               << "' that a later refresh overtook" << std::endl;
        return count(provider);
    }

    ModelStore::Write write(store_);

    // Reseed: drop this provider's previously-registered entries before
    // inserting the fresh list, so a model the provider stopped exposing
    // disappears. Other providers' entries are untouched.
    for (auto it = write.draft().begin(); it != write.draft().end();) {
        if (it->second.recipe == kCloudRecipe && it->second.cloud_provider == provider) {
            // A row a build published, such as the one a restart brings back, was never
            // seen by a refresh. An id already remembered is the older one and stays.
            last_checkpoints_.try_emplace(it->first, it->second.checkpoint());
            it = write.draft().erase(it);
        } else {
            ++it;
        }
    }

    size_t added = 0;
    for (const auto& m : models) {
        if (m.recipe != kCloudRecipe || m.model_name.empty()) continue;
        // Match a build's precedence exactly: emplace, don't overwrite.
        // Any pre-existing entry under the same bare cache key wins - whether
        // it's an FLM model, another cloud provider that discovered first, or
        // a builtin/extra/user record. This provider's previously-registered
        // entries are already cleared above, so emplace here is symmetric
        // with a build and immune to a fast /cloud/auth racing past an
        // already-populated cache.
        ModelInfo info = m;
        // The listing populates name/checkpoint/labels/context/cost but
        // not recipe_options; Router needs it to construct CloudServer.
        info.recipe_options = RecipeOptions(kCloudRecipe, json::object());
        auto [it, inserted] = write.draft().emplace(info.model_name, std::move(info));
        if (!inserted) {
            LOG(INFO, "CloudRows")
                << "Cloud discovery for '" << provider << "' skipping '"
                << it->first << "': name already held (recipe="
                << it->second.recipe << ")" << std::endl;
            continue;
        }
        ++added;
        const auto [bound, first_time] =
            last_checkpoints_.try_emplace(it->first, it->second.checkpoint());
        if (!first_time && bound->second != it->second.checkpoint()) {
            bound->second = it->second.checkpoint();
            if (rebound != nullptr) {
                rebound->push_back(it->first);
            }
        }
    }

    LOG(INFO, "CloudRows") << "Refreshed cloud models for provider '"
                               << provider << "': " << added << " model(s)"
                               << std::endl;
    return added;
}

std::size_t CloudRows::evict(const std::string& provider) {
    if (provider.empty()) return 0;
    // Same order as refresh(): the remembered ids first, then the store.
    std::lock_guard<std::mutex> lock(refresh_mutex_);
    ModelStore::Write write(store_);
    size_t removed = 0;
    for (auto it = write.draft().begin(); it != write.draft().end();) {
        if (it->second.recipe == kCloudRecipe && it->second.cloud_provider == provider) {
            last_checkpoints_.try_emplace(it->first, it->second.checkpoint());
            it = write.draft().erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    if (removed > 0) {
        LOG(DEBUG, "CloudRows") << "Evicted " << removed
                                    << " cloud model(s) for provider '"
                                    << provider << "'" << std::endl;
    }
    return removed;
}

std::size_t CloudRows::count(const std::string& provider) const {
    auto snapshot = store_.read();
    return std::count_if(snapshot->models.begin(), snapshot->models.end(),
                         [&](const auto& kv) {
                             return kv.second.recipe == kCloudRecipe &&
                                    kv.second.cloud_provider == provider;
                         });
}

}  // namespace models
}  // namespace lemon
