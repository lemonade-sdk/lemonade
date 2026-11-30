#pragma once

#include "lemon/backends/backend_registry.h"

#include "lemon/wrapped_server.h"
#include "lemon/server_capabilities.h"
#include "lemon/model_manager_types.h"
#include "lemon/recipe_options.h"
#include "lemon/backends/backend_utils.h"
#include <mutex>
#include <string>

namespace lemon {
namespace backends {

class TheNoiseServer : public WrappedServer, public IImageServer, public IVideoServer, public IUpscaleServer, public IModel3DServer {
public:
    static InstallParams get_install_params(const std::string& backend, const std::string& version);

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
    json image_generations(const json& request, std::atomic<bool>* cancel = nullptr) override;
    json image_edits(const json& request, std::atomic<bool>* cancel = nullptr) override;
    json image_variations(const json& request) override;

    // IVideoServer implementation
    json video_generations(const json& request, std::atomic<bool>* cancel = nullptr) override;

    void model_3d_generations(const json& request, httplib::DataSink& sink) override;

    std::string upscale_via_cli(
        const std::string& b64_image,
        const std::string& upscale_model_path,
        double upscale_factor) override;

private:
    std::mutex mesh_request_mutex_;

    // A TheNoise backend job driven to a terminal state. `settled` is true when
    // the backend has acknowledged that no inference is left running (or never
    // started one), which is what tells the job service the model can stay warm
    // instead of being torn down.
    struct BackendJob {
        bool completed = false;
        bool settled = false;
        std::string path;   // "/jobs/{id}"; empty when no job was accepted
        nlohmann::json status;  // the terminal status document
        nlohmann::json error;   // error payload when !completed
    };

    // A terminal job's artifact. The backend hands it out once.
    struct JobContent {
        int status = 0;
        std::string body;
        std::string mime_type;
    };

    // Submits a job, polls it to a terminal state, and cancels it when `cancel`
    // is set: one flow for every TheNoise job kind (video, image generation,
    // image editing). `label` names the medium in messages ("video", "image")
    // and `noun_phrase` names it in the cancellation ("video generation").
    BackendJob run_backend_job(const std::string& label,
                               const std::string& noun_phrase,
                               const std::string& submit_path,
                               const nlohmann::json& body,
                               std::atomic<bool>* cancel);

    JobContent get_job_content(const std::string& job_path, long timeout,
                               std::atomic<bool>* cancel);

    static nlohmann::json job_error(const std::string& message, int status = 0);
    static nlohmann::json job_canceled_error(const std::string& noun_phrase, bool settled);

    // Shared image path: submit the job, wait for its terminal state, then read
    // the encoded image from the job's content route.
    nlohmann::json image_job(const nlohmann::json& request,
                             std::atomic<bool>* cancel, bool edit);

    nlohmann::json build_request(const nlohmann::json& request) const;

    // Returns "" when no size is named anywhere.
    std::string resolve_size(const nlohmann::json& request) const;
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
