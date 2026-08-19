#pragma once

#include <lemon/models/artifact_fetch.h>
#include <lemon/models/registry_documents.h>
#include <lemon/models/registry_id.h>

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lemon {

struct ModelInfo;

namespace models {

class ModelStore;
struct DownloadFile;

class ArtifactSourceResolver;
class ModelArtifactStore;
class ModelChangeNotifier;

// Collection files name components by public name while a definition may carry the
// `user.` prefix from an export.
std::string bare_component_name(const std::string& name);

// False when the definition would fail partway through its own fetch.
bool collection_component_def_is_valid(const nlohmann::json& def);

// Pull and import settle through one path, so neither redefines "installed".
class IngestCollections;

class ModelIngest : public ArtifactFetchService {
  public:
    struct Deps {
        const ModelArtifactStore* artifacts;
        // The server-wide default pull source; null when none is configured.
        std::function<std::optional<RegistryId>()> default_registry_source;
        std::function<bool()> automatic_model_source;

        // The user registry and the published set it keeps in step: a registration
        // writes the entry and invalidates the store in one move.
        RegistryDocuments* registries;
        ModelStore* store;
        ModelChangeNotifier* notifier;
        // The facade's options write: its store, its file mutex, and a store patch that
        // may not be opened outside the facade.
        std::function<void(ModelInfo&, bool allow_backend_args)> save_options;
        // Refs and repositories both come from the resolver, never assembled here.
        const ArtifactSourceResolver* resolver = nullptr;
    };

    explicit ModelIngest(Deps deps);
    ~ModelIngest();

    RegistryId download_source_for(const ModelInfo& info) const override;

    void fetch_registry_artifacts(const ModelInfo& info, DownloadProgressCallback progress,
                                  const utils::CancelToken& cancel,
                                  RegistryPlanProvider* provider = nullptr) override;

    std::unique_ptr<FetchableRepository> repository_for(const ArtifactRef& ref) const override;

    // Why a `collection.omni` / `collection.router` definition cannot be registered,
    // in the words the caller returns; empty when it can.
    std::optional<std::string> validate_collection(const std::string& model_name,
                                                   const nlohmann::json& model_data);

    // Register a definition and its recipe options without fetching anything.
    // Writes, and forgets, a user registration. Each keeps the published set in step:
    // the entry and the invalidation are one move, so no reader can see one without the
    // other. A router collection also reconciles the routing-helper working set.
    void register_user_model(const std::string& model_name, const nlohmann::json& model_data,
                             const std::string& source, bool allow_backend_args);
    void unregister_user_model(const std::string& model_name);
    void forget_registered_model(const std::string& canonical_model_name);

    void register_model(const std::string& model_name, const nlohmann::json& model_data,
                        bool allow_missing_checkpoint, bool replace_existing, bool allow_backend_args);

    // Register if needed, then fetch. A `collection.omni` entry resolves its
    // components and fetches each one.
    void pull(const std::string& model_name, const nlohmann::json& model_data,
              bool do_not_upgrade, DownloadProgressCallback progress,
              const utils::CancelToken& cancel, bool allow_backend_args);

    // Fetch an already-registered model, serialized per checkpoint repository.
    void fetch_model(const ModelInfo& info, bool do_not_upgrade,
                     DownloadProgressCallback progress,
                     const utils::CancelToken& cancel = utils::CancelToken(),
                     RegistryPlanProvider* provider = nullptr);

    // Disk state only: no request, no registration.
    void populate_from_cached_manifest(ModelInfo& info);  // forwards to the collection unit

  private:
    friend class IngestCollections;

    void register_user_models(
        const std::vector<std::pair<std::string, nlohmann::json>>& models,
        const std::string& source, bool allow_backend_args);

    // Cycle-detecting form used by the collection fan-out. `visited` holds the
    // collection names entered on the current call chain; re-entering one throws.
    void pull(const std::string& model_name, const nlohmann::json& model_data,
              bool do_not_upgrade, DownloadProgressCallback progress,
              std::set<std::string>& visited, bool register_only,
              bool allow_missing_checkpoint, bool replace_existing,
              const utils::CancelToken& cancel, bool allow_backend_args);

    void download_from_registry(const ModelInfo& info, DownloadProgressCallback progress_callback,
                                const utils::CancelToken& cancel, RegistryPlanProvider* provider) const;
    void download_from_manifest(const nlohmann::json& manifest,
                                std::map<std::string, std::string>& headers,
                                DownloadProgressCallback progress_callback,
                                const utils::CancelToken& cancel,
                                const std::function<void(const DownloadFile&, std::size_t, std::uint64_t)>& file_completed) const;

    const ModelArtifactStore& artifacts() const;

    // The row for a name, copied: a pull edits what it is handed.
    ModelInfo require_info(const std::string& name) const;

    // A name the registries still carry though the host filter dropped it.
    bool registered_anywhere(const std::string& name) const;

    void persist_size(const std::string& canonical_model_name) const;

    Deps deps_;

    std::unique_ptr<IngestCollections> collections_;

    // Serializes downloads that write the same repository's `.partial` files.
    std::mutex download_locks_mutex_;
    std::map<std::string, std::shared_ptr<std::mutex>> download_locks_;
};

}  // namespace models
}  // namespace lemon
