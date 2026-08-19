#pragma once

#include <lemon/models/model_info.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace lemon {
namespace backends {
enum class DownloadPolicy : int;
}  // namespace backends

namespace models {

struct ArtifactSource;

// Every model the store knows, filtered or not: a model that hardware filtering
// hides still has bytes on disk, and removal has to know that. Not the name index
// in model_index.h, which answers "which canonical id owns this bare name".
using KnownModels = std::map<std::string, ModelInfo>;

// The managed-cache directory name for one repository, in that registry's namespace.
std::string repo_id_to_cache_dir_name(const std::string& repo_id,
                                      const std::string& registry_source);

// What removal did, so the caller only has to decide what to report.
struct DeleteReport {
    // A backend removed the weights it fetched for itself.
    bool delegated = false;
    // Bytes sit outside the configured models directory: nothing was removed, and
    // only the model's own registration may be forgotten.
    bool outside_managed_cache = false;
    // Remnants of an interrupted download went with it.
    bool cleaned_partial_download = false;
};

struct SupersededReport {
    std::size_t removed = 0;
    std::uint64_t bytes = 0;
    std::size_t kept_in_use = 0;
    std::size_t failed = 0;
};

struct OrphanedFile {
    std::string model;
    std::string type;
    std::string belongs_to;
    std::string path;
    std::uint64_t size = 0;
};

// What a repository cache records about the model it was fetched for. Written as
// `.lemonade_registry.json` beside the snapshots.
struct Provenance {
    std::string source;      // Registry display name, e.g. "huggingface".
    std::string repo_id;
    std::string revision;
    std::string active_snapshot_id;     // Where refs/main points now.
    std::string processed_snapshot_id;  // What this run fetched, which differs
                                        // when a cancelled pull fell back to the
                                        // snapshot already in place.
    // Only files confirmed by this pull are updated; null invalidates an entry.
    nlohmann::json verified_file_updates = nullptr;
};

struct CleanupReport {
    std::vector<OrphanedFile> orphaned;
    std::uint64_t total_bytes = 0;
};

// Where a model's bytes live, whether they are whole, and what may be removed.
// Disk mechanics only: no catalogs, no registry documents, no store lock. What a
// checkpoint *is* comes from an ArtifactSource, and the layout inside a repository
// belongs to the backend that reads it, so the store asks BackendOps for that and
// owns the cache-root arithmetic around it.
class ModelArtifactStore {
  public:
    struct Hooks {
        // Resolved per call: the models root is process configuration a running
        // server can be told about after this store exists.
        std::function<std::string()> cache_root;
        // What a checkpoint is, asked before anything touches it.
        std::function<std::unique_ptr<ArtifactSource>(const ModelInfo&, const std::string&)>
            source_for;
        // A second models directory the operator pointed at with --extra-models-dir.
        std::function<std::string()> extra_models_dir;
    };

    explicit ModelArtifactStore(Hooks hooks);

    std::string root() const;

    // See backends::DownloadPolicy.
    backends::DownloadPolicy download_policy(const ModelInfo& info) const;

    // Where one checkpoint resolves inside the managed cache. Empty for a
    // collection, which is a virtual entry with no bytes of its own.
    std::string resolve_path(const ModelInfo& info, const std::string& type,
                             const std::string& checkpoint) const;

    // The same resolution against another cache root.
    std::string resolve_path_in(const ModelInfo& info, const std::string& type,
                                const std::string& checkpoint,
                                const std::string& cache_root) const;

    // Resolve every checkpoint of one model.
    void resolve_all(ModelInfo& info) const;

    // Repoint those checkpoints at a copy found in the alternate models root.
    // `owned_paths`, when given, collects every file the adoption claims, so
    // discovery does not offer the shards again.
    bool adopt_extra_cache(ModelInfo& info,
                           std::set<std::filesystem::path>* owned_paths = nullptr) const;

    // The repository directory holding this model's copy of `repo_id`: the one in
    // the extra models root when the model was adopted from there, otherwise the
    // managed cache. An update must land where the copy it replaces lives.
    std::filesystem::path repo_cache_dir(const ModelInfo& info, const std::string& repo_id,
                                         const std::string& cache_dir_name) const;

    // Every required checkpoint present, uninterrupted, and valid to the backend
    // that reads it.
    bool complete(const ModelInfo& info) const;

    // One resolved checkpoint, present and whole.
    static bool path_complete(const std::string& path);

    // Bytes at one resolved path. Deliberately per-path, so shard aggregation
    // never happens here; directories are summed because file_size() fails on
    // them.
    static std::uint64_t size_bytes(const std::filesystem::path& path);

    // Replace a model's registry size with what its checkpoints actually occupy.
    static void refresh_on_disk_size(ModelInfo& info);

    // Unique resolved paths, with explicit checkpoint roles taking precedence over shard expansion.
    static std::vector<ModelFileInfo> list_files(const ModelInfo& info);

    // Remove what the sources say lemond wrote, per checkpoint. `all_models` is the
    // whole model map, which shared-repository scope cannot be answered without.
    DeleteReport delete_artifacts(const ModelInfo& info, const KnownModels& all_models) const;

    // Stray copies of another repository's checkpoint variant, left in a
    // repository cache. A dry run reports and deletes nothing.
    CleanupReport cleanup_orphaned_cache(const KnownModels& all_models, bool dry_run) const;

    // Repository-cache bookkeeping; see repository_provenance.h.

    std::string active_snapshot_ref(const std::filesystem::path& repo_cache_dir) const;
    std::filesystem::path active_snapshot_path(const std::filesystem::path& repo_cache_dir) const;
    void write_active_snapshot(const std::filesystem::path& repo_cache_dir,
                               const std::string& commit_hash) const;
    void remove_unused_snapshot(const std::filesystem::path& repo_cache_dir,
                                const std::string& snapshot_dir,
                                const std::string& active_ref) const;

    // After an update moved refs/main: deletes the previous version's copies of what
    // the update replaced
    SupersededReport remove_superseded_files(const std::vector<std::filesystem::path>& replaced,
                                             const KnownModels& all_models) const;

    std::string processed_snapshot_id(const std::filesystem::path& repo_cache_dir,
                                      const ModelInfo& info) const;
    // checkpoint_type defaults to main.
    void record_processed_model(const std::filesystem::path& repo_cache_dir,
                                const ModelInfo& info,
                                const Provenance& provenance,
                                const std::string& checkpoint_type = "") const;

  private:
    // The checkpoints whose bytes lemond wrote, and any recipe whose backend
    // removes its own weights.
    struct Ownership {
        std::vector<std::string> cache_dir;
        std::string delegated_recipe;
    };
    Ownership ownership_of(const ModelInfo& info) const;
    // keep: paths read in place that a repository directory may hold, so that
    // directory loses only the download's own files.
    bool cleanup_incomplete_download(const ModelInfo& info, const KnownModels& all_models,
                                     const std::vector<std::string>& keep = {}) const;

    Hooks hooks_;
};

}  // namespace models
}  // namespace lemon
