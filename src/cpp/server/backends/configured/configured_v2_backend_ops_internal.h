#pragma once

#include "backend_definition_runner_internal.h"

namespace lemon::backends {

class ConfiguredV2BackendOps final : public BackendOps {
public:
    explicit ConfiguredV2BackendOps(std::shared_ptr<const DefinitionRunner> runner, std::shared_ptr<const LaunchServices> memory_services = {})
        : runner_(std::move(runner)), memory_services_(std::move(memory_services)) {}
    std::optional<double> auto_context_kv_budget_gib(const ModelInfo& model, double available_gib) const override;
    void resolve_runtime_options(const ModelInfo& model, RecipeOptions& options) const override;
    InstallParams install_params(const InstallContext& context) const;
    std::string resolve_version(const std::string& backend, const std::string& version) const override;
    InstallCheck check_install(const std::string& backend, bool found) const override;
    void populate_metadata(ModelInfo& info, const BackendOpsContext&) const override;
    std::string validate_registration_checkpoint(const std::string& checkpoint) const override;
    std::string validate_checkpoint_file(const std::string& path) const override;
    std::string find_imported_checkpoint(const std::string& path) const override;
    std::string resolve_checkpoint_path(const ModelInfo&, const CheckpointResolveContext&) const override;
    std::string checkpoint_revision(const ModelInfo& info, const std::string& type) const override;
    bool is_downloaded(const ModelInfo&, const BackendOpsContext&) const override;
    void download_model(const ModelInfo&, bool, DownloadProgressCallback, const BackendOpsContext&) const override;
    std::vector<std::string> external_copies(const ModelInfo& info, const std::string& models_root) const override;
    void forget_external_copies(const ModelInfo& info, const std::string& models_root) const override;
    void add_implied_checkpoints(ModelInfo& info) const override;
    std::string validate_load(const ModelInfo& info) const override;
private:
    const std::shared_ptr<const DefinitionRunner> runner_;
    const std::shared_ptr<const LaunchServices> memory_services_;
};

}
