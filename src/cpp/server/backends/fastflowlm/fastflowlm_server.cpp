#include "lemon/backends/fastflowlm/fastflowlm_server.h"
#include "lemon/backends/fastflowlm/fastflowlm.h"
#include "lemon/backends/fastflowlm/fastflowlm_models.h"
#include "lemon/backends/fastflowlm/flm_arg_resolver.h"
#include "lemon/backends/fastflowlm/flm_output_log.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/systemone_classify.h"
#include "lemon/audio_types.h"
#include "lemon/model_manager.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/error_types.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/json_utils.h"
#include <iostream>
#include <filesystem>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <thread>
#include <chrono>
#include <fstream>
#include <algorithm>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <lemon/utils/aixlog.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace lemon {
namespace backends {

static const std::string DRIVER_INSTALL_URL = "https://lemonade-server.ai/driver_install.html";


InstallParams FastFlowLMServer::get_install_params(const std::string& backend, const std::string& version) {
    InstallParams params;

    if (backend == "system") {
        return params;
    }

    params.repo = "ROCm/FastFlowLM";

    // Release asset filenames use bare version numbers (no 'v' prefix)
    std::string bare_version = version;
    if (!bare_version.empty() && bare_version[0] == 'v') {
        bare_version = bare_version.substr(1);
    }

#ifdef _WIN32
    params.filename = "fastflowlm_" + bare_version + "_windows_amd64.zip";
#else
    params.filename = "fastflowlm_" + bare_version + "_linux.tar.gz";
#endif

    if (auto* cfg = RuntimeConfig::global(); cfg && cfg->backend_string("flm", "runtime") == "hrx") {
        params.filename = "HRX_" + params.filename;
    }
    return params;
}

FastFlowLMServer::FastFlowLMServer(const std::string& log_level, ModelManager* model_manager,
                                   BackendManager* backend_manager)
    : WrappedServer("FastFlowLM", log_level, model_manager, backend_manager) {
}

std::string FastFlowLMServer::download_model(const std::string& checkpoint, bool do_not_upgrade,
                                             RegistryId source) {
    LOG(INFO, "FastFlowLM") << "Pulling model with FLM: " << checkpoint << std::endl;

    std::string flm_path = get_flm_path();
    if (flm_path.empty()) {
        throw std::runtime_error("FLM not found");
    }

    std::vector<std::string> args = fastflowlm::flm_pull_arguments(
        checkpoint, do_not_upgrade, source);

    LOG(INFO, "ProcessManager") << "Starting process: \"" << flm_path << "\"";
    for (const auto& arg : args) {
        LOG(INFO, "ProcessManager") << " \"" << arg << "\"";
    }
    LOG(INFO, "ProcessManager") << std::endl;

    auto handle = utils::ProcessManager::start_process(flm_path, args, "", is_debug());

    // Wait for process to complete (handles both fast exits and long downloads).
    // Use the owning wait primitive directly because this helper intentionally
    // reaps the short-lived `flm pull` child.
    int timeout_seconds = 300; // 5 minutes
    LOG(INFO, "FastFlowLM") << "Waiting for model download to complete..." << std::endl;
    bool completed = false;
    int exit_code = -1;

#ifdef _WIN32
    DWORD wait_result = WaitForSingleObject(handle.handle, timeout_seconds * 1000);
    if (wait_result == WAIT_OBJECT_0) {
        DWORD win_exit_code;
        GetExitCodeProcess(handle.handle, &win_exit_code);
        exit_code = static_cast<int>(win_exit_code);
        completed = true;
    }
#else
    for (int i = 0; i < timeout_seconds * 10; ++i) {
        int status;
        pid_t result = waitpid(handle.pid, &status, WNOHANG);
        if (result > 0) {
            exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            completed = true;
            break;
        } else if (result < 0) {
            // Process doesn't exist or error
            completed = true;
            exit_code = -1;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // Print progress every 5 seconds
        if (i % 50 == 0 && i > 0) {
            LOG(INFO, "FastFlowLM") << "Still downloading... (" << (i/10) << "s elapsed)" << std::endl;
        }
    }
#endif

    if (!completed) {
        utils::ProcessManager::stop_process(handle);
        throw std::runtime_error("FLM pull timed out after " + std::to_string(timeout_seconds) + " seconds");
    }

    if (exit_code != 0) {
        LOG(ERROR, "FastFlowLM") << "FLM pull failed with exit code: " << exit_code << std::endl;
        throw std::runtime_error("FLM pull failed with exit code: " + std::to_string(exit_code));
    }

    LOG(INFO, "FastFlowLM") << "Model pull completed successfully" << std::endl;
    return checkpoint;
}

namespace {

// Written by the threads that read flm's output, read by the load that started it.
struct StartupError {
    std::mutex mutex;
    std::condition_variable reported;
    std::string message;
    bool loading = false;
};

// flm names a model folder itself, "<folder name>:local", and answers only to that name.
std::string served_folder_name(const json& models) {
    const std::string suffix = ":local";
    if (models.contains("data")) {
        for (const auto& entry : models["data"]) {
            const std::string id = entry.value("id", std::string());
            if (id.size() > suffix.size() &&
                id.compare(id.size() - suffix.size(), suffix.size(), suffix) == 0) {
                return id;
            }
        }
    }
    return "";
}

// Whether flm reads the model in place from a folder the user supplied, instead of
// managing it under a catalog tag.
bool is_imported_folder(const ModelInfo& info) {
    return info.source == local_origin::extra_models_dir;
}

}  // namespace

void FastFlowLMServer::load(const std::string& model_name,
                            const ModelInfo& model_info,
                            const RecipeOptions& options,
                            bool do_not_upgrade) {
    LOG(INFO, "FastFlowLM") << "Loading model: " << model_name << std::endl;

    int ctx_size = options.get_option("ctx_size");
    std::string flm_args = options.get_option("flm_args");
    const bool imported = is_imported_folder(model_info);
    const FlmModelSource model_source =
        imported ? FlmModelSource::Folder : FlmModelSource::Catalog;
    FLMArgResolution flm_arg_resolution = resolve_flm_args(flm_args, ctx_size, model_source);

    std::cout << "[FastFlowLM] Options: ctx_size=" << ctx_size << std::endl;
    // Note: checkpoint_ is set by Router via set_model_metadata() before load() is called

    if (fastflowlm::find_flm_in_path().empty()) {
        backend_manager_->install_backend(fastflowlm::spec()->recipe, "npu");
    }

    std::string flm_path = get_flm_path();
    std::string validate_error;
    if (!fastflowlm::run_flm_validate(flm_path, validate_error)) {
        throw std::runtime_error("FLM NPU validation failed: " + validate_error +
            "\nVisit " + DRIVER_INSTALL_URL + " for driver installation instructions.");
    }

    if (!imported) {
        // Resolving the source can wait on a registry probe in auto mode, so an installed
        // model must load without it.
        const auto installed = fastflowlm::flm_installed_checkpoints();
        if (!do_not_upgrade ||
            std::find(installed.begin(), installed.end(), model_info.checkpoint()) == installed.end()) {
            if (model_manager_ == nullptr) {
                throw std::runtime_error("Model manager is unavailable while resolving the download source for: " +
                                         model_info.checkpoint());
            }
            const RegistryId source = model_manager_->download_source_for(model_info);
            download_model(model_info.checkpoint(), do_not_upgrade, source);
        }
    }

    port_ = choose_port();

    auto args = build_flm_serve_args(model_type_, model_info.checkpoint(),
                                      ctx_size, port_, flm_arg_resolution, model_source);

    LOG(INFO, "FastFlowLM") << "Starting flm-server..." << std::endl;
    LOG(INFO, "ProcessManager") << "Starting process: \"" << flm_path << "\"";
    for (const auto& arg : args) {
        LOG(INFO, "ProcessManager") << " \"" << arg << "\"";
    }
    LOG(INFO, "ProcessManager") << std::endl;

    ServerCommand command;
    command.program = flm_path;
    command.args = std::move(args);
    command.port = port_;
    // FLM has no /health route.
    command.ready_endpoint = model_type_ == ModelType::CLASSIFICATION ? "/v1/systemone/models"
                                                                      : "/api/tags";
    auto startup_error = std::make_shared<StartupError>();
    auto classify_line = [startup_error, classify = FlmOutputClassifier{}](
                             const std::string& line) mutable {
        {
            std::lock_guard<std::mutex> lock(startup_error->mutex);
            if (line.find("Loading model:") != std::string::npos) startup_error->loading = true;
            if (startup_error->message.empty()) startup_error->message = flm_error_message(line);
        }
        startup_error->reported.notify_all();
        return classify(line);
    };
    try {
        // 5 minutes: large models can take time to load
        // An imported folder's output is read at every log level, for flm's reason to
        // refuse it.
        const bool inherit_output = imported || (log_level_ == "info") || is_debug();
        start_server(std::make_unique<NativeProcess>(
                         ProcessOutput{inherit_output, true, classify_line}),
                     command);
    } catch (const std::runtime_error&) {
        if (load_cancelled()) throw;
        LOG(ERROR, "FastFlowLM") << "Troubleshooting tips:" << std::endl;
        LOG(ERROR, "FastFlowLM") << "  1. Check if FLM is installed correctly: flm --version" << std::endl;
        LOG(ERROR, "FastFlowLM") << "  2. Try running: flm serve <model> --ctx-len 8192 --port 8001" << std::endl;
        LOG(ERROR, "FastFlowLM") << "  3. Check NPU drivers are installed (Windows only)" << std::endl;
        if (imported) {
            std::unique_lock<std::mutex> lock(startup_error->mutex);
            // The threads that read flm's output can lag behind its exit.
            startup_error->reported.wait_for(lock, std::chrono::milliseconds(500), [&] {
                return !startup_error->message.empty();
            });
            if (!startup_error->message.empty()) {
                // flm quotes the user's files, and invalid UTF-8 cannot go into a JSON reply.
                const std::string reason =
                    json::parse(json(startup_error->message)
                                    .dump(-1, ' ', false, json::error_handler_t::replace))
                        .get<std::string>();
                const std::string message =
                    "FastFlowLM could not load the model folder: " + reason;
                if (startup_error->loading) throw std::runtime_error(message);
                // Refused before loading began, so freeing memory for a retry cannot help.
                throw ConfigurationException(message);
            }
        }
        throw;
    }
    served_model_ = checkpoint_;
    if (imported) {
        served_model_ = served_folder_name(read_context_metadata("/v1/models"));
        if (served_model_.empty()) {
            // The router's retry starts a second flm while this instance still exists.
            stop_server();
            throw std::runtime_error("FastFlowLM started but does not list the model folder");
        }
    }
}

json FastFlowLMServer::chat_completion(const json& request) {
    if (!serves_text()) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Chat completion", "FLM " + model_type_to_string(model_type_) + " model")
        );
    }

    // FLM requires the checkpoint name in the request (e.g., "gemma3:4b")
    // (whereas llama-server ignores the model name field)
    json modified_request = request;
    modified_request["model"] = served_model_;

    return forward_request("/v1/chat/completions", modified_request);
}

json FastFlowLMServer::completion(const json& request) {
    if (!serves_text()) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Text completion", "FLM " + model_type_to_string(model_type_) + " model")
        );
    }

    // FLM requires the checkpoint name in the request (e.g., "lfm2:1.2b")
    // (whereas llama-server ignores the model name field)
    json modified_request = request;
    modified_request["model"] = served_model_;

    return forward_request("/v1/completions", modified_request);
}

json FastFlowLMServer::embeddings(const json& request) {
    if (model_type_ == ModelType::TRANSCRIPTION || model_type_ == ModelType::CLASSIFICATION) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Embeddings", "FLM " + model_type_to_string(model_type_) + " model")
        );
    }
    // FLM validates the requested model tag (and older versions reject any name
    // other than the loaded one), so forward the flm checkpoint (e.g.
    // "embed-gemma:300m") rather than lemonade's model id ("...-FLM"), exactly
    // like chat_completions/completions above. Fixes #3889.
    json modified_request = request;
    modified_request["model"] = checkpoint_;
    return forward_request("/v1/embeddings", modified_request);
}

json FastFlowLMServer::audio_transcriptions(const json& request) {
    if (model_type_ != ModelType::TRANSCRIPTION) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Audio transcription", "FLM " + model_type_to_string(model_type_) + " model")
        );
    }

    // FLM sends text, SRT and VTT as text/plain, but forward_multipart_request reads
    // only JSON. handle_audio_transcriptions() renders text from a JSON reply's "text"
    // field; a JSON reply cannot carry SRT or VTT.
    const std::string requested_format = request.value("response_format", audio::ResponseFormat::JSON);
    if (requested_format == audio::ResponseFormat::SRT ||
        requested_format == audio::ResponseFormat::VTT) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("response_format '" + requested_format + "'",
                                          "FLM transcription models")
        );
    }

    try {
        if (!request.contains("file_data")) {
            throw std::runtime_error("Missing 'file_data' in request");
        }

        std::string audio_data = request["file_data"].get<std::string>();
        std::string filename = request.value("filename", "audio.wav");

        std::filesystem::path filepath(filename);
        std::string ext = filepath.extension().string();
        std::string content_type = "audio/wav";
        if (ext == ".mp3") content_type = "audio/mpeg";
        else if (ext == ".m4a") content_type = "audio/mp4";
        else if (ext == ".ogg") content_type = "audio/ogg";
        else if (ext == ".flac") content_type = "audio/flac";
        else if (ext == ".webm") content_type = "audio/webm";

        std::vector<utils::MultipartField> fields;

        fields.push_back({
            "file",
            audio_data,
            filepath.filename().string(),
            content_type
        });

        // Model field (required by OpenAI API format)
        fields.push_back({"model", checkpoint_, "", ""});

        if (request.contains("language")) {
            fields.push_back({"language", request["language"].get<std::string>(), "", ""});
        }
        if (request.contains("prompt")) {
            fields.push_back({"prompt", request["prompt"].get<std::string>(), "", ""});
        }
        if (request.contains("response_format") &&
            requested_format != audio::ResponseFormat::TEXT) {
            fields.push_back({"response_format", requested_format, "", ""});
        }
        if (request.contains("temperature")) {
            fields.push_back({"temperature", std::to_string(request["temperature"].get<double>()), "", ""});
        }

        return forward_multipart_request("/v1/audio/transcriptions", fields);

    } catch (const std::exception& e) {
        return json{
            {"error", {
                {"message", std::string("Transcription failed: ") + e.what()},
                {"type", "audio_processing_error"}
            }}
        };
    }
}

json FastFlowLMServer::classify(const json& request) {
    if (model_type_ != ModelType::CLASSIFICATION) {
        return unsupported_decision_request("Classification");
    }
    const json text = request.contains("text") ? request["text"] : request.value("input", json());
    if (!text.is_string()) {
        return systemone::invalid_decision_request(
            "Missing 'input' (or 'text') string in classify request");
    }
    if (!request.contains("labels") || request["labels"].is_null()) {
        return systemone::invalid_decision_request(
            "this model scores a label list supplied per request; include a \"labels\" "
            "array in the request body");
    }

    nlohmann::ordered_json body;
    try {
        body = systemone::build_classify_request(text.get<std::string>(), request["labels"]);
    } catch (const std::invalid_argument& e) {
        return systemone::invalid_decision_request(e.what());
    }

    const json response(decide(body));
    if (response.contains("error")) {
        return response;
    }
    const int top_k = request.contains("top_k") && request["top_k"].is_number_integer()
                          ? request["top_k"].get<int>()
                          : 0;
    try {
        return systemone::classify_response(response, request["labels"], top_k);
    } catch (const std::exception& e) {
        return ErrorResponse::create(e.what(), ErrorType::BACKEND_ERROR);
    }
}

nlohmann::ordered_json FastFlowLMServer::systemone(const nlohmann::ordered_json& request) {
    if (model_type_ != ModelType::CLASSIFICATION) {
        return unsupported_decision_request("SystemOne");
    }
    // FLM ignores the request's `model` and answers with its own model id.
    nlohmann::ordered_json response = decide(request);
    if (response.is_object() && response.contains("model")) {
        response["model"] = request.value("model", get_model_name());
    }
    return response;
}

nlohmann::ordered_json FastFlowLMServer::decide(const nlohmann::ordered_json& body) {
    nlohmann::ordered_json response = forward_ordered_request("/v1/systemone", body);
    if (response.contains("error")) {
        return response;
    }
    if (const auto refusal = systemone::context_length_refusal(json(response))) {
        return nlohmann::ordered_json(*refusal);
    }
    // FLM refuses a question that does not fit instead of cutting it, so every
    // answer it gives read the whole state.
    systemone::set_answers_truncated(response, false);
    return response;
}

bool FastFlowLMServer::serves_text() const {
    return model_type_ != ModelType::TRANSCRIPTION && model_type_ != ModelType::EMBEDDING &&
           model_type_ != ModelType::CLASSIFICATION;
}

json FastFlowLMServer::unsupported_decision_request(const std::string& operation) const {
    return ErrorResponse::from_exception(UnsupportedOperationException(
        operation, "FLM model '" + get_model_name() + "', which is not a d3 decision model"));
}

json FastFlowLMServer::responses(const json& request) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Responses API", "flm")
    );
}

void FastFlowLMServer::forward_streaming_request(const std::string& endpoint,
                                                  const std::string& request_body,
                                                  httplib::DataSink& sink,
                                                  bool sse,
                                                  long timeout_seconds,
                                                  TelemetryCallback telemetry_callback) {
    if (!serves_text()) {
        std::string error_msg = "data: {\"error\":{\"message\":\"Streaming not supported for FLM "
            + model_type_to_string(model_type_) + " model\",\"type\":\"unsupported_operation\"}}\n\n";
        sink.write(error_msg.c_str(), error_msg.size());
        sink.done();
        return;
    }

    // FLM requires the checkpoint name in the model field (e.g., "gemma3:4b"),
    // not the Lemonade model name (e.g., "Gemma3-4b-it-FLM")
    try {
        json request = json::parse(request_body);
        request["model"] = served_model_;
        // FLM reports token usage on a stream only when asked. When the usage log
        // needs it and the client did not ask, Lemonade asks and drops the extra chunk.
        bool injected_usage = false;
        auto* config = RuntimeConfig::global();
        if (sse && config && config->telemetry_usage_log_enabled() &&
            (endpoint == "/v1/chat/completions" || endpoint == "/v1/completions")) {
            json& stream_options = request["stream_options"];
            if (!stream_options.is_object()) {
                stream_options = json::object();
            }
            if (!stream_options.value("include_usage", false)) {
                stream_options["include_usage"] = true;
                injected_usage = true;
            }
        }
        std::string modified_body = request.dump();

        if (!injected_usage) {
            WrappedServer::forward_streaming_request(endpoint, modified_body, sink, sse,
                                                     timeout_seconds, telemetry_callback);
            return;
        }
        UsageChunkFilter filter(sink);
        WrappedServer::forward_streaming_request(endpoint, modified_body, filter.sink(), sse,
                                                 timeout_seconds, telemetry_callback);
        filter.finish();
    } catch (const json::exception& e) {
        // If JSON parsing fails, forward original request
        WrappedServer::forward_streaming_request(endpoint, request_body, sink, sse,
                                                 timeout_seconds, telemetry_callback);
    }
}

std::string FastFlowLMServer::get_flm_path() {
    if (!fastflowlm::flm_runtime_matches()) {
        throw std::runtime_error("Update FastFlowLM before running the selected build.");
    }
    std::string flm_path = fastflowlm::find_flm_executable();
    if (!flm_path.empty()) {
        LOG(INFO, "FastFlowLM") << "Found flm at: " << flm_path << std::endl;
    } else {
        LOG(ERROR, "FastFlowLM") << "flm not found in PATH or install dir" << std::endl;
    }
    return flm_path;
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace fastflowlm {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<FastFlowLMServer>(ctx);
}

namespace {
// FLM model-management behavior: max context window from the model's config.json.
class FlmOps : public BackendOps {
public:
    void populate_metadata(ModelInfo& info, const BackendOpsContext&) const override {
        info.max_context_window = read_flm_max_context_window(info);
    }

    std::string resolve_checkpoint_path(const ModelInfo&,
                                        const CheckpointResolveContext& ctx) const override {
        // FLM uses the checkpoint string as-is (e.g. "gemma3:4b"); no local file.
        return ctx.checkpoint;
    }

    std::vector<ModelInfo> discover_models(const BackendOpsContext&) const override {
        return flm_discover_models();
    }

    DownloadPolicy plan_download(const ModelInfo& info,
                                 const BackendOpsContext& ctx) const override {
        // Not flm's to pull: the shared path serves local files where they sit.
        if (is_imported_folder(info)) return DownloadPolicy::Repository;
        return BackendOps::plan_download(info, ctx);
    }

    bool is_downloaded(const ModelInfo& info, const BackendOpsContext&) const override {
        const auto installed = flm_installed_checkpoints();
        return std::find(installed.begin(), installed.end(), info.checkpoint()) != installed.end();
    }

    void download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        if (ctx.fetch == nullptr) {
            throw std::runtime_error("No fetch service while resolving the download source for: " +
                                     info.checkpoint());
        }
        flm_download(info.checkpoint(), do_not_upgrade, progress,
                     ctx.fetch->download_source_for(info));
    }

    void remove_self_managed_model(const ModelInfo& info) const override {
        flm_remove(info.checkpoint());
    }

    bool invalidates_cache_after_download() const override { return true; }

    std::string resolve_version(const std::string&, const std::string& file_version) const override {
        // On Linux FLM is a system package with no version.txt; query the CLI.
        if (file_version.empty() || file_version == "unknown") {
            return flm_version();
        }
        return file_version;
    }

    InstallCheck check_install(const std::string&, bool) const override {
        if (!flm_runtime_matches()) {
            return {false, "Installed FastFlowLM build does not match 'flm.runtime'."};
        }
        return {!find_flm_executable().empty(), ""};
    }

    std::optional<UnavailableState> classify_unavailable(
        const std::string&, const std::string& install_error, const std::string& install_command) const override {
        if (install_error.empty()) return std::nullopt;
        return UnavailableState{"update_required", install_error, install_command, true};
    }

};
}  // namespace

const BackendSpec* spec() {
    static const BackendSpec spec(descriptor.recipe, descriptor.binary,
                                 FastFlowLMServer::get_install_params, false, flm_build_matches);
    return &spec;
}
const BackendOps* ops() { return single_ops<FlmOps>(); }
}  // namespace fastflowlm
}  // namespace backends
}  // namespace lemon
