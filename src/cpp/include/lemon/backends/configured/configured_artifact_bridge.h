#pragma once

#include <string>

namespace lemon {
class ModelManager;
struct ModelInfo;
namespace models {
class ArtifactLayout;
struct CheckpointRef;
}
namespace backends::runtime {

const models::ArtifactLayout* configured_sibling_layout();
std::string configured_checkpoint_type(const models::CheckpointRef& checkpoint);
void acquire_lazy_artifact(ModelManager* model_manager,
                           const ModelInfo& model_info,
                           const std::string& role,
                           const std::string& beside_path,
                           bool do_not_upgrade,
                           const std::string& log_category);

}
}
