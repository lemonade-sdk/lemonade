#pragma once

#include "configured_vllm_sdcpp_thenoise_runtime_internal.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/cloud_provider_registry.h"
#include "lemon/streaming_proxy.h"
#include "lemon/wrapped_server.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <httplib.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace lemon::backends {

namespace loom::bundle_ops {

struct LoomLaunch {
    std::string served_model_id;
    std::string backend;
    std::int64_t context_capacity = 0;
    int parallel_requests = 0;
    std::filesystem::path deployment_dir;
};

std::string resolve_checkpoint_path(const ModelInfo& info, const CheckpointResolveContext& ctx);
bool is_downloaded(const ModelInfo& info, const BackendOpsContext& ctx);
void download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                    const BackendOpsContext& ctx);
models::RepoListing latest_listing(const models::FetchableRepository& repository, const std::string& repo_id);
void remove_self_managed_model(const ModelInfo& info);
std::string validate_registration_checkpoint(const std::string& checkpoint);
void populate_metadata(ModelInfo& info, const BackendOpsContext& ctx);
std::string system_version();
void prepare_bundle_for_load(const std::string& model_name, const ModelInfo& model_info,
                             const RecipeOptions& options, ModelManager* model_manager,
                             BackendManager* backend_manager, std::atomic<bool>* cancel,
                             const std::function<int()>& choose_port,
                             LoomLaunch& launch, ServerCommand& command);

}

namespace runtime {

struct CloudState {
    std::string provider;
    std::string upstream_model;
    CloudProviderRegistry* registry = nullptr;
    bool loaded = false;
};

struct FlmBridge {
    WrappedServer& server;
    ModelType model_type;
    const std::string& model_name;
    const std::string& checkpoint;
    std::function<json(const std::string&, const json&, long)> forward_post;
    std::function<nlohmann::ordered_json(const std::string&, const nlohmann::ordered_json&, long)> forward_ordered;
    std::function<json(const std::string&, const std::vector<utils::MultipartField>&, long)> forward_multipart;
    std::function<void(const std::string&, const std::string&, httplib::DataSink&, bool, long, WrappedServer::TelemetryCallback)> forward_stream;
};

void cloud_load(CloudState& state, const std::string& model_name, const ModelInfo& model_info);
void cloud_unload(CloudState& state, const std::string& model_name);
json cloud_completion(const CloudState& state, const std::string& server_name, const std::string& path,
                      const json& request, const utils::RequestCancelToken& cancel);
json cloud_responses(const CloudState& state);
void cloud_stream(const CloudState& state, const std::string& endpoint, const std::string& request_body,
                  httplib::DataSink& sink, bool sse, long timeout_seconds,
                  WrappedServer::TelemetryCallback telemetry_callback);

PreparedProfileLaunch prepare_flm_launch(const ProfileLaunchRequest& req, ModelType model_type, bool do_not_upgrade);
void log_flm_start_failure();
json flm_chat_completion(const FlmBridge& bridge, const json& request);
json flm_completion(const FlmBridge& bridge, const json& request);
json flm_embeddings(const FlmBridge& bridge, const json& request);
json flm_responses();
json flm_audio_transcriptions(const FlmBridge& bridge, const json& request);
json flm_classify(const FlmBridge& bridge, const json& request);
nlohmann::ordered_json flm_systemone(const FlmBridge& bridge, const nlohmann::ordered_json& request);
void flm_stream(const FlmBridge& bridge, const std::string& endpoint, const std::string& request_body,
                httplib::DataSink& sink, bool sse, long timeout_seconds,
                WrappedServer::TelemetryCallback telemetry_callback);

struct LoomLoadedMetadata {
    std::int64_t context_capacity = 0;
    std::vector<std::string> reasoning_levels;
    json parallel = json::object();
};

PreparedProfileLaunch prepare_loom_launch(const ProfileLaunchRequest& req, loom::bundle_ops::LoomLaunch& launch);
std::string diagnose_loom_startup_failure(const ServerCommand& command);
LoomLoadedMetadata wait_for_loom_bundle(const std::string& model_name, const loom::bundle_ops::LoomLaunch& launch,
                                        int port,
                                        const std::function<bool()>& load_cancelled,
                                        const std::function<bool()>& is_alive,
                                        const std::function<void()>& stop_server);
json loom_chat_completion(const std::string& served_model_id, const std::string& model_name,
                          const json& request,
                          const std::function<json(const std::string&, const json&, long)>& forward_post);
void loom_stream(const std::string& served_model_id, const std::string& endpoint,
                 const std::string& request_body, httplib::DataSink& sink, bool sse,
                 long timeout_seconds, WrappedServer::TelemetryCallback telemetry_callback,
                 const std::function<void(const std::string&, const std::string&, httplib::DataSink&, bool, long, WrappedServer::TelemetryCallback)>& forward_stream);

}
}
