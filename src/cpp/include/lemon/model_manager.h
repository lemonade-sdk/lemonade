#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "models/alias_manager.h"
#include "models/backend_availability.h"
#include "models/catalog_descriptor.h"
#include "models/catalog_fetch_clock.h"
#include "models/change_notifier.h"
#include "models/cloud_rows.h"
#include "models/download_progress.h"
#include "models/ingest.h"
#include "models/model_errors.h"
#include "models/model_info.h"
#include "models/registry_documents.h"
#include "models/registry_id.h"
#include "models/registry_types.h"
#include "models/recipe_options_store.h"
#include "models/store.h"
#include "models/sync_service.h"
#include "models/update_scan.h"
#include "recipe_options.h"
#include "utils/cancel_token.h"

namespace lemon {

namespace backends {
enum class DownloadPolicy : int;
}  // namespace backends

class CloudProviderRegistry;
class DirectoryWatcher;
class ModelRegistry;

using json = nlohmann::json;
using models::RegistryId;

namespace models {

class ModelComposition;
class ArtifactSource;
struct CheckpointStatus;
class FetchableRepository;
struct ArtifactRef;
class CatalogAccumulator;
class CatalogSet;
class ModelArtifactStore;
class ModelCatalog;
struct CatalogSetDeps;
struct FilterReasons;
struct HostFilter;
struct ResolvedModel;
struct StoreSnapshot;
class ArtifactSourceResolver;
}  // namespace models

// Everything the composition root needs. Server fills it in; a test points the
// same struct at fixture paths and fixture catalogs.
struct ModelManagerConfig {
    std::string cache_dir;  // empty: whatever utils::get_cache_dir() resolves to
    std::string extra_models_dir;
    CloudProviderRegistry* cloud_providers = nullptr;  // Not owned
    std::function<std::string()> default_model_source;
    std::function<json()> model_catalogs;
    std::vector<std::shared_ptr<models::ModelCatalog>> extra_catalogs;

    // What this machine can run, read at the start of every rebuild; empty probes the
    // hardware. A caller that means a particular machine says so here.
    std::function<models::BackendAvailability(const std::map<std::string, ModelInfo>&)> availability;

    // The single seam that picks the repository answering for a checkpoint, threaded
    // unchanged into every consumer, pull and update scan alike; empty binds the real
    // host. A test that wants to watch a download end to end answers here instead.
    std::function<std::unique_ptr<models::FetchableRepository>(const models::ArtifactRef& ref)>
        repository_for;
    std::function<bool()> automatic_model_source;
    std::function<std::string()> default_pull_source;
};

class ModelManager {
public:

    explicit ModelManager(ModelManagerConfig config);

    // The paths-only shorthand.
    explicit ModelManager(const std::string& extra_models_dir = "");

    // Joins the watcher thread: its callback locks the store, declared after
    // directory_watcher_ and so freed first.
    ~ModelManager();

    CloudProviderRegistry* cloud_registry() const { return cloud_registry_; }

    json model_sources();

    // The registry a pull of this model reads: what the model was registered with
    // wins over the server-wide default.
    RegistryId download_source_for(const ModelInfo& info) const;

    // The ArtifactSource for one checkpoint.
    std::unique_ptr<models::ArtifactSource> source_for(
        const ModelInfo& info, const std::string& checkpoint_type) const;

    // Every checkpoint of this model, present or not, straight from the
    // sources a pull would use. The wire's checkpoint_status[] is this list.
    std::vector<models::CheckpointStatus> checkpoint_status(const ModelInfo& info) const;

    // Unfiltered: see models::KnownModels.

    // Drop the model's own registration, if it has one. Rows the catalog re-creates
    // have none.

    // Refresh discovered models for one provider. Looks up creds via the
    // registry, calls CloudServer::discover_models, and re-seeds the
    // provider's entries (drop-then-add semantics). No-op + warning if the
    // provider has no resolvable key. Returns the number of models present
    // after refresh. Throws never — errors logged, empty result returned.
    std::size_t refresh_cloud_models(const std::string& provider);

    // Drop every cached model for one provider (used by uninstall). Returns
    // the count removed. Doesn't touch the registry — caller already did.
    std::size_t evict_cloud_models(const std::string& provider);

    // Records a credential replacement for one provider (a key saved or
    // replaced): invalidates refreshes still in flight from before it, so
    // one holding deleted credentials cannot publish over the successor's
    // rows. The key save's own refresh starts afterwards and publishes.
    void note_credential_change(const std::string& provider);

    // Runs `transition` while holding the credential-transition lock: the
    // auth routes' check-and-evict (credential clear) and their key save
    // must not interleave, or a stale check evicts a successor key's rows
    // and its in-flight discovery discards beside a valid key. Auth events
    // are rare human actions, so one lock for all providers costs nothing
    // and never grows; `transition` must not run a discovery fetch (that
    // takes up to 15 s and does not need this ordering).
    void with_auth_transition(const std::function<void()>& transition);

    // Count of currently-cached cloud models for a provider. For system-info.
    std::size_t count_cloud_models(const std::string& provider) const;

    // Invalidate the models cache (e.g. after backend install/uninstall)
    void invalidate_models_cache(bool reset_pull_sources = false);

    // The two change signals; see models/change_notifier.h. Fires only when a routing
    // policy could have changed.
    void on_models_changed(std::function<void(std::uint64_t)> subscriber);
    void on_model_updated(std::function<void(const std::string&)> subscriber);

    // Server also calls this once at startup, so a subscriber starts from an
    // authoritative set instead of waiting for the first change.
    void notify_models_changed();

    // Snapshot generation, for consumers that need currency not a callback.
    std::uint64_t models_generation() const;

    std::set<std::string> active_helper_models();

    // Get all supported models from server_models.json
    // The published set as a pointer: a consumer answering a question about one
    // model, or walking rows without editing them, reads this instead of copying.
    std::shared_ptr<const models::StoreSnapshot> snapshot();

    // The store's read side: `read()` hands out the published set, and the snapshot answers
    // the questions about it. A write scope needs a non-const ModelStore, so nothing that
    // receives this can hold the store's writer.
    const models::ModelStore& store() const { return store_; }

    // The one site that binds a checkpoint to a source. It hands out sources and
    // repositories, and no way to write anything.
    const models::ArtifactSourceResolver& resolver() const { return *resolver_; }

    // An owned map keyed by the names clients use, for the wire sites that serialize
    // it; the rename across canonical ids is what forces the copy.
    std::map<std::string, ModelInfo> get_supported_models();

    // Get downloaded models
    std::map<std::string, ModelInfo> get_downloaded_models();


    // Register a user model
    void register_user_model(const std::string& model_name,
                            const json& model_data,
                            const std::string& source, bool allow_backend_args);

    // Register or validate a model definition without downloading its files.
    // Uses the same registration path as download_model.
    void register_model(const std::string& model_name,
                       const json& model_data,
                       bool allow_missing_checkpoint,
                       bool replace_existing, bool allow_backend_args);

    // Register (if needed) and download a model
    void download_model(const std::string& model_name,
                       const json& model_data,
                       bool do_not_upgrade,
                       DownloadProgressCallback progress_callback,
                       const utils::CancelToken& cancel, bool allow_backend_args);

    // Download a model
    void ensure_downloaded_for_load(const std::string& name, ModelInfo& info, bool do_not_upgrade = false,
                                    const utils::CancelToken& cancel = utils::CancelToken());
    void download_registered_model(const ModelInfo& info,
                                bool do_not_upgrade = false,
                                DownloadProgressCallback progress_callback = nullptr,
                                const utils::CancelToken& cancel = utils::CancelToken());

    void fetch_for_load(const ModelInfo& info, models::RegistryPlanProvider& provider,
                        const utils::CancelToken& cancel) {
        ingest_->fetch_model(info, false, nullptr, cancel, &provider);
    }

    // Search a remote catalog. Throws std::runtime_error for a source that has
    // no search to give.
    RegistrySearchResponse search_registry(const std::string& source,
                                           const std::string& query,
                                           std::size_t limit,
                                           RegistrySearchFormat format) const;

    // Delete a model
    void delete_model(const std::string& model_name);

    // The rows of a listing: the models given, plus one row per alias that resolves
    // to one of them, keyed by the alias. Pointers into `listed`.
    std::vector<std::pair<std::string, const ModelInfo*>> listing_rows(
        const std::map<std::string, ModelInfo>& listed);

    // One requested name to one model: normalize, snapshot precedence, then the
    // alias map. Every surface that accepts a model name answers through this.
    std::optional<models::ResolvedModel> resolve(const std::string& requested);

    // A requested alias settles to the model it points at; anything else passes
    // through. Every surface that acts on a model name goes through this.
    std::string canonical_for_request(const std::string& requested);

    // Aliases: one map, held here, delegated everywhere.
    std::map<std::string, std::string> aliases() const;
    bool set_alias(const std::string& alias, const std::string& target, std::string& err_msg);
    bool remove_alias(const std::string& alias);
    std::optional<std::string> resolve_alias(const std::string& alias_or_name) const;

    // Clean up orphaned files from multi-repo models downloaded in old layout
    nlohmann::json cleanup_orphaned_cache(bool dry_run);

    // Get model info by name
    ModelInfo get_model_info(const std::string& model_name);

    // Get per-model file inventory for the Files tab.
    std::vector<ModelFileInfo> list_model_files(const std::string& model_name);

    // Resolve a public model reference to its canonical internal name.
    std::string resolve_model_name(const std::string& model_name);

    // Get the public name exposed by Lemonade APIs for a canonical model name.
    std::string get_public_model_name(const std::string& model_name);

    // Check if model exists (in filtered list based on system capabilities)
    bool model_exists(const std::string& model_name);

    // Validate a collection (recipe="collection.omni") registration request.
    // Returns nullopt on success, or a user-facing error message on failure.
    // Used by /pull request validation and as a defensive guard in download_model.
    std::optional<std::string> validate_collection_request(
        const std::string& model_name, const nlohmann::json& model_data);

    // Check if model exists in the raw registry (before filtering)
    // Returns true even for NPU models on systems without NPU
    bool model_exists_unfiltered(const std::string& model_name);

    // Get the reason why a model was filtered out (empty string if not filtered)
    // Returns a user-friendly message explaining why the model is not available
    std::string get_model_filter_reason(const std::string& model_name);

    // Real-backend recipes with nothing runnable on this system because every
    // one of their built-in models was filtered out by the system-memory
    // heuristic (and no user model fills the gap). Callers use this to hide such
    // backends from the recipe/backends listing. Recipes filtered for
    // hardware/OS reasons are excluded (they keep their "unsupported" display).
    // Builds the cache if needed.
    std::set<std::string> recipes_with_all_models_filtered();

    // Check if model is downloaded
    bool is_model_downloaded(const std::string& model_name);

    using UpdateCheckResult = models::UpdateScanResult;

    // Check downloaded models for updates in their configured remote registry.
    // Fetches the latest commit SHA for each model's repo and compares it
    // with the cached commit. Sets update_available on models whose upstream
    // repo has changed and clears stale flags for repos that were successfully
    // verified as current. If targets is non-empty, restricts check to specified targets.
    // Safe to call from a background thread — locks are internal.
    UpdateCheckResult check_updates(const std::vector<std::string>& targets = {});


    // Check if model should be automatically updated when updates are detected
    bool should_auto_update(const ModelInfo& info) const;

    // Cancel active model synchronization.
    void cancel_sync();


    using SyncEnqueueResult = models::SyncService::Enqueued;

    // Query model sync status (running state, active/pending targets, completed count, or specific sync_id outcome)
    json sync_status(uint64_t sync_id = 0) const;

    // Synchronously queue targets for sync. Returns dispatch result with sync_id and whether sync was already in progress.
    SyncEnqueueResult enqueue_sync(const std::vector<std::string>& target_models = {}, bool attach_if_running = false);

    // Shutdown waits here, so a download cannot outlive the store it wrote.
    void wait_until_sync_idle();

    // Trigger sync/update of specified or all outdated models.
    // When target_models is empty, targets all downloaded outdated models.
    // If dry_run is true, returns update status without downloading files.
    json sync_models(const std::vector<std::string>& target_models = {}, bool dry_run = false, bool attach_if_running = false);


    // The artifact store's answer, exposed for the HTTP and Ollama layers.
    backends::DownloadPolicy download_policy(const ModelInfo& info) const;



    // Get shared model-hub cache directory (respects HF_HUB_CACHE, HF_HOME, and platform defaults)
    std::string get_hf_cache_dir() const;

    // Set extra models directory for GGUF discovery.
    // Starts/stops an inotify (Linux) / kqueue (macOS) watcher that
    // automatically refreshes the model cache when files are added or
    // removed in the directory.
    void set_extra_models_dir(const std::string& dir);

    // The catalogs a build reads changed: rebuild and publish.
    void catalog_set_changed();

    // Per-architecture default recipe options (loaded from resources).
    // Override global config defaults but are overridden by model-level recipe_options.
    json get_architecture_defaults(const std::string& architecture) const;


    // One model's options in a single read: its own persisted entry, the
    // layering that stands beneath it, and what `changes` (null clears a key)
    // would resolve to — applied without persisting anything. The last two are
    // null for a name the store does not know; `saved` still answers.
    json options(const std::string& name, const json& changes = nullptr);

    // Merge changes into the model's recipe_options.json entry, persist and
    // publish, and return the new entry. A null value erases that key. Atomic
    // with respect to other writers of the same entry.
    json set_options(const std::string& name, const json& changes);

    // Replace the model's recipe_options.json entry, returning the new entry.
    // An empty object erases the entry rather than persisting `{}`.
    json replace_options(const std::string& name, const json& saved,
                         bool allow_backend_args);


private:

    // Locks the store and publishes on release, so a mutating path cannot forget to

    class StoreWrite {
      public:
        explicit StoreWrite(ModelManager& manager) : write_(manager.store_) {}
        StoreWrite(const StoreWrite&) = delete;
        StoreWrite& operator=(const StoreWrite&) = delete;

        // The published set, editable until this goes out of scope.
        std::map<std::string, ModelInfo>& draft() { return write_.draft(); }
        bool cache_valid() const { return write_.cache_valid(); }
        void invalidate_cache() { write_.invalidate_cache(); }

      private:
        models::ModelStore::Write write_;
    };



    // Internal to the facade: called from its own mutating paths.
    void forget_registered_model(const std::string& canonical_model_name);
    void save_model_options(ModelInfo& info, bool allow_backend_args);
    void start_directory_watcher();

    static json load_server_models();
    json load_architecture_defaults();

    // Remove a user model entry from user_models.json (no file deletion).
    void unregister_user_model(const std::string& model_name);

    static std::string get_user_models_file();
    std::string get_recipe_options_file();

    // The authored layer of build_recipe_options()'s ladder, read from the
    // registry row. Takes no store lock.
    json registry_recipe_options(const std::string& cache_key);
    json write_saved_model_options(const std::string& model_name, const json& options, bool merge,
                                   bool allow_backend_args);

    // Cache management
    void build_cache();

    // The host reads a catalog set needs; see models::CatalogSetDeps.
    models::CatalogSetDeps make_catalog_deps(std::map<std::string, json>& json_recipe_options);
    std::vector<ModelInfo> scan_extra_models(const models::CatalogAccumulator& claimed);

    // Fills info.resolved_paths from the artifact store, adopting a complete
    // repository from the extra models directory when the managed cache lacks it.
    void resolve_all_model_paths(ModelInfo& info);

    // Discover independent GGUF models, excluding complete registered cache files.
    std::map<std::string, ModelInfo> discover_extra_models(
        const std::set<std::filesystem::path>& registered_paths = {}) const;

    // Declaration order is initialization order: config_ is first because
    // extra_models_dir_ and alias_manager_ read it. registries_ and recipe_options_ build
    // from static helpers and read no member, so they are safe where they stand.
    ModelManagerConfig config_;
    std::string extra_models_dir_;  // Secondary directory for GGUF model discovery
    models::AliasManager alias_manager_;
    models::RegistryDocuments registries_;
    RecipeOptionsStore recipe_options_;
    json architecture_defaults_;  // Per-architecture recipe option overlays (from resources)
    CloudProviderRegistry* cloud_registry_ = nullptr;  // Not owned
    std::function<std::string()> default_model_source_provider_;
    std::unique_ptr<DirectoryWatcher> directory_watcher_;

    models::ModelChangeNotifier change_notifier_;

    // Serializes an options write end to end: store mutation plus the matching
    // cache patch. The store orders its own state; this keeps the two in step so
    // two concurrent writers cannot leave the cache holding the earlier entry.
    std::mutex recipe_options_write_mutex_;

    std::shared_ptr<const models::CatalogFetchClock> catalog_fetch_clock_ =
        std::make_shared<models::CatalogFetchClock>();
    // The published model set, its catalogs and the rules for changing either. Declared
    // before what reads it: destruction runs in reverse.
    models::ModelStore store_;
    std::unique_ptr<models::ArtifactSourceResolver> resolver_;
  private:

    UpdateCheckResult run_update_scan(const std::vector<std::string>& targets);
    models::SyncService::Deps make_sync_deps();
    models::ModelIngest::Deps make_ingest_deps();
    std::unique_ptr<models::ModelComposition> make_composition();


    // Declared last so it dies first: the worker joins before the store it
    // publishes to does.
    const std::unique_ptr<models::ModelArtifactStore> artifacts_;
    // Fetches registry bytes; also the ArtifactFetchService the backends ask.
    std::unique_ptr<models::ModelIngest> ingest_;
    // Everything a set needs that no catalog can answer for itself.
    const std::unique_ptr<models::ModelComposition> composition_;
    models::SyncService sync_;
    // A provider's rows in that store, for the moments that cannot wait for a build.
    models::CloudRows cloud_rows_;
    // Orders the auth routes' credential transitions against each other;
    // see with_auth_transition().
    std::mutex auth_transition_mutex_;
    // One row moved is not worth composing a set over.
};

} // namespace lemon
