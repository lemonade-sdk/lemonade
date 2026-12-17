#pragma once

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/configured/backend_definition.h"

namespace lemon::backends {

class ConfiguredBackendOps final : public BackendOps {
public:
    explicit ConfiguredBackendOps(std::shared_ptr<const BackendDefinition> definition);
    std::string device_family(const std::string& family, const std::string& name) const override;
    void populate_metadata(ModelInfo& info, const BackendOpsContext& context) const override;
    std::string resolve_checkpoint_path(const ModelInfo& info, const CheckpointResolveContext& context) const override;
    std::string find_imported_checkpoint(const std::string& import_directory) const override;
    const models::ArtifactLayout* checkpoint_layout(const models::CheckpointRef& checkpoint) const override;
    bool acquires_lazily(const std::string& checkpoint_type) const override;
    bool resolves_download_protocol(const std::string& protocol) const override;
    std::optional<std::vector<std::pair<std::string, std::string>>> runtime_devices(const std::string& backend) const override;
    std::string validate_registration_checkpoint(const std::string& checkpoint) const override;
    std::string validate_checkpoint_file(const std::string& resolved_path) const override;
    std::string validate_load(const ModelInfo& info) const override;
    std::optional<std::vector<std::string>> model_backends(const ModelInfo& info) const override;
    std::string checkpoint_revision(const ModelInfo& info, const std::string& type) const override;
    std::optional<double> streaming_memory_pool_gb(const ModelInfo& info, double system_ram_gb,
                                                   double device_pool_gb) const override;
    DownloadPolicy plan_download(const ModelInfo& info, const BackendOpsContext& context) const override;
    bool is_downloaded(const ModelInfo& info, const BackendOpsContext& context) const override;
    void download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                        const BackendOpsContext& context) const override;
    void remove_self_managed_model(const ModelInfo& info) const override;
    bool invalidates_cache_after_download() const override;
    std::vector<ModelInfo> discover_models(const BackendOpsContext& context) const override;
    std::string resolve_version(const std::string& backend, const std::string& file_version) const override;
    InstallCheck check_install(const std::string& backend, bool binary_found) const override;
    std::optional<UnavailableState> classify_unavailable(const std::string& backend, const std::string& install_error,
                                                         const std::string& install_command) const override;
    models::RepoListing latest_listing(const models::FetchableRepository& repository,
                                       const std::string& repo_id) const override;
    InstallParams install_params(const InstallContext& context) const;
    BackendSpec::BuildMatchesFn build_matches() const;
    BackendSpec::ResolveAssetFn resolve_asset_fn() const;
    BackendSpec::AdditionalAssetsFn additional_assets_fn() const;
    BackendSpec::AssetHashFn asset_hash_fn() const;
private:
    std::string model_management_kind() const;
    const std::shared_ptr<const BackendDefinition> definition_;
    const BackendOps* artifact_hook_ = nullptr;
    const BackendOps* profile_ops_ = nullptr;
};

}
