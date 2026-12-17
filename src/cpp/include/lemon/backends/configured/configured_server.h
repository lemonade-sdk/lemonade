#pragma once

#include "lemon/backends/configured/backend_hook_registry.h"
#include "lemon/backends/configured/backend_transport.h"
#include "lemon/backends/configured/configured_backend_entry.h"
#include "lemon/backends/configured/launch_planner.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <shared_mutex>

namespace lemon {
class CloudProviderRegistry;
namespace backends {

struct ExecutionSession;
namespace llamacpp { class DecisionRuntime; struct DecisionTransport; }
struct ConfiguredServerServices {
    std::shared_ptr<LaunchServices> launch;
    std::function<std::unique_ptr<ServerProcess>(ProcessOutput, const std::string&)> make_process;
    std::shared_ptr<utils::ContainerManager> containers;
    std::function<std::unique_ptr<ServerProcess>(ProcessOutput)> make_container_client;
};
class ConfiguredServer final : public WrappedServer, public IEmbeddingsServer, public IRerankingServer,
                               public IClassificationServer, public ISystemOneServer, public ITranscriptionServer, public IStreamingTranscriptionServer,
                               public ISlotsServer, public ITokenizerServer, public ITextToSpeechServer,
                               public IAudioGenerationServer, public IModel3DServer,
                               public IImageServer, public IVideoServer, public IUpscaleServer {
public:
    ConfiguredServer(std::shared_ptr<const ConfiguredBackendEntry> entry, const BackendContext& context,
                     ConfiguredServerServices services = {});
    ~ConfiguredServer() override;
    void load(const std::string& model_name, const ModelInfo& model_info, const RecipeOptions& options, bool do_not_upgrade = false) override;
    void unload() override;
    bool is_backend_alive() const override;
    std::string get_backend_health_state() const override;
    json chat_completion(const json& request) override;
    json completion(const json& request) override;
    json responses(const json& request) override;
    json embeddings(const json& request) override;
    json reranking(const json& request) override;
    json get_slots() override;
    json slots_action(int slot_id, const std::string& action, const json& request_body) override;
    json tokenize(const json& request_body) override;
    json classify(const json& request) override;
    nlohmann::ordered_json systemone(const nlohmann::ordered_json& request) override;
    json audio_transcriptions(const json& request) override;
    std::string get_streaming_address() override;
    void audio_speech(const json& request, httplib::DataSink& sink) override;
    void audio_generations(const json& request, httplib::DataSink& sink) override;
    void model_3d_generations(const json& request, httplib::DataSink& sink) override;
    json image_generations(const json& request) override;
    json image_edits(const json& request) override;
    json image_variations(const json& request) override;
    json video_generations(const json& request, std::atomic<bool>* cancel = nullptr,
                           const ProgressFn& progress = {}) override;
    std::string upscale_via_cli(const std::string& b64_image, const std::string& upscale_model_path, double upscale_factor) override;
    std::map<std::string, nlohmann::json> get_additional_telemetry() override;
    std::string get_additional_telemetry_url() const override;
    std::function<std::map<std::string, nlohmann::json>(const std::string&)> get_additional_telemetry_parser() const override;
    std::vector<std::string> supported_audio_formats() const override;
    std::vector<std::string> supported_streaming_audio_formats() const override;
    AudioFormatMetadata audio_format_metadata(const std::string& format) const override;
    void forward_streaming_request(const std::string& endpoint, const std::string& request_body,
        httplib::DataSink& sink, bool sse = true, long timeout_seconds = utils::HttpClient::kNoTimeout,
        TelemetryCallback telemetry_callback = nullptr) override;
private:
    friend struct ConfiguredServerTestAccess;
    const OperationProgram* program(BackendOperation operation, OperationDelivery delivery) const;
    const OperationProgram& bound(BackendOperation operation) const;
    const OperationProgram* media(OperationDelivery delivery) const;
    OperationHookContext hook_context();
    llamacpp::DecisionTransport decision_transport();
    json send_json(const MappedRequest& mapped, const json& request);
    json send_completion(BackendOperation operation, const json& request);
    json send_v2(BackendOperation operation, const json& request, int slot_id = -1, const std::string& action = "");
    void run_async_job(const OperationProgram& selected, const json& request, httplib::DataSink& sink);
    bool execute_async_stage(const AsyncJobConfig& cfg, const std::string& path, const std::string& body,
                             const std::string& category, std::string& result, std::string& error);
    json apply_companion_swap(const CompanionSwapConfig& cfg, const json& request, httplib::DataSink& sink);
    std::string run_companion_swap(const CompanionSwapConfig& cfg, const std::string& trigger,
                                   const std::string& artifact_path, httplib::DataSink& sink);
    std::string render_companion_sample(const CompanionSwapConfig& cfg, const std::string& trigger,
                                        const std::string& artifact_path, httplib::DataSink& sink,
                                        std::chrono::steady_clock::time_point deadline);
    LaunchPlan build_v1_plan_with_fresh_ports(ResolvedLaunchInputs inputs) const;
    void start_v1_process(const LaunchPlan& plan, const ResolvedLaunchInputs& inputs, long timeout_override = -1);
    std::optional<int> reresolve_auto_context(const std::string& backend, const ModelInfo& model, const RecipeOptions& options);
    void reset_loaded_metadata();
    void read_loaded_metadata(const std::string& model_name, const ModelInfo& model_info, const RecipeOptions& options,
                              const json& launch_values);
    json run_thenoise_job(const std::string& kind, const json& body,
                          const utils::RequestCancelToken& cancel, json& status,
                          utils::HttpResponse& content, long content_timeout,
                          std::chrono::milliseconds render_timeout,
                          std::chrono::milliseconds poll_interval);
    const std::shared_ptr<const ConfiguredBackendEntry> entry_;
    ConfiguredServerServices services_;
    MappingContext mapping_;
    ResolvedLaunchInputs last_inputs_;
    LaunchPlan last_plan_;
    std::filesystem::path profile_temp_dir_;
    int64_t max_model_len_ = 0;
    CloudProviderRegistry* cloud_registry_ = nullptr;
    std::string cloud_provider_;
    std::string cloud_upstream_model_;
    bool cloud_loaded_ = false;
    std::string loom_served_model_id_;
    std::map<std::string, std::string> companion_cache_;
    mutable std::shared_mutex request_mutex_;
    std::mutex inference_mutex_;
    std::mutex mesh_mutex_;
    std::atomic<bool> process_swap_in_progress_{false};
    std::shared_ptr<const ExecutionSession> session_;
    std::shared_ptr<llamacpp::DecisionRuntime> decision_;
    const BackendTransport transport_;
};

}
}
