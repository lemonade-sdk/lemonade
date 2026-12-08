#pragma once

#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/server_capabilities.h"
#include "lemon/wrapped_server.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace lemon {
namespace backends {

// Serves a Loom bundle (a model card with its compiled programs and the GGUFs it
// pins) through loom-serve from ROCm/hrx-system.
class LoomServer : public WrappedServer, public IImageServer {
public:
    LoomServer(const std::string& log_level, ModelManager* model_manager,
               BackendManager* backend_manager);

    static InstallParams get_install_params(const std::string& backend, const std::string& version);

    void load(const std::string& model_name, const ModelInfo& model_info,
              const RecipeOptions& options, bool do_not_upgrade = false) override;

    json chat_completion(const json& request) override;
    json image_generations(const json& request) override;
    json image_edits(const json& request) override;
    json image_variations(const json& request) override;
    void forward_streaming_request(const std::string& endpoint, const std::string& request_body,
                                   httplib::DataSink& sink, bool sse = true,
                                   long timeout_seconds = 0,
                                   TelemetryCallback telemetry_callback = nullptr) override;

private:
    void wait_for_bundle(const std::string& model_name);
    void wait_for_model(const std::string& label, const std::string& model_id);
    void register_edit_deployment(const std::filesystem::path& edit_dir);

    std::string served_model_id_;
    // "WIDTHxHEIGHT" the loaded preset fixes, empty for chat bundles.
    std::string fixed_image_size_;
    // The card's "edit-*" preset for the loaded GPU and the deployment loom-serve
    // registers for it; empty when the card declares no edit preset.
    std::string edit_preset_;
    std::string edit_model_name_;
    std::string edit_image_size_;
    int edit_reference_width_ = 0;
    int edit_reference_height_ = 0;
    bool edit_reference_bicubic_ = false;
};

namespace loom {
std::filesystem::path stage_preset(const std::string& checkpoint,
                                   const std::filesystem::path& bundle, const json& card,
                                   const std::string& preset, bool separate);
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<LoomServer>(); }
}  // namespace loom

}  // namespace backends
}  // namespace lemon
