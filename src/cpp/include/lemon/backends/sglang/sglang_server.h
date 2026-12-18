#pragma once

#include <cstdint>
#include <string>

#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/sglang/sglang_launch.h"
#include "lemon/wrapped_server.h"

namespace lemon {
namespace backends {

class SGLangServer : public WrappedServer {
public:
    static InstallParams get_install_params(const std::string& backend, const std::string& version);
    static void install(const std::string& backend, bool force, DownloadProgressCallback progress_cb);
    static void uninstall(const std::string& backend);

    SGLangServer(const std::string& log_level,
                 ModelManager* model_manager,
                 BackendManager* backend_manager);
    ~SGLangServer() override;

    void load(const std::string& model_name,
              const ModelInfo& model_info,
              const RecipeOptions& options,
              bool do_not_upgrade = false) override;
    void unload() override;

    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;

    void forward_streaming_request(const std::string& endpoint,
                                   const std::string& request_body,
                                   httplib::DataSink& sink,
                                   bool sse = true,
                                   long timeout_seconds = utils::HttpClient::kNoTimeout,
                                   TelemetryCallback telemetry_callback = nullptr) override;

    // Starts `plan` on `port` and waits for readiness; load() resolves the plan.
    void launch(const sglang::LaunchPlan& plan, const std::string& served_model_name, int port,
                long timeout_seconds);

private:
    struct PreparedLaunch {
        sglang::LaunchPlan plan;
        int port = 0;
        std::string env_id;
        std::string gpu;  // empty when the GPU visibility is inherited
    };
    PreparedLaunch prepare_launch(const std::string& model_name,
                                  const ModelInfo& model_info,
                                  const RecipeOptions& options);

    json with_served_model_name(const json& request) const;

    std::string served_model_name_;
};

namespace sglang {
std::unique_ptr<WrappedServer> create(const BackendContext& ctx);
const BackendSpec* spec();
const BackendOps* ops();
constexpr uint32_t capabilities() { return capability_mask_of<SGLangServer>(); }
}  // namespace sglang
}  // namespace backends
}  // namespace lemon
