#include <lemon/models/cloud_rows.h>

#include <lemon/models/model_info.h>
#include <lemon/models/store_snapshot.h>
#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <utility>

namespace lemon {
namespace models {

namespace {
// The recipe a provider's listing reports, and the only one these rows own.
constexpr const char* kCloudRecipe = "cloud";
}  // namespace

CloudRows::CloudRows(ModelStore& store, List list) : store_(store), list_(std::move(list)) {}

std::uint64_t CloudRows::register_refresh(const std::string& provider) {
    std::lock_guard<std::mutex> lock(generations_mutex_);
    InFlight& state = generations_[provider];
    ++state.refreshes;
    return state.generation;
}

void CloudRows::note_credential_change(const std::string& provider) {
    // Ordered with publication like an eviction, but without opening a
    // write scope: a Write would republish the snapshot on exit even though
    // this operation changes no rows, invalidating concurrent rebuilds.
    // Locking the writer mutex directly orders the bump with publication
    // and has no publication side effect. Bumping the store's invalidation
    // epoch too refuses a catalog build that started before the save, so
    // it cannot publish a listing fetched under the old credential.
    auto lock = store_.writer_lock();
    store_.bump_invalidation_epoch_locked();
    bump_generation(provider);
}

std::uint64_t CloudRows::generation(const std::string& provider) {
    std::lock_guard<std::mutex> lock(generations_mutex_);
    auto it = generations_.find(provider);
    return it == generations_.end() ? 0 : it->second.generation;
}

void CloudRows::bump_generation(const std::string& provider) {
    std::lock_guard<std::mutex> lock(generations_mutex_);
    // Only an in-flight refresh can be invalidated by this evict; one that
    // starts afterwards registers fresh and publishes. No entry means no
    // refresh to invalidate — and nothing to remember.
    auto it = generations_.find(provider);
    if (it != generations_.end()) {
        ++it->second.generation;
    }
}

void CloudRows::release_refresh(const std::string& provider) {
    std::lock_guard<std::mutex> lock(generations_mutex_);
    auto it = generations_.find(provider);
    if (it == generations_.end()) return;
    if (--it->second.refreshes == 0) {
        generations_.erase(it);
    }
}

std::size_t CloudRows::refresh(const std::string& provider) {
    if (provider.empty() || !list_) {
        return 0;
    }

    // Registration precedes the fetch: an evict or a credential change
    // that lands while this refresh is out bumps the generation and this
    // refresh discards at publication, even when the eviction itself takes
    // no rows yet.
    const std::uint64_t fetched_at = register_refresh(provider);

    // Releases the registration however this refresh ends: a stranded
    // count would make every later evict invalidate the provider's
    // refreshes forever.
    struct Release {
        CloudRows* rows;
        const std::string& provider;
        ~Release() { rows->release_refresh(provider); }
    } release{this, provider};

    // The same listing the catalogs enumerate, so a refresh and a build cannot disagree
    // about what a provider has. Runs outside the writer lock because a slow provider can
    // take 15 s.
    const std::vector<ModelInfo> models = list_(provider);

    ModelStore::Write write(store_);

    // The fetch ran without the lock: an evict (credential deletion, uninstall)
    // may have dropped this provider's rows in the meantime. Publishing then
    // would resurrect them beside a deleted key — discard instead. A refresh
    // started after the evict captures the new generation and publishes.
    if (generation(provider) != fetched_at) {
        // The caller reports this number as models_discovered: report the
        // number of this provider's rows currently in the draft rather
        // than this fetch's discarded listing. That is zero whenever the
        // draft holds none — after an eviction with no newer refresh,
        // when a newer refresh published an empty listing, or when the
        // provider never had rows.
        size_t retained = 0;
        for (const auto& [name, info] : write.draft()) {
            if (info.recipe == kCloudRecipe && info.cloud_provider == provider) {
                ++retained;
            }
        }
        LOG(INFO, "CloudRows")
            << "Cloud discovery for '" << provider
            << "' discarded: the provider's credentials changed during the fetch ("
            << retained << " row(s) currently held)" << std::endl;
        return retained;
    }

    // Reseed: drop this provider's previously-registered entries before
    // inserting the fresh list, so a model the provider stopped exposing
    // disappears. Other providers' entries are untouched.
    for (auto it = write.draft().begin(); it != write.draft().end();) {
        if (it->second.recipe == kCloudRecipe && it->second.cloud_provider == provider) {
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
    }

    LOG(INFO, "CloudRows") << "Refreshed cloud models for provider '"
                               << provider << "': " << added << " model(s)"
                               << std::endl;
    return added;
}

std::size_t CloudRows::evict(const std::string& provider) {
    if (provider.empty()) return 0;
    ModelStore::Write write(store_);
    // Invalidate any refresh in flight before the rows go, so its publication
    // (taken under the same lock) sees the bumped generation and discards.
    bump_generation(provider);
    size_t removed = 0;
    for (auto it = write.draft().begin(); it != write.draft().end();) {
        if (it->second.recipe == kCloudRecipe && it->second.cloud_provider == provider) {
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
