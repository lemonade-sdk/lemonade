#pragma once

#include "lemon/backends/backend_registry.h"

#include "lemon/wrapped_server.h"
#include "lemon/server_capabilities.h"
#include "lemon/model_manager_types.h"
#include "lemon/recipe_options.h"
#include "lemon/backends/backend_utils.h"
#include <chrono>
#include <mutex>
#include <string>

namespace lemon {
namespace backends {

class TheNoiseServer : public WrappedServer, public IImageServer, public IVideoServer, public IUpscaleServer, public IModel3DServer {
public:
    static InstallParams get_install_params(const std::string& backend, const std::string& version);

    // BackendSpec::custom_install_fn and custom_uninstall_fn: the locked
    // environment of thenoise:rocm on Linux.
    static bool install(const std::string& backend, bool force, DownloadProgressCallback progress_cb);
    static bool uninstall(const std::string& backend);

    explicit TheNoiseServer(const std::string& log_level,
                            ModelManager* model_manager,
                            BackendManager* backend_manager);

    void load(const std::string& model_name,
             const ModelInfo& model_info,
             const RecipeOptions& options,
             bool do_not_upgrade = false) override;

    // ICompletionServer implementation (not supported - return errors)
    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;

    // IImageServer implementation
    json image_generations(const json& request) override;
    json image_edits(const json& request) override;
    json image_variations(const json& request) override;

    // IVideoServer implementation
    json video_generations(const json& request, std::atomic<bool>* cancel = nullptr,
                           const ProgressFn& progress = {}) override;

    void model_3d_generations(const json& request, httplib::DataSink& sink) override;

    std::string upscale_via_cli(
        const std::string& b64_image,
        const std::string& upscale_model_path,
        double upscale_factor) override;

protected:
    // Returns a null JSON value on success, otherwise a backend error.
    // A render timeout of zero leaves the existing unbounded poll policy intact.
    json run_job(const std::string& kind, const json& body,
                 const utils::RequestCancelToken& cancel, json& status,
                 utils::HttpResponse& content, long content_timeout = 120,
                 std::chrono::milliseconds render_timeout = std::chrono::milliseconds::zero(),
                 std::chrono::milliseconds poll_interval = std::chrono::milliseconds(250),
                 const ProgressFn& progress = {});

private:
    std::mutex mesh_request_mutex_;
    json image_job(const std::string& kind, json body);

    // One request builder for every medium ("text2image", "edit", "video",
    // "mesh"). Precedence is request > stored recipe option > native default;
    // the descriptor's placeholder defaults match no real model and are never
    // forwarded. Unmapped request fields ride through untouched: TheNoise
    // ignores unknown fields, so native knobs it grows later need no change
    // here. Media mapping stays with each handler; this covers the scalars.
    nlohmann::json build_request(const std::string& kind, const nlohmann::json& request) const;
};

namespace thenoise {
// Factory for the thenoise backend (constructs the server class — lemond only).
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<TheNoiseServer>(); }
}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
