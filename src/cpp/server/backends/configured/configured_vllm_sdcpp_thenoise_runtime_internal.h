#pragma once

#include "lemon/backends/backend_ops.h"
#include "lemon/backends/configured/backend_definition.h"
#include "lemon/backends/configured/launch_planner.h"
#include "lemon/model_manager_types.h"
#include "lemon/recipe_options.h"
#include "lemon/server_capabilities.h"
#include "lemon/server_process.h"
#include "lemon/utils/http_client.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <httplib.h>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace lemon {
class BackendManager;
class ModelManager;
class WrappedServer;
namespace backends::runtime {

struct PreparedProfileLaunch {
    LaunchPlan plan;
    std::unique_ptr<ServerProcess> custom_process;
    std::string backend;
    std::filesystem::path temp_dir;
    int64_t max_model_len = 0;
};

struct ProfileLaunchRequest {
    const BackendDefinition& definition;
    const BackendSpec& spec;
    const BackendOps& ops;
    const std::string& model_name;
    const ModelInfo& model_info;
    const RecipeOptions& options;
    const std::string& log_level;
    ModelManager* model_manager;
    BackendManager* backend_manager;
    std::atomic<bool>* load_cancel_flag;
    std::function<int()> choose_port;
    std::function<void(DeviceType)> set_device;
};

struct ServerBridge {
    WrappedServer& server;
    const BackendDefinition& definition;
    const BackendSpec& spec;
    BackendManager* backend_manager;
    std::string server_name;
    std::string model_name;
    ModelType model_type;
    RecipeOptions recipe_options;
    int64_t max_model_len = 0;
    std::mutex* mesh_mutex = nullptr;
    std::function<bool()> is_alive;
    std::function<std::string()> base_url;
    std::function<int()> process_id;
    std::function<void()> note_activity;
    std::function<void()> stop_server;
    std::function<std::shared_ptr<void>()> acquire_request_scope;
    std::function<json(const std::string&, const json&, long)> forward_post;
    std::function<json(const std::string&, long)> forward_get;
    std::function<json(const std::string&, const std::vector<utils::MultipartField>&, long)> forward_multipart;
};

std::map<std::string, nlohmann::json> parse_prometheus_metrics_text(
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& mappings);

std::vector<std::pair<std::string, std::string>> probe_configured_runtime_devices(
    const BackendDefinition& definition,
    const std::string& backend);

PreparedProfileLaunch prepare_profile_launch(const ProfileLaunchRequest& req);
void cleanup_profile_temp_dir(std::filesystem::path& dir, const std::string& log_category);
std::string append_startup_hints(const std::string& message, const std::vector<std::string>& hints);

json fit_context_max_tokens(const RequestContextFit& fit,
                            const ServerBridge& bridge,
                            const json& request);

json sdcpp_image_generations(const ServerBridge& bridge, const json& request);
json sdcpp_image_edits(const ServerBridge& bridge, const json& request);
json sdcpp_image_variations(const ServerBridge& bridge, const OperationProgram& op, const json& request);
json sdcpp_video_generations(const ServerBridge& bridge, const json& request, std::atomic<bool>* cancel,
                             const IVideoServer::ProgressFn& progress);

json thenoise_run_job(const ServerBridge& bridge,
                      const std::string& kind,
                      const json& body,
                      const utils::RequestCancelToken& cancel,
                      json& status,
                      utils::HttpResponse& content,
                      long content_timeout = 120,
                      std::chrono::milliseconds render_timeout = std::chrono::milliseconds::zero(),
                      std::chrono::milliseconds poll_interval = std::chrono::milliseconds(250),
                      const IVideoServer::ProgressFn& progress = {});
json thenoise_image_generations(const ServerBridge& bridge, const json& request);
json thenoise_image_edits(const ServerBridge& bridge, const json& request);
json thenoise_video_generations(const ServerBridge& bridge, const json& request, std::atomic<bool>* cancel,
                                const IVideoServer::ProgressFn& progress);
void thenoise_model_3d_generations(const ServerBridge& bridge, const json& request, httplib::DataSink& sink);

std::string execute_cli_upscale(const ServerBridge& bridge,
                                const CliUpscaleConfig& cfg,
                                const std::string& b64_image,
                                const std::string& upscale_model_path,
                                double upscale_factor);

}
}
