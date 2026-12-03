#pragma once

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/configured/backend_definition.h"

namespace lemon::backends {

class ConfiguredBackendOps final : public BackendOps {
public:
    explicit ConfiguredBackendOps(std::shared_ptr<const BackendDefinition> definition);
    void populate_metadata(ModelInfo& info, const BackendOpsContext& context) const override;
    std::string resolve_checkpoint_path(const ModelInfo& info, const CheckpointResolveContext& context) const override;
    std::string find_imported_checkpoint(const std::string& import_directory) const override;
    const models::ArtifactLayout* checkpoint_layout(const models::CheckpointRef& checkpoint) const override;
    bool acquires_lazily(const std::string& checkpoint_type) const override;
    bool resolves_download_protocol(const std::string& protocol) const override;
    std::optional<std::vector<std::pair<std::string, std::string>>> runtime_devices(const std::string& backend) const override;
    std::string validate_registration_checkpoint(const std::string& checkpoint) const override;
    std::string validate_checkpoint_file(const std::string& resolved_path) const override;
    InstallParams install_params(const InstallContext& context) const;
private:
    const std::shared_ptr<const BackendDefinition> definition_;
    const BackendOps* artifact_hook_ = nullptr;
};

}
