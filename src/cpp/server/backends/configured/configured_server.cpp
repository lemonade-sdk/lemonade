#include "backend_definition_runner_internal.h"
#include "configured_vllm_sdcpp_thenoise_runtime_internal.h"
#include "configured_cloud_flm_loom_runtime_internal.h"
#include "lemon/audio_types.h"
#include "lemon/auto_tune.h"
#include "lemon/backends/configured/backend_hook_registry.h"
#include "lemon/backends/configured/configured_artifact_bridge.h"
#include "lemon/backends/configured/configured_server.h"
#include "lemon/backends/configured/memory_report.h"
#include "lemon/backends/configured/multipart_audio_fields.h"
#include "lemon/backends/gufo/reasoning_efforts.h"
#include "lemon/backends/llamacpp/llamacpp_decision.h"
#include "lemon/backends/strata/strata_runtime.h"
#include "lemon/chat_context.h"
#include "lemon/container_process.h"
#include "lemon/error_types.h"
#include "lemon/gguf_reader.h"
#include "lemon/parallel_requests.h"
#include "lemon/reasoning_efforts.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/url_utils.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <thread>

namespace lemon::backends {
namespace {
std::string effective_level(const ConfiguredBackendEntry& entry, const std::string& level) {
    return entry.records()["metadata"]["log_level_policy"] == "debug_flag" && level != "debug" ? "info" : level;
}
OperationHandlerIdentity identity(BackendOperation operation, OperationDelivery delivery) {
    OperationHandlerIdentity result;
    if (!operation_handler_identity(operation, delivery, result)) throw std::invalid_argument("Configured operation adapter is not installed");
    return result;
}
bool executable(const OperationProgram& program) {
    const auto operation = program.description.operation;
    if (!program.handler.empty()) return program.kind.empty();
    if (operation == BackendOperation::AudioGeneration && program.kind == "http_async_job")
        return program.codec == "raw_bytes.v1" && program.method == "POST" && program.async_job.has_value();
    if (operation == BackendOperation::AudioGeneration || operation == BackendOperation::TextToSpeech)
        return program.kind == "http_bytes" && program.codec == "raw_bytes.v1";
    if (operation == BackendOperation::Transcription)
        return (program.kind == "multipart" || program.kind == "flm_transcription") &&
               program.codec == "transcription_body.v1" && program.method == "POST";
    if (operation == BackendOperation::ImageGeneration && program.kind == "sdcpp_image_json")
        return program.codec == "json.v1" && program.method == "POST";
    if ((operation == BackendOperation::ImageEdits || operation == BackendOperation::ImageVariations) && program.kind == "sdcpp_image_multipart")
        return program.codec == "json.v1" && program.method == "POST";
    if ((operation == BackendOperation::ImageGeneration || operation == BackendOperation::ImageEdits) && program.kind == "thenoise_job")
        return program.codec == "json.v1" && program.method == "POST" && !program.job_kind.empty();
    if (operation == BackendOperation::Model3DGeneration && program.kind == "thenoise_job")
        return program.codec == "raw_bytes.v1" && program.method == "POST" && !program.job_kind.empty();
    if (operation == BackendOperation::Upscale && program.kind == "cli_upscale")
        return program.codec == "base64.v1" && program.method == "CLI" && program.cli_upscale.has_value();
    if ((operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.kind == "remote_openai_json")
        return program.codec == "json.v1" && program.method == "POST";
    if ((operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.kind == "remote_openai_sse")
        return program.codec == "openai_sse.v1" && program.method == "POST";
    if ((operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion ||
         operation == BackendOperation::Embeddings || operation == BackendOperation::Classification) && program.kind == "flm_json")
        return program.codec == "json.v1" && program.method == "POST";
    if ((operation == BackendOperation::ChatCompletion || operation == BackendOperation::Completion) && program.kind == "flm_sse")
        return program.codec == "openai_sse.v1" && program.method == "POST";
    if (operation == BackendOperation::ChatCompletion && program.kind == "loom_chat_json")
        return program.codec == "json.v1" && program.method == "POST";
    if (operation == BackendOperation::ChatCompletion && program.kind == "loom_chat_sse")
        return program.codec == "openai_sse.v1" && program.method == "POST";
    if (operation == BackendOperation::StreamingTranscription) return program.kind == "realtime" && program.codec == "jsonl.v1" && program.method == "TCP";
    if (program.description.delivery != OperationDelivery::Buffered) return program.kind == "http_sse" && program.codec == "openai_sse.v1";
    return program.kind == "http_json" && program.codec == "json.v1" && program.method == (operation == BackendOperation::Slots ? "GET" : "POST");
}
class ProcessSwapGuard {
public:
    explicit ProcessSwapGuard(std::atomic<bool>& flag) : flag_(flag) {
        flag_.store(true, std::memory_order_release);
    }
    ~ProcessSwapGuard() {
        flag_.store(false, std::memory_order_release);
    }
    ProcessSwapGuard(const ProcessSwapGuard&) = delete;
    ProcessSwapGuard& operator=(const ProcessSwapGuard&) = delete;
private:
    std::atomic<bool>& flag_;
};
std::string replace_all_placeholder(std::string text, const std::string& token, const std::string& value) {
    size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, token.size(), value);
        pos += value.size();
    }
    return text;
}
std::string trim_lower(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = text.find_last_not_of(" \t\r\n");
    std::string out = text.substr(begin, end - begin + 1);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}
std::string extract_multipart_part(const std::string& body, const MultipartPartExtract& cfg) {
    const size_t hpos = body.find(cfg.content_type_prefix);
    if (hpos == std::string::npos) return "";
    size_t bstart = body.find("\r\n\r\n", hpos);
    if (bstart == std::string::npos) return "";
    bstart += 4;
    const size_t bend = body.find(cfg.boundary_marker, bstart);
    if (bend == std::string::npos) return "";
    return body.substr(bstart, bend - bstart);
}
std::string string_field(const json& obj, const std::string& key) {
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string();
}
bool sink_cancelled(const httplib::DataSink& sink) {
    return sink.is_writable && !sink.is_writable();
}
long remaining_seconds(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return std::max<long>(1, (remaining_ms + 999) / 1000);
}
std::string audio_content_type_for(const std::string& filename) {
    const std::string ext = std::filesystem::path(filename).extension().string();
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".wav") return "audio/wav";
    if (ext == ".m4a") return "audio/mp4";
    if (ext == ".ogg") return "audio/ogg";
    if (ext == ".flac") return "audio/flac";
    if (ext == ".webm") return "audio/webm";
    return "audio/wav";
}
bool loaded_record_applies(const json& record, const ModelInfo& model) {
    if (record.contains("model_types")) {
        const auto& types = record.at("model_types");
        if (std::find(types.begin(), types.end(), model_type_to_string(model.type)) == types.end()) return false;
    }
    for (const auto& label : record.value("exclude_labels", json::array()))
        if (has_label(model.labels, label.get<std::string>())) return false;
    return true;
}
std::int64_t per_request_context(const json& launch_values, const RecipeOptions& options) {
    const json::json_pointer hook("/launch/hook/context_size");
    if (launch_values.contains(hook) && launch_values.at(hook).is_number_integer()) return launch_values.at(hook).get<std::int64_t>();
    return options.int_option("ctx_size").value_or(0);
}
std::string gufo_speculative_mode(const ModelInfo& model) {
    if (model.type == ModelType::RERANKING) return "";
    const auto draft = model.resolved_path("draft");
    if (draft.empty()) return has_label(model.labels, "mtp") ? "mtp" : "";
    GgufMetadata target;
    GgufMetadata drafter;
    read_gguf_metadata(target, model.resolved_path());
    read_gguf_metadata(drafter, draft);
    if (drafter.architecture == "dflash") return "dflash2";
    if (drafter.architecture == "deepseek4-dspark") return "dspark";
    if (!drafter.architecture.empty() && drafter.architecture == target.architecture) return "mtp";
    throw std::invalid_argument("gufo runs DFlash2, MTP and DSpark drafts, not a draft with GGUF architecture '" +
                                drafter.architecture + "'");
}
reasoning::EffortLevels gufo_formatter_efforts(const ModelInfo& model) {
    const auto& architecture = model.gguf.architecture;
    bool qwen38 = false;
    if (gufo::needs_qwen_template(architecture)) {
        GgufMetadata parsed;
        bool matched = false;
        if (parse_gguf_metadata(parsed, model.resolved_path(), [&](const std::string& value) {
                matched = matched || gufo::is_qwen38_template(gguf_reader_detail::to_lower(value));
            }) && parsed.architecture == architecture) {
            qwen38 = matched;
        }
    }
    return gufo::fallback_efforts(architecture, qwen38);
}
const std::pair<BackendOperation, std::string_view> endpoints[] = {
    {BackendOperation::ChatCompletion, "/v1/chat/completions"},
    {BackendOperation::Completion, "/v1/completions"},
    {BackendOperation::Responses, "/v1/responses"}
};
}

std::vector<OperationBinding> configured_operation_bindings(const BackendDefinition& definition, TrustedCompatibility trusted) {
    std::vector<OperationBinding> bindings;
    for (const auto& program : definition.operations) {
        const auto& description = program.description;
        if (!executable(program)) throw std::invalid_argument("Configured transport signature is not installed");
        const auto handler = identity(description.operation, description.delivery);
        bindings.push_back({description, handler.handler, handler.codec});
    }
    const bool compatibility = trusted != TrustedCompatibility::None;
    if (trusted == TrustedCompatibility::LegacyNonChatSse) {
        std::vector<OperationBinding> legacy;
        for (const auto& [operation, endpoint] : endpoints) legacy.push_back({{operation, OperationDelivery::Streaming, k_all_operation_model_types, OperationProvenance::LegacyForwarding}, identity(operation, OperationDelivery::Streaming).handler, "sse"});
        bindings.insert(bindings.begin(), legacy.begin(), legacy.end());
    } else if (trusted == TrustedCompatibility::LegacyResponsesSse) {
        bindings.push_back({{BackendOperation::Responses, OperationDelivery::Streaming, k_all_operation_model_types, OperationProvenance::LegacyForwarding}, identity(BackendOperation::Responses, OperationDelivery::Streaming).handler, "sse"});
    } else if (trusted == TrustedCompatibility::LegacyFlmResponsesSse) {
        const auto excluded = static_cast<ModelTypeMask>(operation_model_type_mask(ModelType::TRANSCRIPTION) | operation_model_type_mask(ModelType::EMBEDDING));
        bindings.push_back({{BackendOperation::Responses, OperationDelivery::Streaming, static_cast<ModelTypeMask>(k_all_operation_model_types & ~excluded), OperationProvenance::LegacyForwarding}, identity(BackendOperation::Responses, OperationDelivery::Streaming).handler, "sse"});
    } else if (trusted == TrustedCompatibility::LegacyCompletionAndResponsesSse) {
        for (const auto op : {BackendOperation::Completion, BackendOperation::Responses}) {
            bindings.push_back({{op, OperationDelivery::Streaming, k_all_operation_model_types, OperationProvenance::LegacyForwarding}, identity(op, OperationDelivery::Streaming).handler, "sse"});
        }
    }
    validate_operation_binding_signatures(bindings, compatibility);
    return bindings;
}

ConfiguredServer::ConfiguredServer(std::shared_ptr<const ConfiguredBackendEntry> entry, const BackendContext& context, ConfiguredServerServices services)
    : WrappedServer(entry->records()["metadata"]["server_name"], effective_level(*entry, context.log_level), context.model_manager, context.backend_manager),
      entry_(std::move(entry)), services_(std::move(services)),
      cloud_registry_(context.cloud_registry),
      cloud_provider_(context.model_info ? context.model_info->cloud_provider : ""),
      transport_(TransportAccess{
          [this](const auto& endpoint, const auto& body, long timeout) { return WrappedServer::forward_request(endpoint, body, timeout); },
          [this](const auto& endpoint, long timeout) { return WrappedServer::forward_get_request(endpoint, timeout); },
          [this](const auto& endpoint, const auto& body, auto& sink, bool sse, long timeout, TelemetryCallback callback) {
              WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout, std::move(callback));
          }}) {
    if (!services_.launch) services_.launch = std::make_shared<EffectLaunchServices>(production_backend_effects(context.backend_manager, [this] { return choose_port(entry_->records().value("kind", "local") == "container" || !entry_->descriptor.containers.empty()); }), entry_->launch_compatibility.posix_executable_loader_path);
    if (!services_.make_process) services_.make_process = [](ProcessOutput output, const std::string& cwd) { return std::make_unique<NativeProcess>(output, cwd); };
    OperationAdapters adapters;
    adapters.completion = this;
    adapters.embeddings = this;
    adapters.reranking = this;
    adapters.classification = this;
    adapters.transcription = this;
    adapters.streaming_transcription = this;
    adapters.slots = this;
    adapters.tokenizer = this;
    adapters.text_to_speech = this;
    adapters.audio_generation = this;
    adapters.model_3d = this;
    adapters.image = this;
    adapters.upscale = this;
    adapters.completion_rejections = {
        [](WrappedServer& server, const json& request) { return server.chat_completion(request); },
        [](WrappedServer& server, const json& request) { return server.completion(request); },
        [](WrappedServer& server, const json& request) { return server.responses(request); }
    };
    adapters.responses = [](WrappedServer& server, const json& request) { return server.responses(request); };
    adapters.streaming_forwarder = [](WrappedServer& server, const std::string& endpoint, const std::string& body, httplib::DataSink& sink, bool sse, long timeout, TelemetryCallback callback) {
        server.forward_streaming_request(endpoint, body, sink, sse, timeout, std::move(callback));
    };
    if (entry_->definition) for (const auto& program : entry_->definition->operations) {
        if (program.description.operation <= BackendOperation::Responses) adapters.completion_implementations[static_cast<size_t>(program.description.operation)] = true;
    }
    if (entry_->runner_) for (const auto& binding : entry_->bindings) {
        if (binding.description.operation <= BackendOperation::Responses)
            adapters.completion_implementations[static_cast<size_t>(binding.description.operation)] = true;
    }
    const bool compatibility = entry_->compatibility != TrustedCompatibility::None;
    std::vector<OperationDescription> rejections;
    if (entry_->definition) {
        const auto msgs = entry_->definition->records.value("unsupported_messages", json::object());
        if (msgs.contains("image_variations")) {
            rejections.push_back({BackendOperation::ImageVariations, OperationDelivery::Buffered, k_all_operation_model_types, OperationProvenance::Implemented});
        }
        if (entry_->compatibility == TrustedCompatibility::LegacyFlmResponsesSse) {
            const auto transcription = operation_model_type_mask(ModelType::TRANSCRIPTION);
            const auto embedding = operation_model_type_mask(ModelType::EMBEDDING);
            rejections.push_back({BackendOperation::Embeddings, OperationDelivery::Buffered, transcription, OperationProvenance::Implemented});
            rejections.push_back({BackendOperation::Transcription, OperationDelivery::Buffered, static_cast<ModelTypeMask>(k_all_operation_model_types & ~transcription), OperationProvenance::Implemented});
            for (const auto op : {BackendOperation::ChatCompletion, BackendOperation::Completion, BackendOperation::Responses}) {
                rejections.push_back({op, OperationDelivery::Streaming, static_cast<ModelTypeMask>(transcription | embedding), OperationProvenance::LegacyForwarding});
            }
        }
    }
    bind_operations(OperationBindings(adapters, entry_->bindings, compatibility, std::move(rejections)));
    set_descriptor(&entry_->published_descriptor());
}

ConfiguredServer::~ConfiguredServer() {
    unload();
}

void ConfiguredServer::unload() {
    if (entry_->definition && entry_->definition->records.value("kind", "local") == "remote") {
        runtime::CloudState state{cloud_provider_, cloud_upstream_model_, cloud_registry_, cloud_loaded_};
        runtime::cloud_unload(state, get_model_name());
        cloud_loaded_ = state.loaded;
        return;
    }
    std::unique_lock<std::shared_mutex> lock(request_mutex_);
    stop_server();
    if (!profile_temp_dir_.empty()) {
        const std::string category = entry_->definition ? entry_->definition->records["metadata"]["log_category"].get<std::string>() : server_name_;
        runtime::cleanup_profile_temp_dir(profile_temp_dir_, category);
    }
}

bool ConfiguredServer::is_backend_alive() const {
    if (entry_->definition && entry_->definition->records.value("kind", "local") == "remote") {
        return cloud_loaded_;
    }
    return process_swap_in_progress_.load(std::memory_order_acquire)
        || WrappedServer::is_backend_alive();
}

std::string ConfiguredServer::get_backend_health_state() const {
    if (entry_->definition && entry_->definition->records.value("kind", "local") == "remote") {
        return cloud_loaded_ ? "ready" : "stopped";
    }
    return WrappedServer::get_backend_health_state();
}

void ConfiguredServer::reset_loaded_metadata() {
    chat_context_capacity_ = 0;
    parallel_report_ = json::object();
    set_reasoning_effort_levels({});
}
void ConfiguredServer::read_loaded_metadata(const std::string& name, const ModelInfo& model, const RecipeOptions& options,
                                            const json& launch_values) {
    const auto& launch = entry_->records().at("launch");
    const auto found = launch.find("loaded_metadata");
    if (found == launch.end()) return;
    const auto& records = *found;
    if (records.contains("context") && loaded_record_applies(records.at("context"), model)) {
        const auto source = records.at("context").at("source").get<std::string>();
        chat_context_capacity_ = source == "llamacpp_props"
            ? chat_context::llama_capacity(read_context_metadata("/props"))
            : chat_context::model_capacity(read_context_metadata("/v1/models"), name,
                  source == "models_context_length" ? "context_length" : "max_model_len");
    }
    if (records.contains("parallel") && loaded_record_applies(records.at("parallel"), model)) {
        const auto& record = records.at("parallel");
        const auto source = record.at("source").get<std::string>();
        if (source == "vllm") {
            parallel_report_ = parallel::vllm_report(get_launch_command(), chat_context_capacity_).to_json();
        } else {
            const bool llama = source == "llamacpp_slots";
            const json metadata = read_context_metadata(llama ? "/slots" : "/props");
            int requests = 0;
            if (record.value("verify", false)) {
                try {
                    requests = parallel::requested(options.get_option(parallel::kOption));
                } catch (...) {
                    stop_server();
                    throw;
                }
            }
            if (requests >= 1) {
                const auto context = per_request_context(launch_values, options);
                const std::string problem = llama ? parallel::llama_slots_problem(metadata, requests, context)
                                                  : parallel::gufo_props_problem(metadata, requests);
                if (!problem.empty()) {
                    stop_server();
                    if (!llama) {
                        throw ConfigurationException("gufo did not start " + std::to_string(requests) +
                                                     " parallel requests: " + problem);
                    }
                    const std::string message = "llama.cpp did not start " + std::to_string(requests) +
                        " parallel requests of " + std::to_string(context) + " tokens each: " + problem +
                        ". Check the llama.cpp backend version, llamacpp_args and memory.";
                    if (!metadata.is_array() || metadata.size() != static_cast<std::size_t>(requests))
                        throw ConfigurationException(message);
                    throw std::runtime_error(message);
                }
            }
            parallel_report_ = (llama ? parallel::llama_report(metadata, get_launch_command(), chat_context_capacity_)
                                      : parallel::gufo_report(metadata, get_launch_command(), chat_context_capacity_)).to_json();
        }
    }
    if (records.contains("reasoning") && loaded_record_applies(records.at("reasoning"), model)) {
        const auto& record = records.at("reasoning");
        if (record.at("source") == "llamacpp_props") {
            set_reasoning_effort_levels(reasoning::from_llamacpp_props(read_reasoning_metadata("/props")));
        } else {
            auto levels = reasoning::from_models(read_reasoning_metadata("/v1/models"), name);
            if (!levels && record.value("fallback", "") == "gufo_formatters") levels = gufo_formatter_efforts(model);
            set_reasoning_effort_levels(levels.value_or(reasoning::EffortLevels{}));
        }
    }
}
std::optional<int> ConfiguredServer::reresolve_auto_context(const std::string& backend, const ModelInfo& model, const RecipeOptions& options) {
    if (llamacpp_gpu_api(backend) == LlamacppGpuApi::None || !ctx_size_is_auto()) return std::nullopt;
    const json current = options.get_option("ctx_size");
    const std::int64_t ctx_size = current.is_number_integer() ? current.get<std::int64_t>() : 0;
    const int parallel_requests = parallel::requested(options.get_option(parallel::kOption));
    RecipeOptions auto_options = options;
    auto_options.set_option("ctx_size", -1);
    const auto fresh = resolve_auto_ctx_size_detailed(auto_options, model);
    const bool refresh = fresh.split.has_value() || ctx_size == -1;
    const std::int64_t target = refresh ? parallel::per_request_auto_context(fresh.value(), parallel_requests) : fresh.value();
    if (!refresh || target <= 0 || target == ctx_size) return std::nullopt;
    const int resolved = static_cast<int>((std::min)(target, static_cast<std::int64_t>((std::numeric_limits<int>::max)())));
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        recipe_options_.set_option("ctx_size", resolved);
    }
    LOG(INFO, "LlamaCpp") << "Auto-tune ctx_size re-resolved to " << resolved << " after backend installation" << std::endl;
    return resolved;
}
void ConfiguredServer::load(const std::string& name, const ModelInfo& model, const RecipeOptions& options, bool do_not_upgrade) {
    reset_loaded_metadata();
    if (entry_->runner_) {
        auto cancel = current_request_cancel_context();
        const auto outer = cancel.should_cancel;
        cancel.should_cancel = [this, outer] { return load_cancelled() || (outer && outer()); };
        const auto& log = entry_->launch_compatibility.load_log;
        const auto category = entry_->records().at("metadata").at("log_category").get<std::string>();
        std::shared_ptr<llamacpp::DecisionRuntime> decision;
        if (entry_->runner_->llamacpp_decision_contract()) decision = std::make_shared<llamacpp::DecisionRuntime>(name, model);
        const auto recipe = entry_->spec.effective_public_recipe();
        std::function<std::optional<int>(const std::string&)> installed_context;
        if (recipe == "llamacpp")
            installed_context = [&](const std::string& backend) { return reresolve_auto_context(backend, model, options); };
        std::optional<std::string> speculative_mode;
        if (recipe == "gufo" && model.type != ModelType::RERANKING) {
            speculative_mode = gufo_speculative_mode(model);
            const json gufo_args = options.get_option("gufo_args");
            parallel::gufo_session_args(parallel::requested(options.get_option(parallel::kOption)),
                utils::parse_custom_args(gufo_args.is_string() ? gufo_args.get<std::string>() : ""));
        }
        const auto prepared = entry_->runner_->prepare_load({name, model, options, log_level_, {},
            log && log->prepared ? std::function<void(const std::string&, const json&)>([&](const auto& phase, const auto& values) { log->prepared(category, phase, values); }) : nullptr,
            [this](DeviceType device) { device_type_ = device; }, installed_context, speculative_mode}, entry_->spec, *services_.launch, cancel);
        const auto& plan = prepared.plan;
        if (log && log->starting) log->starting(category, prepared.session->frame.values, plan.command);
        std::unique_ptr<ServerProcess> process;
        try {
            if (plan.container) {
                ContainerProcessServices effects;
                effects.cancelled = cancel.should_cancel;
                auto container = *plan.container;
                if (const auto* config = RuntimeConfig::global()) {
                    container.instance_port = config->port();
                    container.name = utils::ContainerManager::container_name(
                        container.recipe, container.backend, container.model, container.instance_port);
                    container.network = container.name;
                }
                process = std::make_unique<ContainerProcess>(plan.output, std::move(container), services_.containers,
                    services_.make_container_client ? services_.make_container_client(plan.output) : nullptr, std::move(effects));
            } else process = services_.make_process(plan.output, plan.working_directory);
            const auto& executable = *entry_->executable_definition;
            const auto& definition = executable.compiled().authorized().definition();
            start_server_with_policy(std::move(process), plan.command, plan.readiness_timeout_seconds,
                         {plan.command.ready_endpoint, plan.watchdog_enabled, true},
                         {{"definition_id", definition.key.id}, {"definition_hash", definition.definition_hash},
                          {"execution_id", executable.execution_id()},
                          {"backend", prepared.session->frame.values.at("launch").at("backend")}});
        } catch (...) {
            if (log && log->failure) log->failure(category, prepared.session->frame.values, plan.command);
            throw;
        }
        read_loaded_metadata(name, model, options, prepared.session->frame.values);
        if (log && log->success) log->success(category, prepared.session->frame.values, plan.command);
        if (decision) {
            const auto& hook = prepared.session->frame.values.at("launch").value("hook", json::object());
            decision->set_max_input_tokens(hook.value("max_input_tokens", 0));
        }
        std::atomic_store(&decision_, std::move(decision));
        std::atomic_store(&session_, prepared.session);
        return;
    }
    const std::string category = entry_->definition->records["metadata"]["log_category"];
    if (entry_->definition->records.value("kind", "local") == "remote") {
        runtime::CloudState state{cloud_provider_, cloud_upstream_model_, cloud_registry_, cloud_loaded_};
        runtime::cloud_load(state, name, model);
        cloud_provider_ = std::move(state.provider);
        cloud_upstream_model_ = std::move(state.upstream_model);
        cloud_loaded_ = state.loaded;
        return;
    }
    const auto& log = entry_->launch_compatibility.load_log;
    if (entry_->definition->records.at("launch").contains("profile")) {
        const std::string profile = entry_->definition->records.at("launch").at("profile").get<std::string>();
        runtime::ProfileLaunchRequest req{
            *entry_->definition, entry_->spec, *entry_->ops, name, model, options, log_level_,
            model_manager_, backend_manager_, load_cancel_flag(),
            [this] { return choose_port(); },
            [this](DeviceType device) { device_type_ = device; }
        };
        loom::bundle_ops::LoomLaunch loom_launch;
        if (profile == "loom") set_active_backend("");
        auto prepared = profile == "flm"
            ? runtime::prepare_flm_launch(req, get_model_type(), do_not_upgrade)
            : profile == "loom"
                ? runtime::prepare_loom_launch(req, loom_launch)
                : profile == "strata"
                    ? strata::prepare_launch(req, get_instance_id())
                    : runtime::prepare_profile_launch(req);
        std::unique_lock<std::shared_mutex> lock(request_mutex_);
        if (profile == "loom") {
            loom_served_model_id_ = loom_launch.served_model_id;
            set_active_backend(prepared.backend);
        }
        runtime::cleanup_profile_temp_dir(profile_temp_dir_, category);
        profile_temp_dir_ = std::move(prepared.temp_dir);
        max_model_len_ = prepared.max_model_len;
        mapping_.values = {{"model", {{"name", name}, {"checkpoint", model.checkpoint()}}}};
        const auto hints = entry_->definition->records.at("launch").value("startup_hints", std::vector<std::string>{});
        try {
            auto proc = prepared.custom_process ? std::move(prepared.custom_process)
                                                : services_.make_process(prepared.plan.output, prepared.plan.working_directory);
            start_server_with_policy(std::move(proc), prepared.plan.command, prepared.plan.readiness_timeout_seconds,
                {prepared.plan.command.ready_endpoint, prepared.plan.watchdog_enabled, true},
                {{"definition_id", entry_->definition->id}, {"definition_hash", entry_->definition->digest},
                 {"execution_id", entry_->definition->digest}, {"backend", prepared.backend}});
        } catch (const std::runtime_error& error) {
            runtime::cleanup_profile_temp_dir(profile_temp_dir_, category);
            max_model_len_ = 0;
            if (load_cancelled()) throw;
            if (profile == "flm") {
                runtime::log_flm_start_failure();
                throw;
            }
            if (profile == "loom") {
                const std::string detail = runtime::diagnose_loom_startup_failure(prepared.plan.command);
                if (!detail.empty()) throw std::runtime_error("loom-serve failed to start: " + detail);
                throw;
            }
            if (!hints.empty()) throw std::runtime_error(runtime::append_startup_hints(error.what(), hints));
            throw;
        }
        if (profile == "loom") {
            try {
                const auto loaded = runtime::wait_for_loom_bundle(
                    name, loom_launch, get_backend_port(),
                    [this] { return load_cancelled(); },
                    [this] { return is_backend_alive(); },
                    [this] { stop_server(); });
                chat_context_capacity_ = loaded.context_capacity;
                set_reasoning_effort_levels(loaded.reasoning_levels);
                parallel_report_ = loaded.parallel;
            } catch (...) {
                runtime::cleanup_profile_temp_dir(profile_temp_dir_, category);
                throw;
            }
            runtime::cleanup_profile_temp_dir(profile_temp_dir_, category);
        }
        read_loaded_metadata(name, model, options, json::object());
        return;
    }
    LaunchPlanner planner;
    planner.require_platform(*entry_->definition, *services_.launch);
    if (!log) LOG(INFO, category.c_str()) << "Loading model: " << name << std::endl;
    else if (log->loading) log->loading(category, name, options);
    LoadContext context{name, model, options, log_level_, {}};
    if (entry_->launch_compatibility.device_on_backend_selection) context.backend_selected = [this] {
        device_type_ = *entry_->launch_compatibility.device_on_backend_selection;
    };
    context.device_selected = [this](DeviceType device) { device_type_ = device; };
    if (log && log->prepared) context.phase_prepared = [&](const std::string& phase, const json& values) { log->prepared(category, phase, values); };
    const auto inputs = planner.prepare(*entry_->definition, entry_->spec, context, *services_.launch);
    const std::string selected_backend = inputs.values.at("launch").at("backend").get<std::string>();
    const auto artifacts = entry_->definition->records.value("artifacts", json::object());
    for (const auto& [artifact_name, artifact] : artifacts.items()) {
        if (!artifact.value("acquires_lazily", false)) continue;
        bool should_acquire = true;
        if (artifact.contains("acquire_on_backends")) {
            const auto& allowed = artifact["acquire_on_backends"];
            should_acquire = std::find(allowed.begin(), allowed.end(), selected_backend) != allowed.end();
        }
        if (should_acquire) {
            runtime::acquire_lazy_artifact(model_manager_, model, artifact.at("role").get<std::string>(),
                inputs.values["artifacts"].value("main", ""), do_not_upgrade, category);
        }
    }
    const auto plan = planner.plan(*entry_->definition, inputs);
    std::unique_lock<std::shared_mutex> lock(request_mutex_);
    mapping_.values = inputs.values;
    last_inputs_ = inputs;
    last_plan_ = plan;
    companion_cache_.clear();
    if (!log) LOG(INFO, category.c_str()) << "Starting " << plan.command.program << " on port " << plan.command.port << std::endl;
    else if (log->starting) log->starting(category, inputs.values, plan.command);
    const auto hooks = entry_->definition->records.value("hooks", json::object());
    try {
        start_v1_process(plan, inputs);
    } catch (const std::runtime_error& error) {
        if (!hooks.contains("start_failure") || load_cancelled()) throw;
        const auto details = installed_backend_hooks().target<StartFailureHook>(hooks["start_failure"]["id"].get<std::string>(), HookStage::StartFailure)(plan.command.program, plan.command.args);
        throw std::runtime_error(std::string(error.what()) + (details.empty() ? "" : ": " + details));
    }
    read_loaded_metadata(name, model, options, inputs.values);
}
void ConfiguredServer::start_v1_process(const LaunchPlan& plan, const ResolvedLaunchInputs& inputs, long timeout_override) {
    const long timeout = timeout_override > 0 ? timeout_override : plan.readiness_timeout_seconds;
    start_server_with_policy(services_.make_process(plan.output, plan.working_directory), plan.command,
                 timeout, {plan.command.ready_endpoint, plan.watchdog_enabled, true},
                 {{"definition_id", entry_->definition->id}, {"definition_hash", entry_->definition->digest},
                  {"execution_id", entry_->definition->digest}, {"backend", inputs.values.at("launch").at("backend")}});
}
LaunchPlan ConfiguredServer::build_v1_plan_with_fresh_ports(ResolvedLaunchInputs inputs) const {
    const auto& launch = entry_->definition->records.at("launch");
    for (const auto& port : launch.at("ports")) {
        const auto strategy = port.value("strategy", "standard");
        int number = 0;
        if (strategy == "offset") {
            number = inputs.values["launch"]["ports"][port["base"].get<std::string>()].get<int>() + port["offset"].get<int>();
        } else if (strategy == "probe") {
            for (int attempt = 0, start = 8001, span = port.value("span", 1); attempt < port.value("attempts", 1); ++attempt) {
                const int candidate = services_.launch->find_free_port(start);
                if (candidate == 0) break;
                int free_count = 1;
                while (free_count < span && services_.launch->find_free_port(candidate + free_count) == candidate + free_count) ++free_count;
                if (free_count == span) { number = candidate; break; }
                start = candidate + 1;
            }
        } else {
            number = services_.launch->allocate_port();
        }
        if (port["reject_zero"] == true && number == 0) throw std::runtime_error(port["error"].get<std::string>());
        inputs.values["launch"]["ports"][port["name"].get<std::string>()] = number;
    }
    return LaunchPlanner().plan(*entry_->definition, inputs);
}
const OperationProgram* ConfiguredServer::program(BackendOperation operation, OperationDelivery delivery) const {
    if (!entry_->definition) return nullptr;
    const OperationProgram* fallback = nullptr;
    size_t matches = 0;
    for (const auto& program : entry_->definition->operations) {
        if (program.description.operation != operation || program.description.delivery != delivery) continue;
        ++matches;
        if (!fallback) fallback = &program;
        if (program.description.model_types & operation_model_type_mask(get_model_type())) return &program;
    }
    return matches == 1 ? fallback : nullptr;
}
const OperationProgram& ConfiguredServer::bound(BackendOperation operation) const {
    const auto* selected = program(operation, OperationDelivery::Buffered);
    if (!selected) throw std::invalid_argument(std::string(backend_operation_name(operation)) + " adapter is not bound");
    return *selected;
}
json ConfiguredServer::send_json(const MappedRequest& mapped, const json& request) {
    auto response = transport_.send_json(mapped);
    for (const auto& id : mapped.operation->response_hooks) response = installed_backend_hooks().target<ResponseHook>(id, HookStage::Response)(std::move(response), request, get_model_name());
    return response;
}
json ConfiguredServer::send_completion(BackendOperation operation, const json& request) {
    if (entry_->runner_) return send_v2(operation, request);
    if (entry_->definition && entry_->definition->records.value("kind", "local") == "remote") {
        runtime::CloudState state{cloud_provider_, cloud_upstream_model_, cloud_registry_, cloud_loaded_};
        if (operation == BackendOperation::ChatCompletion) {
            return runtime::cloud_completion(state, server_name_, "/chat/completions", request, current_request_cancel_context());
        }
        if (operation == BackendOperation::Completion) {
            return runtime::cloud_completion(state, server_name_, "/completions", request, current_request_cancel_context());
        }
        return runtime::cloud_responses(state);
    }
    if (entry_->definition && entry_->definition->records.contains("launch") &&
        entry_->definition->records["launch"].value("profile", "") == "flm") {
        runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
            [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse, long t, TelemetryCallback cb) {
                WrappedServer::forward_streaming_request(p, b, s, sse, t, std::move(cb));
            }};
        if (operation == BackendOperation::ChatCompletion) return runtime::flm_chat_completion(bridge, request);
        if (operation == BackendOperation::Completion) return runtime::flm_completion(bridge, request);
        return runtime::flm_responses();
    }
    if (const auto* selected = program(operation, OperationDelivery::Buffered)) {
        if (selected->kind == "loom_chat_json") {
            return runtime::loom_chat_completion(loom_served_model_id_, get_model_name(), request,
                [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); });
        }
        json prepared = request;
        if (selected->request_context_fit) {
            runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
                get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
                [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
                [this] { return get_process_id(); }, [this] { note_backend_activity(); },
                [this] { stop_server(); },
                [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
                [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
                [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
                [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
            prepared = runtime::fit_context_max_tokens(*selected->request_context_fit, bridge, request);
        }
        return send_json(RequestMapper().map(*selected, mapping_, prepared), prepared);
    }
    const auto messages = entry_->definition->records.value("unsupported_messages", json::object());
    const std::string name(backend_operation_name(operation));
    if (messages.contains(name)) {
        json err = {{"message", messages[name]}, {"type", "unsupported_operation"}};
        if (!messages.value("omit_code", false)) err["code"] = "model_not_applicable";
        return json{{"error", err}};
    }
    if (operation == BackendOperation::ChatCompletion) return WrappedServer::chat_completion(request);
    if (operation == BackendOperation::Completion) return WrappedServer::completion(request);
    return WrappedServer::responses(request);
}
json ConfiguredServer::chat_completion(const json& request) { return send_completion(BackendOperation::ChatCompletion, request); }
json ConfiguredServer::completion(const json& request) { return send_completion(BackendOperation::Completion, request); }
json ConfiguredServer::responses(const json& request) { return send_completion(BackendOperation::Responses, request); }
json ConfiguredServer::embeddings(const json& request) {
    if (entry_->runner_) return send_v2(BackendOperation::Embeddings, request);
    const auto& selected = bound(BackendOperation::Embeddings);
    if (selected.kind == "flm_json") {
        runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
            [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse, long t, TelemetryCallback cb) {
                WrappedServer::forward_streaming_request(p, b, s, sse, t, std::move(cb));
            }};
        return runtime::flm_embeddings(bridge, request);
    }
    return send_json(RequestMapper().map(selected, mapping_, request), request);
}
json ConfiguredServer::reranking(const json& request) { return entry_->runner_ ? send_v2(BackendOperation::Reranking, request) : send_json(RequestMapper().map(bound(BackendOperation::Reranking), mapping_, request), request); }
json ConfiguredServer::get_slots() {
    if (entry_->runner_) return send_v2(BackendOperation::Slots, json::object());
    if (entry_->definition->records.contains("launch") &&
        entry_->definition->records["launch"].value("profile", "") == "strata") {
        return strata::slots(bound(BackendOperation::Slots).path,
            [this](const std::string& path) { return WrappedServer::forward_get_request(path); });
    }
    return send_json(RequestMapper().map(bound(BackendOperation::Slots), mapping_, json::object()), json::object());
}
json ConfiguredServer::slots_action(int slot_id, const std::string& action, const json& request_body) {
    if (entry_->runner_) return send_v2(BackendOperation::SlotAction, request_body, slot_id, action);
    auto mapped = RequestMapper().map(bound(BackendOperation::SlotAction), mapping_, request_body);
    for (const auto& [name, value] : {std::pair<std::string, std::string>{"{slot_id}", std::to_string(slot_id)}, {"{action}", action}}) {
        const auto found = mapped.path.find(name);
        if (found != std::string::npos) mapped.path.replace(found, name.size(), value);
    }
    return send_json(mapped, request_body);
}
json ConfiguredServer::tokenize(const json& request_body) { return entry_->runner_ ? send_v2(BackendOperation::Tokenize, request_body) : send_json(RequestMapper().map(bound(BackendOperation::Tokenize), mapping_, request_body), request_body); }

json ConfiguredServer::send_v2(BackendOperation operation, const json& request, int slot_id, const std::string& action) {
    const auto session = std::atomic_load(&session_);
    if (!session) throw std::logic_error("Configured v2 session is not loaded");
    const auto cancel = current_request_cancel_context();
    try {
        auto mapped = entry_->runner_->map_request(operation, OperationDelivery::Buffered, get_model_type(), *session, request, {}, cancel);
        if (operation == BackendOperation::SlotAction) {
            if (slot_id < 0 || action.empty() || action.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
                throw std::invalid_argument("Invalid slot action");
            for (const auto& item : {std::pair<std::string, std::string>{"{slot_id}", std::to_string(slot_id)}, {"{action}", action}}) {
                const auto found = mapped.path.find(item.first);
                if (found != std::string::npos) mapped.path.replace(found, item.first.size(), item.second);
            }
        }
        auto response = transport_.send_json(mapped);
        return entry_->runner_->map_response(operation, get_model_type(), *session, request, std::move(response), cancel);
    } catch (const utils::HttpClientCancellationException&) {
        return ErrorResponse::create("Request cancelled by client", ErrorType::INVALID_REQUEST);
    }
}
OperationHookContext ConfiguredServer::hook_context() {
    return {mapping_.values, entry_->definition->records["metadata"]["log_category"].get_ref<const std::string&>(), get_backend_port(), get_base_url(),
        [this](const std::string& endpoint, const json& body, long timeout) { return WrappedServer::forward_request(endpoint, body, timeout); },
        [this] { return is_backend_alive(); },
        [this](const std::string& reason) {
            if (!was_watchdog_triggered()) request_backend_reset_from_watchdog(reason);
            throw BackendStreamRetryableReset(get_watchdog_reset_reason());
        }};
}
llamacpp::DecisionTransport ConfiguredServer::decision_transport() {
    return {[this](const std::string& endpoint, const json& body) { return WrappedServer::forward_request(endpoint, body); },
        [this](const std::string& endpoint, const nlohmann::ordered_json& body) { return WrappedServer::forward_ordered_request(endpoint, body); }};
}
nlohmann::ordered_json ConfiguredServer::systemone(const nlohmann::ordered_json& request) {
    if (entry_->definition && entry_->definition->records.contains("launch") &&
        entry_->definition->records["launch"].value("profile", "") == "flm") {
        runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
            [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse, long t, TelemetryCallback cb) {
                WrappedServer::forward_streaming_request(p, b, s, sse, t, std::move(cb));
            }};
        return runtime::flm_systemone(bridge, request);
    }
    const auto decision = std::atomic_load(&decision_);
    if (!decision) return nlohmann::ordered_json(ErrorResponse::from_exception(UnsupportedOperationException("SystemOne", get_model_name())));
    return decision->systemone(decision_transport(), request);
}
json ConfiguredServer::classify(const json& request) {
    if (entry_->runner_) {
        const auto decision = std::atomic_load(&decision_);
        if (!decision) return ErrorResponse::from_exception(UnsupportedOperationException("Classification", get_model_name()));
        return decision->classify(decision_transport(), request);
    }
    if (entry_->definition && entry_->definition->records.contains("launch") &&
        entry_->definition->records["launch"].value("profile", "") == "flm") {
        runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
            [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse, long t, TelemetryCallback cb) {
                WrappedServer::forward_streaming_request(p, b, s, sse, t, std::move(cb));
            }};
        return runtime::flm_classify(bridge, request);
    }
    const auto& selected = bound(BackendOperation::Classification);
    return installed_backend_hooks().target<OperationHook>(selected.handler, HookStage::Operation)(hook_context(), request);
}
json ConfiguredServer::audio_transcriptions(const json& request) {
    const auto& selected = bound(BackendOperation::Transcription);
    if (!selected.handler.empty()) {
        return installed_backend_hooks().target<OperationHook>(selected.handler, HookStage::Operation)(hook_context(), request);
    }
    if (selected.kind == "flm_transcription") {
        runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
            [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse, long t, TelemetryCallback cb) {
                WrappedServer::forward_streaming_request(p, b, s, sse, t, std::move(cb));
            }};
        return runtime::flm_audio_transcriptions(bridge, request);
    }
    const std::string category = entry_->definition->records["metadata"]["log_category"];
    try {
        if (!request.contains("file_data")) {
            throw std::runtime_error("Missing 'file_data' in request");
        }
        const std::string audio_data = request["file_data"].get<std::string>();
        if (audio_data.empty()) {
            throw std::runtime_error("Empty audio data");
        }
        const std::string filename = request.value("filename", "audio.wav");
        utils::MultipartField audio_file;
        audio_file.name = "file";
        audio_file.data = audio_data;
        audio_file.filename = std::filesystem::path(filename).filename().string();
        audio_file.content_type = audio_content_type_for(filename);
        const std::string response_format = request.value("response_format", "json");
        const auto fields = configured::build_transcription_multipart_fields(std::move(audio_file), request, false);
        const std::string url = get_base_url() + selected.path;
        LOG(DEBUG, category.c_str()) << "Sending multipart request to " << url << std::endl;
        utils::HttpResponse res;
        {
            std::lock_guard<std::mutex> lock(inference_mutex_);
            res = utils::HttpClient::post_multipart(url, fields, transport_timeout(BackendOperation::Transcription, selected.timeout_seconds),
                utils::HttpSecurityPolicy::TrustedLoopback, current_request_cancel_context());
        }
        if (res.status_code != 200) {
            throw std::runtime_error(entry_->descriptor.binary + " returned status " +
                                     std::to_string(res.status_code) + ": " + res.body);
        }
        return audio::interpret_transcription_body(res.body, response_format);
    } catch (const std::exception& e) {
        return json{{"error", {{"message", std::string("Transcription failed: ") + e.what()}, {"type", "audio_processing_error"}}}};
    }
}
std::string ConfiguredServer::get_streaming_address() {
    const auto* selected = program(BackendOperation::StreamingTranscription, OperationDelivery::Realtime);
    if (!selected) throw std::invalid_argument("Streaming transcription adapter is not bound");
    const json::json_pointer port("/launch/ports/" + selected->port);
    return mapping_.values.contains(port) ? "tcp://127.0.0.1:" + std::to_string(mapping_.values.at(port).get<int>()) : "";
}
const OperationProgram* ConfiguredServer::media(OperationDelivery delivery) const {
    const auto mode_mask = operation_model_type_mask(get_model_type());
    if (const auto* speech = program(BackendOperation::TextToSpeech, delivery);
        speech && (speech->description.model_types & mode_mask)) return speech;
    if (delivery == OperationDelivery::Buffered) {
        if (const auto* audio = program(BackendOperation::AudioGeneration, delivery);
            audio && (audio->description.model_types & mode_mask)) return audio;
    }
    if (const auto* speech = program(BackendOperation::TextToSpeech, delivery)) return speech;
    return delivery == OperationDelivery::Buffered ? program(BackendOperation::AudioGeneration, delivery) : nullptr;
}
bool ConfiguredServer::execute_async_stage(const AsyncJobConfig& cfg, const std::string& path, const std::string& body,
                                           const std::string& category, std::string& result, std::string& error) {
    const std::string stage = !path.empty() && path[0] == '/' ? path.substr(1) : path;
    const auto cancel = WrappedServer::current_request_cancel_context();
    auto cancelled = [&]() {
        if (!cancel.cancelled()) return false;
        LOG(INFO, category.c_str()) << stage << " cancelled" << std::endl;
        error = stage + " cancelled";
        return true;
    };
    try {
        if (cancelled()) return false;
        const std::string base = get_base_url();
        const auto submit = utils::HttpClient::post(
            base + path, body, {{"Content-Type", "application/json"}},
            cfg.submit_timeout, utils::HttpSecurityPolicy::TrustedLoopback, cancel);
        if (cancelled()) return false;
        if (submit.status_code != 200) {
            LOG(ERROR, category.c_str()) << stage << " submit failed (HTTP " << submit.status_code << "): " << submit.body << std::endl;
            error = stage + " submit failed (HTTP " + std::to_string(submit.status_code) + ")";
            return false;
        }
        const std::string job_id = json::parse(submit.body).value(cfg.id_field, std::string());
        if (job_id.empty()) {
            LOG(ERROR, category.c_str()) << stage << " submit returned no job id: " << submit.body << std::endl;
            error = stage + " submit returned no job id";
            return false;
        }
        const std::string poll_url = base + replace_all_placeholder(cfg.poll_path_template, "{id}", job_id);
        std::string status;
        for (int i = 0; i < cfg.max_polls; ++i) {
            if (cancelled()) return false;
            const auto poll = utils::HttpClient::get(poll_url, {}, cfg.poll_timeout, utils::HttpSecurityPolicy::TrustedLoopback, 0, cancel);
            if (cancelled()) return false;
            if (poll.status_code == 200) {
                try { status = json::parse(poll.body).value(cfg.status_field, std::string()); }
                catch (...) { status.clear(); }
            }
            if (std::find(cfg.terminal_statuses.begin(), cfg.terminal_statuses.end(), status) != cfg.terminal_statuses.end()) break;
            if (cancelled()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(cfg.poll_interval_ms));
        }
        if (status != cfg.done_status) {
            LOG(ERROR, category.c_str()) << stage << " job " << job_id << " ended with status '" << status << "'" << std::endl;
            error = stage + " job ended with status '" + status + "'";
            return false;
        }
        if (cancelled()) return false;
        const std::string result_url = base + replace_all_placeholder(cfg.result_path_template, "{id}", job_id);
        const auto fetched = utils::HttpClient::get(result_url, {}, cfg.result_timeout, utils::HttpSecurityPolicy::TrustedLoopback, 0, cancel);
        if (cancelled()) return false;
        if (fetched.status_code != 200) {
            LOG(ERROR, category.c_str()) << "fetching " << stage << " job result failed (HTTP " << fetched.status_code << ")" << std::endl;
            error = "fetching " + stage + " job result failed (HTTP " + std::to_string(fetched.status_code) + ")";
            return false;
        }
        result = fetched.body;
        return true;
    } catch (const std::exception&) {
        if (cancelled()) return false;
        throw;
    }
}
void ConfiguredServer::run_async_job(const OperationProgram& selected, const json& request, httplib::DataSink& sink) {
    const std::string category = entry_->definition->records["metadata"]["log_category"];
    auto fail = [&sink](const std::string& message) {
        const std::string payload = json{{"error", {{"message", message}, {"type", "backend_error"}}}}.dump();
        sink.write(payload.data(), payload.size());
    };
    try {
        if (WrappedServer::current_request_cancel_context().cancelled()) {
            fail("audio generation cancelled");
            return;
        }
        const auto& cfg = *selected.async_job;
        auto mapped = RequestMapper().map(selected, mapping_, request);
        std::string main_body;
        std::string error;
        if (cfg.pre_stage) {
            const auto& pre = *cfg.pre_stage;
            const std::string field_val = string_field(request, pre.request_field);
            const std::string normalized = trim_lower(field_val);
            const bool skip_pre = normalized.empty() || normalized == trim_lower(pre.sentinel_value);
            if (!skip_pre) {
                json pre_context = mapping_.values;
                pre_context["request"] = request;
                for (const auto& [destination, expr] : pre.set) {
                    const auto val = expr.evaluate(pre_context);
                    if (val) mapped.body[json::json_pointer(destination)] = *val;
                }
                const std::string pre_stage_name = !pre.path.empty() && pre.path[0] == '/' ? pre.path.substr(1) : pre.path;
                if (WrappedServer::current_request_cancel_context().cancelled()) {
                    fail(pre_stage_name + " cancelled");
                    return;
                }
                if (!execute_async_stage(cfg, pre.path, mapped.body.dump(), category, main_body, error)) {
                    fail(error);
                    return;
                }
            } else {
                mapped.body[pre.fallback_field] = pre.fallback_value;
                main_body = mapped.body.dump();
            }
        } else {
            main_body = mapped.body.dump();
        }
        const std::string main_stage_name = !selected.path.empty() && selected.path[0] == '/' ? selected.path.substr(1) : selected.path;
        if (WrappedServer::current_request_cancel_context().cancelled()) {
            fail(main_stage_name + " cancelled");
            return;
        }
        std::string result;
        if (!execute_async_stage(cfg, selected.path, main_body, category, result, error)) {
            fail(error);
            return;
        }
        if (cfg.result_extract) {
            result = extract_multipart_part(result, *cfg.result_extract);
            if (result.empty()) {
                LOG(ERROR, category.c_str()) << cfg.result_extract->missing_error << std::endl;
                fail(cfg.result_extract->missing_error);
                return;
            }
        }
        sink.write(result.data(), result.size());
    } catch (const std::exception& e) {
        LOG(ERROR, category.c_str()) << "audio_generations failed: " << e.what() << std::endl;
        fail(e.what());
    }
}
std::string ConfiguredServer::render_companion_sample(const CompanionSwapConfig& cfg, const std::string& trigger,
                                                      const std::string& artifact_path, httplib::DataSink& sink,
                                                      std::chrono::steady_clock::time_point deadline) {
    const std::string category = entry_->definition->records["metadata"]["log_category"];
    ResolvedLaunchInputs companion_inputs = last_inputs_;
    companion_inputs.values["artifacts"]["main"] = artifact_path;
    const LaunchPlan companion_plan = build_v1_plan_with_fresh_ports(std::move(companion_inputs));
    auto designer = services_.make_process(companion_plan.output, companion_plan.working_directory);
    const std::string base = "http://" + utils::bracket_host_if_ipv6(designer->start(companion_plan.command)) + ":"
                             + std::to_string(companion_plan.command.port);
    bool ready = false;
    while (!ready && std::chrono::steady_clock::now() < deadline) {
        if (sink_cancelled(sink)) throw std::runtime_error("voice design cancelled by client");
        if (!designer->running()) throw std::runtime_error("voice-design backend exited during startup");
        try {
            const long health_timeout = std::min<long>(2, remaining_seconds(deadline));
            if (health_timeout <= 0) break;
            const auto health = utils::HttpClient::get(
                base + companion_plan.command.ready_endpoint, {}, health_timeout,
                utils::HttpSecurityPolicy::TrustedLoopback);
            ready = (health.status_code == 200);
        } catch (const std::exception&) {
            ready = false;
        }
        if (!ready && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    }
    if (!ready) throw std::runtime_error("voice-design backend timed out while becoming ready");
    if (sink_cancelled(sink)) throw std::runtime_error("voice design cancelled by client");
    const long post_timeout = remaining_seconds(deadline);
    if (post_timeout <= 0) throw std::runtime_error("voice design deadline expired before generation");
    json eval_ctx = mapping_.values;
    eval_ctx["request"] = {{"trigger", trigger}};
    json body = json::object();
    for (const auto& [destination, expr] : cfg.request_set) {
        const auto val = expr.evaluate(eval_ctx);
        if (val) body[json::json_pointer(destination)] = *val;
    }
    int backend_status = 200;
    std::string response_body;
    const auto response = utils::HttpClient::post_stream(
        base + cfg.endpoint, body.dump(),
        [&response_body](const char* data, size_t length) {
            response_body.append(data, length);
            return true;
        },
        {{"Content-Type", "application/json"}}, post_timeout,
        [&backend_status](int status) { backend_status = status; },
        utils::HttpSecurityPolicy::TrustedLoopback,
        [&sink]() { return sink_cancelled(sink); });
    if (sink_cancelled(sink)) throw std::runtime_error("voice design cancelled by client");
    if (response.curl_code != 0) throw std::runtime_error("voice design transport failed: " + response.curl_error);
    const int status = backend_status != 200 ? backend_status : response.status_code;
    if (status != 200 || response_body.empty()) {
        throw std::runtime_error("voice design failed: HTTP " + std::to_string(status));
    }
    designer->stop();
    LOG(INFO, category.c_str()) << "Companion subprocess released" << std::endl;
    return utils::JsonUtils::base64_encode(response_body);
}
std::string ConfiguredServer::run_companion_swap(const CompanionSwapConfig& cfg, const std::string& trigger,
                                                 const std::string& artifact_path, httplib::DataSink& sink) {
    if (const auto cached = companion_cache_.find(trigger); cached != companion_cache_.end()) {
        return cached->second;
    }
    const std::string category = entry_->definition->records["metadata"]["log_category"];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.deadline_seconds);
    ProcessSwapGuard swap_guard(process_swap_in_progress_);
    LOG(INFO, category.c_str()) << "Running companion swap for: " << trigger << std::endl;
    stop_server();
    std::string sample;
    try {
        sample = render_companion_sample(cfg, trigger, artifact_path, sink, deadline);
        const long restart_timeout = remaining_seconds(deadline);
        if (restart_timeout <= 0) {
            throw std::runtime_error("voice design deadline expired before speech restart");
        }
        const LaunchPlan restarted = build_v1_plan_with_fresh_ports(last_inputs_);
        last_plan_ = restarted;
        start_v1_process(restarted, last_inputs_, restart_timeout);
    } catch (...) {
        try {
            const LaunchPlan recovery = build_v1_plan_with_fresh_ports(last_inputs_);
            last_plan_ = recovery;
            start_v1_process(recovery, last_inputs_, cfg.recovery_seconds);
        } catch (const std::exception& e) {
            LOG(ERROR, category.c_str())
                << "Main model failed to restart after an unsuccessful companion swap: "
                << e.what() << std::endl;
        }
        throw;
    }
    companion_cache_[trigger] = sample;
    return sample;
}
json ConfiguredServer::apply_companion_swap(const CompanionSwapConfig& cfg, const json& request, httplib::DataSink& sink) {
    json forwarded = request;
    const std::string trigger = string_field(forwarded, cfg.trigger_field);
    forwarded.erase(cfg.trigger_field);
    if (trigger.empty() || (!cfg.skip_if_present.empty() && forwarded.contains(cfg.skip_if_present))) {
        return forwarded;
    }
    const std::string artifact_path = mapping_.values.contains("artifacts")
        ? mapping_.values["artifacts"].value(cfg.artifact, std::string()) : std::string();
    if (artifact_path.empty()) {
        throw std::runtime_error(cfg.missing_artifact_error);
    }
    forwarded[cfg.target_field] = run_companion_swap(cfg, trigger, artifact_path, sink);
    return forwarded;
}
void ConfiguredServer::audio_speech(const json& request, httplib::DataSink& sink) {
    const auto* selected = program(BackendOperation::TextToSpeech, OperationDelivery::Buffered);
    if (!selected) selected = program(BackendOperation::TextToSpeech, OperationDelivery::Streaming);
    if (!selected) throw std::invalid_argument("Text to speech adapter is not bound");
    if (selected->companion_swap) {
        const auto& cfg = *selected->companion_swap;
        const std::string trigger = string_field(request, cfg.trigger_field);
        const bool needs_swap = !trigger.empty() && (cfg.skip_if_present.empty() || !request.contains(cfg.skip_if_present));
        if (needs_swap) {
            std::unique_lock<std::shared_mutex> lock(request_mutex_);
            const json prepared = apply_companion_swap(cfg, request, sink);
            transport_.send_stream(RequestMapper().map(*selected, mapping_, prepared), sink);
            return;
        }
        std::shared_lock<std::shared_mutex> lock(request_mutex_);
        transport_.send_stream(RequestMapper().map(*selected, mapping_, request), sink);
        return;
    }
    transport_.send_stream(RequestMapper().map(*selected, mapping_, request), sink);
}
void ConfiguredServer::audio_generations(const json& request, httplib::DataSink& sink) {
    const auto* selected = program(BackendOperation::AudioGeneration, OperationDelivery::Buffered);
    if (!selected) throw std::invalid_argument("Audio generation adapter is not bound");
    std::shared_lock<std::shared_mutex> lock(request_mutex_);
    if (selected->kind == "http_async_job") {
        run_async_job(*selected, request, sink);
        return;
    }
    transport_.send_stream(RequestMapper().map(*selected, mapping_, request), sink);
}
void ConfiguredServer::model_3d_generations(const json& request, httplib::DataSink& sink) {
    const auto& selected = bound(BackendOperation::Model3DGeneration);
    if (!selected.handler.empty()) {
        installed_backend_hooks().target<SinkOperationHook>(selected.handler, HookStage::SinkOperation)(hook_context(), request, sink);
        return;
    }
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    runtime::thenoise_model_3d_generations(bridge, request, sink);
}
json ConfiguredServer::image_generations(const json& request) {
    const auto& selected = bound(BackendOperation::ImageGeneration);
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    if (selected.kind == "sdcpp_image_json") return runtime::sdcpp_image_generations(bridge, request);
    if (selected.kind == "thenoise_job") return runtime::thenoise_image_generations(bridge, request);
    throw std::invalid_argument("Image generation adapter is not bound");
}
json ConfiguredServer::image_edits(const json& request) {
    const auto& selected = bound(BackendOperation::ImageEdits);
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    if (selected.kind == "sdcpp_image_multipart") return runtime::sdcpp_image_edits(bridge, request);
    if (selected.kind == "thenoise_job") return runtime::thenoise_image_edits(bridge, request);
    throw std::invalid_argument("Image edits adapter is not bound");
}
json ConfiguredServer::image_variations(const json& request) {
    if (const auto* selected = program(BackendOperation::ImageVariations, OperationDelivery::Buffered)) {
        runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
            get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
            [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
            [this] { return get_process_id(); }, [this] { note_backend_activity(); },
            [this] { stop_server(); },
            [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
            [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
            [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
            [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
        return runtime::sdcpp_image_variations(bridge, *selected, request);
    }
    if (entry_->definition) {
        const auto msgs = entry_->definition->records.value("unsupported_messages", json::object());
        if (msgs.contains("image_variations")) {
            json err = {{"message", msgs["image_variations"]}, {"type", "unsupported_operation"}};
            if (!msgs.value("omit_code", false)) err["code"] = "model_not_applicable";
            return json{{"error", err}};
        }
    }
    return ErrorResponse::from_exception(UnsupportedOperationException("Image variations", entry_->descriptor.recipe));
}
json ConfiguredServer::video_generations(const json& request, std::atomic<bool>* cancel, const ProgressFn& progress) {
    if (!entry_->definition || !entry_->definition->records.contains("video")) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Video generation", device_type_to_string(get_device_type())));
    }
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    const std::string protocol = entry_->definition->records.at("video").at("protocol").get<std::string>();
    if (protocol == "sdcpp_async_poll") return runtime::sdcpp_video_generations(bridge, request, cancel, progress);
    if (protocol == "thenoise_job_api") return runtime::thenoise_video_generations(bridge, request, cancel, progress);
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Video generation", device_type_to_string(get_device_type())));
}
std::string ConfiguredServer::upscale_via_cli(const std::string& b64_image, const std::string& upscale_model_path, double upscale_factor) {
    const auto& selected = bound(BackendOperation::Upscale);
    if (!selected.cli_upscale) throw std::invalid_argument("Upscale adapter is not bound");
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    return runtime::execute_cli_upscale(bridge, *selected.cli_upscale, b64_image, upscale_model_path, upscale_factor);
}
json ConfiguredServer::run_thenoise_job(const std::string& kind, const json& body,
                                                 const utils::RequestCancelToken& cancel, json& status,
                                                 utils::HttpResponse& content, long content_timeout,
                                                 std::chrono::milliseconds render_timeout,
                                                 std::chrono::milliseconds poll_interval) {
    runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
        get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
        [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
        [this] { return get_process_id(); }, [this] { note_backend_activity(); },
        [this] { stop_server(); },
        [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
        [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
        [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
        [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
    return runtime::thenoise_run_job(bridge, kind, body, cancel, status, content, content_timeout, render_timeout, poll_interval);
}
std::map<std::string, nlohmann::json> ConfiguredServer::get_additional_telemetry() {
    std::map<std::string, nlohmann::json> out;
    const std::string url = get_additional_telemetry_url();
    const auto parser = get_additional_telemetry_parser();
    if (!url.empty() && parser) {
        try {
            const auto response = utils::HttpClient::get(url, {}, 1, utils::HttpSecurityPolicy::TrustedLoopback);
            if (response.status_code == 200) {
                out = parser(response.body);
            }
        } catch (const std::exception&) {
        }
    }
    const int port = get_backend_port();
    if (port <= 0) return out;
    const auto& records = entry_->records();
    if (!records.contains("telemetry") || !records["telemetry"].is_object()) return out;
    const auto& telemetry = records["telemetry"];
    const std::string base = "http://127.0.0.1:" + std::to_string(port);

    if (telemetry.contains("memory_path") && telemetry["memory_path"].is_string()) {
        const std::string path = telemetry["memory_path"].get<std::string>();
        if (!path.empty() && path[0] == '/') {
            try {
                const auto response = utils::HttpClient::get(base + path, {}, 2, utils::HttpSecurityPolicy::TrustedLoopback);
                if (response.status_code == 200) {
                    const auto parsed = json::parse(response.body, nullptr, false);
                    if (parsed.is_discarded()) {
                        out["memory"] = json{{"error", "invalid JSON from memory_path"}};
                    } else {
                        out["memory"] = memory_telemetry(parsed);
                    }
                } else {
                    out["memory"] = json{{"error", "memory_path returned HTTP " + std::to_string(response.status_code)}};
                }
            } catch (const std::exception& e) {
                out["memory"] = json{{"error", e.what()}};
            }
        }
    }

    if (telemetry.contains("json_path") && telemetry["json_path"].is_string()) {
        const std::string path = telemetry["json_path"].get<std::string>();
        if (!path.empty() && path[0] == '/') {
            try {
                const auto response = utils::HttpClient::get(base + path, {}, 2, utils::HttpSecurityPolicy::TrustedLoopback);
                if (response.status_code == 200) {
                    const auto parsed = json::parse(response.body, nullptr, false);
                    if (parsed.is_discarded()) {
                        out["stats"] = json{{"error", "invalid JSON from json_path"}};
                    } else {
                        out["stats"] = parsed;
                    }
                } else {
                    out["stats"] = json{{"error", "json_path returned HTTP " + std::to_string(response.status_code)}};
                }
            } catch (const std::exception& e) {
                out["stats"] = json{{"error", e.what()}};
            }
        }
    }

    return out;
}
std::string ConfiguredServer::get_additional_telemetry_url() const {
    if (get_backend_port() <= 0) return "";
    const auto& records = entry_->records();
    if (!records.contains("telemetry") || !records["telemetry"].is_object() ||
        !records["telemetry"].contains("prometheus_metrics")) return "";
    return "http://127.0.0.1:" + std::to_string(get_backend_port()) +
           records["telemetry"]["prometheus_metrics"].at("path").get<std::string>();
}
std::function<std::map<std::string, nlohmann::json>(const std::string&)> ConfiguredServer::get_additional_telemetry_parser() const {
    const auto& records = entry_->records();
    if (!records.contains("telemetry") || !records["telemetry"].is_object() ||
        !records["telemetry"].contains("prometheus_metrics")) return {};
    std::vector<std::pair<std::string, std::string>> mappings;
    for (const auto& item : records["telemetry"]["prometheus_metrics"].at("mappings")) {
        mappings.emplace_back(item.at("metric").get<std::string>(), item.at("attribute").get<std::string>());
    }
    return [mappings = std::move(mappings)](const std::string& body) {
        return runtime::parse_prometheus_metrics_text(body, mappings);
    };
}
std::vector<std::string> ConfiguredServer::supported_audio_formats() const {
    const auto* selected = media(OperationDelivery::Buffered);
    return selected ? selected->formats : std::vector<std::string>{};
}
std::vector<std::string> ConfiguredServer::supported_streaming_audio_formats() const {
    const auto* selected = media(OperationDelivery::Streaming);
    return selected ? selected->formats : std::vector<std::string>{};
}
AudioFormatMetadata ConfiguredServer::audio_format_metadata(const std::string& format) const {
    auto materialize = [&](const FormatMetadata& fm) {
        AudioFormatMetadata result{fm.content_type, fm.headers};
        if (!fm.option_headers.empty()) {
            const RecipeOptions options = get_recipe_options();
            for (const auto& [header, opt] : fm.option_headers) {
                const int value = options.int_option(opt.option).value_or(0);
                if (!opt.omit_nonpositive || value > 0) {
                    result.headers[header] = std::to_string(value);
                }
            }
        }
        return result;
    };
    for (const auto delivery : {OperationDelivery::Buffered, OperationDelivery::Streaming}) {
        const auto* selected = media(delivery);
        if (!selected) continue;
        const auto found = selected->format_metadata.find(format);
        if (found != selected->format_metadata.end()) return materialize(found->second);
    }
    if (entry_->definition) {
        for (const auto& op : entry_->definition->operations) {
            if (op.description.operation != BackendOperation::TextToSpeech &&
                op.description.operation != BackendOperation::AudioGeneration) continue;
            const auto found = op.format_metadata.find(format);
            if (found != op.format_metadata.end()) return materialize(found->second);
        }
    }
    return {};
}
void ConfiguredServer::forward_streaming_request(const std::string& endpoint, const std::string& body, httplib::DataSink& sink, bool sse, long timeout, TelemetryCallback callback) {
    if (entry_->runner_) {
        const auto session = std::atomic_load(&session_);
        if (!session) throw std::logic_error("Configured v2 session is not loaded");
        const auto mapped = entry_->runner_->map_stream(endpoint, get_model_type(), *session, body, sse, timeout, current_request_cancel_context());
        transport_.send_stream(mapped, sink, std::move(callback));
        return;
    }
    if (entry_->definition && entry_->definition->records.value("kind", "local") == "remote") {
        runtime::CloudState state{cloud_provider_, cloud_upstream_model_, cloud_registry_, cloud_loaded_};
        runtime::cloud_stream(state, endpoint, body, sink, sse, timeout, std::move(callback));
        return;
    }
    if (entry_->definition && entry_->definition->records.contains("launch")) {
        const std::string profile = entry_->definition->records["launch"].value("profile", "");
        if (profile == "flm") {
            runtime::FlmBridge bridge{*this, get_model_type(), model_name_, checkpoint_,
                [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
                [this](const std::string& p, const nlohmann::ordered_json& b, long t) { return WrappedServer::forward_ordered_request(p, b, t); },
                [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); },
                [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse_flag, long t, TelemetryCallback cb) {
                    WrappedServer::forward_streaming_request(p, b, s, sse_flag, t, std::move(cb));
                }};
            runtime::flm_stream(bridge, endpoint, body, sink, sse, timeout, std::move(callback));
            return;
        }
        if (profile == "loom") {
            runtime::loom_stream(loom_served_model_id_, endpoint, body, sink, sse, timeout, std::move(callback),
                [this](const std::string& p, const std::string& b, httplib::DataSink& s, bool sse_flag, long t, TelemetryCallback cb) {
                    WrappedServer::forward_streaming_request(p, b, s, sse_flag, t, std::move(cb));
                });
            return;
        }
    }
    for (const auto& [operation, path] : endpoints) {
        if (path != endpoint) continue;
        if (const auto* selected = program(operation, OperationDelivery::Streaming)) {
            const long effective_timeout = selected->timeout_seconds > 0 ? selected->timeout_seconds : timeout;
            if (selected->request_context_fit || selected->streaming_telemetry) {
                std::string outgoing = body;
                const auto start = std::chrono::steady_clock::now();
                try {
                    json parsed = RequestMapper().map(*selected, mapping_, json::parse(body)).body;
                    outgoing = parsed.dump();
                    if (sse) {
                        if (selected->request_context_fit) {
                            runtime::ServerBridge bridge{*this, *entry_->definition, entry_->spec, backend_manager_, server_name_,
                                get_model_name(), get_model_type(), get_recipe_options(), max_model_len_, &mesh_mutex_,
                                [this] { return is_backend_alive(); }, [this] { return get_base_url(); },
                                [this] { return get_process_id(); }, [this] { note_backend_activity(); },
                                [this] { stop_server(); },
                                [this] { return std::make_shared<BackendRequestScope>(*this, BackendRequestKind::NonStreaming); },
                                [this](const std::string& p, const json& b, long t) { return WrappedServer::forward_request(p, b, t); },
                                [this](const std::string& p, long t) { return WrappedServer::forward_get_request(p, t); },
                                [this](const std::string& p, const std::vector<utils::MultipartField>& f, long t) { return WrappedServer::forward_multipart_request(p, f, t); }};
                            parsed = runtime::fit_context_max_tokens(*selected->request_context_fit, bridge, parsed);
                        }
                        if (selected->streaming_telemetry && selected->streaming_telemetry->include_usage) {
                            json& stream_options = parsed["stream_options"];
                            if (!stream_options.is_object()) stream_options = json::object();
                            stream_options["include_usage"] = true;
                        }
                        outgoing = parsed.dump();
                    }
                } catch (...) {
                }
                if (selected->streaming_telemetry && selected->streaming_telemetry->fallback_tps) {
                    StreamingProxy::TelemetryData telemetry;
                    bool has_telemetry = false;
                    WrappedServer::forward_streaming_request(selected->path, outgoing, sink, sse, effective_timeout,
                        [&telemetry, &has_telemetry](const StreamingProxy::TelemetryData& reported) {
                            has_telemetry = true;
                            telemetry = reported;
                        });
                    if (has_telemetry) {
                        if (sse && telemetry.output_tokens > 0 && telemetry.tokens_per_second <= 0.0) {
                            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                            const double decode = elapsed - telemetry.time_to_first_token;
                            const double denom = decode > 0.0 ? decode : elapsed;
                            if (denom > 1e-6) telemetry.tokens_per_second = telemetry.output_tokens / denom;
                        }
                        if (callback) callback(telemetry);
                    }
                } else {
                    WrappedServer::forward_streaming_request(selected->path, outgoing, sink, sse, effective_timeout, std::move(callback));
                }
                return;
            }
            if (selected->identity && selected->remove.empty() && selected->set.empty() && selected->request_hooks.empty()) {
                WrappedServer::forward_streaming_request(selected->path, body, sink, sse, effective_timeout, std::move(callback));
                return;
            }
            if (!selected->request_hooks.empty()) {
                const auto parsed = json::parse(body, nullptr, false);
                const auto forwarded = parsed.is_discarded() ? body : RequestMapper().map(*selected, mapping_, parsed).body.dump();
                WrappedServer::forward_streaming_request(selected->path, forwarded, sink, sse, effective_timeout, std::move(callback));
                return;
            }
            const auto request = json::parse(body);
            transport_.send_stream(RequestMapper().map(*selected, mapping_, request, body), sink, std::move(callback));
            return;
        }
        if (entry_->compatibility == TrustedCompatibility::LegacyNonChatSse) {
            WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout, std::move(callback));
            return;
        }
    }
    if (entry_->compatibility == TrustedCompatibility::LegacyNonChatSse) {
        WrappedServer::forward_streaming_request(endpoint, body, sink, sse, timeout, std::move(callback));
        return;
    }
    throw std::invalid_argument("Streaming operation adapter is not bound");
}

}
