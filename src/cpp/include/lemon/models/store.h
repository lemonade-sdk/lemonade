#pragma once

#include <lemon/models/catalog_descriptor.h>
#include <lemon/models/composition.h>
#include <lemon/models/store_snapshot.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace lemon {

struct ModelInfo;

namespace models {

class ModelArtifactStore;
class AliasManager;
struct FilterReasons;
class CatalogSet;
class ModelCatalog;

// The published model set, and the only ways to read it or change it.
//
// A read takes one shared_ptr and never waits: publishing swaps a new snapshot in rather
// than editing what readers hold. A change either patches -- one writer at a time, on the
// draft the last publish left -- or composes a whole set, which is slow enough (catalogs,
// disk, backends) that it runs outside the writer and commits only if nothing was written
// in the meantime.
class ModelStore {
public:
    // The compose a stale set triggers, installed by the owner: composing reads catalogs,
    // registries, the machine probe and saved options, all of which live behind
    // ModelComposition. With none installed the store never builds, answering from what it
    // has published.
    using Composer = std::function<CompositionResult()>;

    // `aliases` must outlive the store.
    explicit ModelStore(const AliasManager& aliases, Composer composer = {});
    ~ModelStore();

    // Reads, all of which take a current set first: a request arriving after an
    // invalidation waits for the one rebuild behind it. `read()`, `find()` and
    // `resolved_paths_for()` never wait.
    std::shared_ptr<const StoreSnapshot> current();

    // The only place a requested name becomes a model.
    std::optional<ResolvedModel> resolve(const std::string& requested);
    bool exists(const std::string& requested);
    // Throws when no row answers; the nullable question is `find()`.
    std::shared_ptr<const ModelInfo> info(const std::string& name);
    // The nullable question, without waiting. Aliases the published set, so the row
    // survives a publish for as long as the shared_ptr is held. Takes a canonical id.
    std::shared_ptr<const ModelInfo> find(const std::string& canonical_id) const;
    std::string resolve_name(const std::string& name);
    std::string public_name_for(const std::string& canonical_id);
    std::string rejection_reason(const std::string& canonical_id);
    std::map<std::string, ModelInfo> supported_models();
    std::map<std::string, ModelInfo> downloaded_models();
    std::map<std::string, std::filesystem::path> resolved_paths_for(
        const std::string& canonical_id) const;

    // The one read allowed to change the set: a row saying `downloaded` whose bytes are
    // gone is corrected for every reader. Which bytes belong to a row stays the artifact
    // store's question.
    bool is_downloaded(const ModelArtifactStore& artifacts, const std::string& name,
                       ModelInfo* installed = nullptr);

    // Never null. `valid` false means the set is empty and the caller should build.
    std::shared_ptr<const StoreSnapshot> read() const;

    // What the last build composed, in precedence order.
    std::vector<CatalogDescriptor> descriptors() const;

    // Rises on every publish, so a slow read can tell whether what it started from is
    // still current.
    std::uint64_t generation() const;

    // Locks the writer mutex without opening a write scope, so an operation
    // that changes no rows can be ordered against publication without
    // republishing a snapshot on exit (a Write would publish on destruction
    // even when the draft is unchanged).
    std::unique_lock<std::mutex> writer_lock();

    // Bumps the invalidation epoch so a compose that started before the
    // change refuses to commit, without publishing or marking the set
    // stale. Must be called while holding the lock from writer_lock().
    void bump_invalidation_epoch_locked();

    // Marks the published set stale: the next read composes a new one. Nothing is copied
    // and nothing is published here, so invalidating twice and rebuilding once bumps the
    // generation once -- from the rebuild that changed the set, which is what a
    // generation is for.
    void invalidate();

    // A patch: one writer at a time, published when the scope ends. The draft starts as
    // the published set, so a change edits rows and leaves the rest alone.
    // One write scope. Holding it is what publishes: the draft is the live map until this
    // releases, and the snapshot readers hold is untouched until then.
    //
    // A scope must never contain a call into a collaborator - the facade, a backend, an
    // ingest entry point - because a collaborator answers reads, and a read taken while the
    // writer is held waits on a lock the read itself could release only by finishing work that
    // may want the writer. Callers that need both take the read first, then the write.
    class Write {
      public:
        explicit Write(ModelStore& store);
        Write(const Write&) = delete;
        Write& operator=(const Write&) = delete;
        ~Write();

        std::map<std::string, ModelInfo>& draft();

        // False when there is nothing published to patch, which the next read builds.
        bool cache_valid() const;
        // For a change nothing here can patch: the next read composes a set afresh.
        void invalidate_cache();

        // An invalidation epoch, bumped by either invalidation. A compose compares it
        // against the one it started from, so a persist that lands mid-compose refuses the
        // compose instead of being buried under it. Bumping `generation` here was rejected:
        // it counts published sets, and an invalidation publishes nothing.

      private:
        friend class ModelStore;
        Write(ModelStore& store, std::unique_lock<std::mutex> lock);
        ModelStore& store_;
        std::unique_lock<std::mutex> lock_;
    };

    // A compose: probes on construction, and holds the builder while a candidate is
    // being put together. Committing installs the set with the catalogs that produced it;
    // it refuses when a write landed after the probe, because the candidate predates that
    // change and cannot simply land on top of it.
    class Build {
      public:
        explicit Build(ModelStore& store);
        Build(const Build&) = delete;
        Build& operator=(const Build&) = delete;
        ~Build();

        // True when the published set already answers: compose nothing.
        bool up_to_date() const { return up_to_date_; }

        bool commit(std::map<std::string, ModelInfo>&& composed,
                    std::shared_ptr<const FilterReasons> reasons,
                    std::vector<std::shared_ptr<ModelCatalog>> catalogs);

      private:
        ModelStore& store_;
        std::uint64_t based_on_ = 0;
        std::uint64_t based_on_invalidation_ = 0;
        bool up_to_date_ = false;
        std::unique_lock<std::mutex> builder_;
    };

    // The compose loop, where "build the set if it is stale" lives. A compose that a
    // concurrent write predated yields and tries again rather than clobbering it.
    void ensure_current(const std::function<CompositionResult()>& compose);

    // Patches: bringing the published set in line with one thing that changed. Each
    // reads disk against the published view and takes the writer only for the rows.

    // A model's bytes appeared or went away; collections routing through it follow.
    // For a missing-file correction, pass the original row and hold its snapshot until this call returns.
    void patch_download(const ModelArtifactStore& artifacts, const std::string& model_name,
                        bool downloaded, const ModelInfo* downloaded_info = nullptr);

    // Gone rather than misplaced: a registration leaves the set, a built-in stays.
    void patch_removed(const std::string& model_name);

    // Onto the caller's write scope, so a saved file and its row are never apart.
    static void patch_options(std::map<std::string, ModelInfo>& draft, const ModelInfo& info);

  private:
    friend class ModelStoreTest;

    // Derives the tables beside the set. The source is emptied: a published set is
    // never mutated in place afterwards.
    void publish_locked(std::map<std::string, ModelInfo> models,
                        std::shared_ptr<const FilterReasons> reasons);
    bool cache_valid_locked() const;

    Composer composer_;
    const AliasManager& aliases_;

    mutable std::mutex writer_mutex_;
    std::mutex builder_mutex_;
    std::map<std::string, ModelInfo> draft_;
    std::shared_ptr<const StoreSnapshot> snapshot_;
    std::unique_ptr<CatalogSet> catalogs_;
    std::uint64_t generation_ = 0;
    // Counts invalidations, published sets aside. See Write::invalidate_cache.
    std::uint64_t invalidations_ = 0;
    bool cache_valid_ = false;
};

}  // namespace models
}  // namespace lemon
