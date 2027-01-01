#include "lemon/backends/gufo/gufo_server.h"

#include "lemon/backend_manager.h"
#include "lemon/chat_context.h"
#include "lemon/error_types.h"
#include "lemon/parallel_requests.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/gufo/gufo.h"
#include "lemon/backends/llamacpp/llamacpp_server.h"
#include "lemon/gguf_reader.h"
#include "lemon/backends/gufo/reasoning_efforts.h"
#include "lemon/backends/gufo/slot_cache.h"
#include "lemon/gguf_shard_utils.h"
#include "lemon/model_manager.h"
#include "lemon/model_types.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"

#include <lemon/utils/aixlog.hpp>

#include <algorithm>
#include <map>
#include <stdexcept>
#include <vector>

namespace lemon {
namespace backends {

namespace {

constexpr const char* kBackend = "rocm";

// gufo serve rerank caps one query/document pair, prompt included, at 8k tokens.
constexpr int kRerankPairTokenLimit = 8192;

// Each speculative mode takes its draft through its own flag.
const std::map<std::string, std::string>& draft_flags() {
    static const std::map<std::string, std::string> kFlags = {
        {"dflash2", "--dflash-model"},
        {"mtp", "--mtp-model"},
        {"dspark", "--dspark-model"},
    };
    return kFlags;
}

class GufoOps : public BackendOps {
public:
    // gufo drafts with a target's own MTP head only for the models it was written
    // for, and other models with an MTP block in their GGUF (Flash-Next) refuse
    // --speculative mtp without --mtp-model. So the mtp label that load() acts on
    // comes from the registry, never from the GGUF.
    void populate_metadata(ModelInfo& info, const BackendOpsContext& ctx) const override {
        if (info.type == ModelType::RERANKING) {
            info.max_context_window = kRerankPairTokenLimit;
            return;
        }
        const bool declared_mtp = has_label(info.labels, "mtp");
        llamacpp::ops()->populate_metadata(info, ctx);
        if (!declared_mtp) {
            info.labels.erase(std::remove(info.labels.begin(), info.labels.end(), "mtp"),
                              info.labels.end());
        }
    }

    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        if (info.type == ModelType::RERANKING) {
            return BackendOps::resolve_checkpoint_path(info, ctx);
        }
        return llamacpp::ops()->resolve_checkpoint_path(info, ctx);
    }

    std::string find_imported_checkpoint(const std::string& import_dir) const override {
        return llamacpp::ops()->find_imported_checkpoint(import_dir);
    }

    std::string validate_registration_checkpoint(const std::string& checkpoint) const override {
        return llamacpp::ops()->validate_registration_checkpoint(checkpoint);
    }

    std::string validate_checkpoint_file(const std::string& resolved_path) const override {
        return llamacpp::ops()->validate_checkpoint_file(resolved_path);
    }

    // A host install's version.txt holds the release it came from, but the
    // expected version is the image pin that names that release. A release the
    // user pinned is expected as that tag, so it stays one.
    std::string resolve_version(const std::string& backend,
                                const std::string& file_version) const override {
        if (file_version.empty() || gufo::descriptor.container_for(backend)) {
            return file_version;
        }
        return gufo::installed_version(
            file_version, BackendUtils::get_backend_version(gufo::descriptor.recipe, backend),
            BackendUtils::get_bin_config_value(gufo::descriptor.recipe, backend));
    }
};

}  // namespace

namespace gufo {

std::string speculative_mode(const std::string& draft_architecture,
                             const std::string& target_architecture) {
    if (draft_architecture == "dflash") return "dflash2";
    if (draft_architecture == "deepseek4-dspark") return "dspark";
    // An MTP sidecar is a slice of its target, so it keeps the target's architecture.
    if (!draft_architecture.empty() && draft_architecture == target_architecture) return "mtp";
    throw std::invalid_argument("gufo runs DFlash2, MTP and DSpark drafts, not a draft with "
                                "GGUF architecture '" + draft_architecture + "'");
}

std::string release_tag(const std::string& version) {
    const auto pin = parse_container_pin(version);
    return pin ? "v" + pin->tag : version;
}

std::string installed_version(const std::string& file_version, const std::string& pin,
                              const std::string& user_pin) {
    const bool follows_pin = user_pin.empty() || user_pin == "builtin" || user_pin == "latest";
    return follows_pin && file_version == release_tag(pin) ? pin : file_version;
}

namespace {

void append_custom_args(std::vector<std::string>& argv, const std::string& gufo_args) {
    if (gufo_args.empty()) return;
    const std::string validation_error =
        utils::validate_custom_args(gufo_args, reserved_custom_arg_flags());
    if (!validation_error.empty()) {
        throw std::invalid_argument("Invalid custom gufo arguments:\n" + validation_error);
    }
    const std::vector<std::string> custom_args = utils::parse_custom_args(gufo_args);
    argv.insert(argv.end(), custom_args.begin(), custom_args.end());
}

}  // namespace

std::vector<std::string> build_server_argv(const std::string& model_name,
                                           const std::string& gguf_path,
                                           const std::string& mmproj_path,
                                           const std::string& draft_path,
                                           const std::string& speculative,
                                           int ctx_size,
                                           const std::string& host,
                                           int port,
                                           const std::string& gufo_args) {
    // gufo answers 404 to a request naming any other model, and Lemonade
    // forwards its own model name.
    std::vector<std::string> argv = {
        "serve", "llm",
        "--model", gguf_path,
        "--served-model-name", model_name,
        "--context", std::to_string(ctx_size),
        "--host", host,
        "--port", std::to_string(port),
    };
    if (!mmproj_path.empty()) {
        argv.insert(argv.end(), {"--mmproj", mmproj_path});
    }
    if (!speculative.empty()) {
        argv.insert(argv.end(), {"--speculative", speculative});
    }
    if (!draft_path.empty()) {
        argv.insert(argv.end(), {draft_flags().at(speculative), draft_path});
    }

    append_custom_args(argv, gufo_args);
    return argv;
}

std::vector<std::string> build_rerank_argv(const std::string& model_name,
                                          const std::string& model_dir,
                                          const std::string& host,
                                          int port,
                                          const std::string& gufo_args) {
    std::vector<std::string> argv = {
        "serve", "rerank",
        "--model", model_dir,
        "--served-model-name", model_name,
        "--host", host,
        "--port", std::to_string(port),
    };
    append_custom_args(argv, gufo_args);
    return argv;
}

}  // namespace gufo

InstallParams GufoServer::get_install_params(const std::string& backend,
                                             const std::string& version) {
#ifdef _WIN32
    if (backend == kBackend) {
        const std::string tag = gufo::release_tag(version);
        return {"gufo-org/gufo", "gufo-" + tag + "-windows-x86_64.zip", tag};
    }
#else
    (void)version;
#endif
    throw std::runtime_error("gufo:" + backend + " has no release download for this platform");
}

GufoServer::GufoServer(const std::string& log_level, ModelManager* model_manager,
                       BackendManager* backend_manager)
    : OpenAIProxyServer("gufo", log_level, model_manager, backend_manager) {}

GufoServer::~GufoServer() {
    unload();
}

void GufoServer::load(const std::string& model_name, const ModelInfo& model_info,
                      const RecipeOptions& options, bool do_not_upgrade) {
    (void)do_not_upgrade;  // install_backend() is a no-op once the pinned image or build is present
    chat_context_capacity_ = 0;
    LOG(INFO, "Gufo") << "Loading model: " << model_name << std::endl;

    backend_manager_->install_backend(gufo::descriptor.recipe, kBackend);

    reranker_ = model_info.type == ModelType::RERANKING;
    if (reranker_) {
        load_rerank(model_name, model_info, options);
        return;
    }

    const std::string gguf_path = model_info.resolved_path();
    if (gguf_path.empty()) {
        throw std::runtime_error("GGUF file not found for checkpoint: " + model_info.checkpoint());
    }
    const std::string mmproj_path = model_info.resolved_path("mmproj");
    const std::string draft_path = model_info.resolved_path("draft");
    std::string speculative;
    if (!draft_path.empty()) {
        GgufMetadata target_metadata;
        GgufMetadata draft_metadata;
        read_gguf_metadata(target_metadata, gguf_path);
        read_gguf_metadata(draft_metadata, draft_path);
        speculative = gufo::speculative_mode(draft_metadata.architecture,
                                             target_metadata.architecture);
    } else if (has_label(model_info.labels, "mtp")) {
        // gufo finds the MTP head in the target's own weights.
        speculative = "mtp";
    }

    const int ctx_size = options.get_option("ctx_size");
    const std::string gufo_args = options.get_option("gufo_args");
    const int parallel_requests = parallel::requested(options.get_option(parallel::kOption));
    const ContainerPolicy* container = gufo::descriptor.container_for(kBackend);
    device_type_ = DEVICE_GPU;
    port_ = choose_port();

    ServerCommand command;
    command.program = container
                          ? gufo::descriptor.binary
                          : BackendUtils::get_backend_binary_path(*gufo::spec(), kBackend);
    // A container's port is published from its own network namespace.
    command.args = gufo::build_server_argv(model_name, gguf_path, mmproj_path, draft_path,
                                           speculative, ctx_size,
                                           container ? "0.0.0.0" : "127.0.0.1", port_,
                                           gufo_args);
    // Each gufo session reserves a full --context, which is per request.
    const auto sessions =
        parallel::gufo_session_args(parallel_requests, utils::parse_custom_args(gufo_args));
    command.args.insert(command.args.end(), sessions.begin(), sessions.end());
    if (container) {
        for (const std::string& path : {gguf_path, mmproj_path, draft_path}) {
            if (!path.empty()) {
                const auto files = gguf_files(path);
                command.model_files.insert(command.model_files.end(), files.begin(), files.end());
            }
        }
    }
    command.port = port_;
    // /health answers as soon as the process is up; /ready waits for the model.
    command.ready_endpoint = "/ready";

    const ProcessOutput output{(log_level_ == "info") || is_debug(), true};
    std::unique_ptr<ServerProcess> process;
    if (container) {
        process = std::make_unique<ContainerProcess>(
            output, gufo::descriptor.recipe, kBackend, model_name, *container,
            BackendUtils::get_backend_image(gufo::descriptor.recipe, kBackend));
    } else {
        process = std::make_unique<NativeProcess>(output);
    }
    start_server(std::move(process), command);
    chat_context_capacity_ = chat_context::model_capacity(
        read_context_metadata("/v1/models"), model_name, "context_length");
    const json props = read_context_metadata("/props");
    if (parallel_requests > 0) {
        const std::string problem = parallel::gufo_props_problem(props, parallel_requests);
        if (!problem.empty()) {
            stop_server();
            // The same arguments start the same sessions on every attempt.
            throw ConfigurationException("gufo did not start " + std::to_string(parallel_requests) +
                                         " parallel requests: " + problem);
        }
    }
    parallel_report_ =
        parallel::gufo_report(props, get_launch_command(), chat_context_capacity_).to_json();
    auto levels = reasoning::from_models(read_reasoning_metadata("/v1/models"), model_name);
    if (!levels) {
        const auto& architecture = model_info.gguf.architecture;
        bool qwen38 = false;
        // Only ambiguous Qwen architectures need another header scan.
        if (gufo::needs_qwen_template(architecture)) {
            GgufMetadata parsed;
            bool matched = false;
            if (parse_gguf_metadata(parsed, gguf_path, [&](const std::string& value) {
                    matched = matched || gufo::is_qwen38_template(gguf_reader_detail::to_lower(value));
                }) && parsed.architecture == architecture) {
                qwen38 = matched;
            }
        }
        levels = gufo::fallback_efforts(architecture, qwen38);
    }
    set_reasoning_effort_levels(std::move(*levels));
    LOG(DEBUG, "Gufo") << "Model loaded on port " << get_backend_port() << std::endl;
}

void GufoServer::load_rerank(const std::string& model_name, const ModelInfo& model_info,
                             const RecipeOptions& options) {
    const std::string model_dir = model_info.resolved_path();
    if (model_dir.empty()) {
        throw std::runtime_error("Reranking model directory not found for checkpoint: " +
                                 model_info.checkpoint());
    }
    const std::string gufo_args = options.get_option("gufo_args");
    const ContainerPolicy* container = gufo::descriptor.container_for(kBackend);
    device_type_ = DEVICE_GPU;
    port_ = choose_port();

    ServerCommand command;
    command.program = container
                          ? gufo::descriptor.binary
                          : BackendUtils::get_backend_binary_path(*gufo::spec(), kBackend);
    command.args = gufo::build_rerank_argv(model_name, model_dir,
                                          container ? "0.0.0.0" : "127.0.0.1", port_,
                                          gufo_args);
    if (container) {
        command.model_files = {model_dir};
    }
    command.port = port_;
    command.ready_endpoint = "/ready";

    const ProcessOutput output{(log_level_ == "info") || is_debug(), true};
    std::unique_ptr<ServerProcess> process;
    if (container) {
        process = std::make_unique<ContainerProcess>(
            output, gufo::descriptor.recipe, kBackend, model_name, *container,
            BackendUtils::get_backend_image(gufo::descriptor.recipe, kBackend));
    } else {
        process = std::make_unique<NativeProcess>(output);
    }
    start_server(std::move(process), command);
    LOG(DEBUG, "Gufo") << "Reranker loaded on port " << get_backend_port() << std::endl;
}

void GufoServer::unload() {
    stop_server();
}

json GufoServer::reranking(const json& request) {
    if (!reranker_) {
        return ErrorResponse::from_exception(UnsupportedOperationException(
            "Reranking", "gufo model '" + get_model_name() + "', which is not a reranker"));
    }
    return forward_request("/v1/rerank", with_served_model_name(request));
}

json GufoServer::get_slots() {
    if (reranker_) {
        return ErrorResponse::from_exception(
            UnsupportedOperationException("Slots", "gufo reranking"));
    }
    auto slots = forward_get_request("/slots");
    if (slots.contains("error")) return slots;
    if (!slots.is_array()) {
        return ErrorResponse::from_exception(BackendException("gufo", "Invalid /slots response"));
    }
    gufo::add_cache_token_counts(slots);
    return slots;
}

json GufoServer::slots_action(int, const std::string&, const json&) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Slot actions", "gufo"));
}

namespace gufo {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<GufoServer>(ctx);
}

const BackendSpec* spec() {
    return make_spec<GufoServer>(descriptor);
}

const BackendOps* ops() {
    return single_ops<GufoOps>();
}

}  // namespace gufo
}  // namespace backends
}  // namespace lemon
