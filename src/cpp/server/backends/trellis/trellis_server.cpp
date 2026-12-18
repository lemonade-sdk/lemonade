#include "lemon/backends/trellis/trellis_server.h"
#include "lemon/backends/trellis/trellis.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backend_manager.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/image_sniff.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include <lemon/utils/aixlog.hpp>
#include <curl/curl.h>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lemon {
namespace backends {

InstallParams TrellisServer::get_install_params(const std::string& backend, const std::string& version) {
    (void)version;
    InstallParams params;
    params.repo = "pwilkin/trellis.cpp";
    const std::string variant = (backend.rfind("rocm", 0) == 0) ? "rocm" : backend;
#ifdef _WIN32
    params.filename = "trellis-" + variant + "-windows-x64.zip";
#else
    params.filename = "trellis-" + variant + "-linux-x64.tar.gz";
#endif
    return params;
}

TrellisServer::TrellisServer(const std::string& log_level,
                             ModelManager* model_manager,
                             BackendManager* backend_manager)
    : WrappedServer("trellis-server", log_level, model_manager, backend_manager) {}

std::string TrellisServer::resolve_binary_path(const std::string& backend) {
    const BackendSpec* spec = trellis::spec();
    std::string external = BackendUtils::find_external_backend_binary(spec->recipe, backend);
    if (!external.empty() && std::filesystem::exists(external)) {
        return external;
    }
    backend_manager_->install_backend(spec->recipe, backend);
    return BackendUtils::get_backend_binary_path(*spec, backend);
}

void TrellisServer::load(const std::string& model_name,
                         const ModelInfo& model_info,
                         const RecipeOptions& options,
                         bool /*do_not_upgrade*/) {
    LOG(INFO, "trellis-server") << "Loading model: " << model_name << std::endl;

    const std::string model_path = model_info.resolved_path();
    if (model_path.empty() || !std::filesystem::exists(model_path)) {
        throw std::runtime_error("Model path not found for checkpoint: " + model_info.checkpoint());
    }

    // Validate before resolve_binary_path(), which can download a backend archive.
    const std::string trellis_args = options.get_option("trellis_args");
    if (!trellis_args.empty()) {
        const std::set<std::string> reserved_flags = {"-m", "--models", "--host", "--port", "--res"};
        const std::string validation_error =
            utils::validate_custom_args(trellis_args, reserved_flags);
        if (!validation_error.empty()) {
            throw std::invalid_argument(
                "Invalid custom trellis-server arguments:\n" + validation_error);
        }
    }

    std::string backend = options.get_option("trellis_backend");
    if (backend.empty()) {
        auto supported = SystemInfo::get_supported_backends("trellis");
        if (supported.backends.empty()) {
            throw UnsupportedOperationException(
                "TRELLIS 3D generation", "this system: no supported GPU backend (Vulkan, ROCm, or CUDA) detected");
        }
        backend = supported.backends[0];
    }
    RuntimeConfig::validate_backend_choice("trellis", backend);
    const bool is_cuda = backend.rfind("cuda", 0) == 0;
    const std::string exe_path = resolve_binary_path(backend);

    port_ = choose_port();
    if (port_ == 0) {
        throw std::runtime_error("Failed to find an available port");
    }

    std::vector<std::string> args = {
        "--models", model_path,
        "--host", "127.0.0.1",
        "--port", std::to_string(port_),
        "--res", "512",
    };

    if (!trellis_args.empty()) {
        LOG(DEBUG, "trellis-server") << "Adding custom arguments: " << trellis_args << std::endl;
        const std::vector<std::string> custom_args_vec = utils::parse_custom_args(trellis_args);
        args.insert(args.end(), custom_args_vec.begin(), custom_args_vec.end());
    }

    std::vector<std::pair<std::string, std::string>> env_vars;
    const std::string exe_dir = std::filesystem::path(exe_path).parent_path().string();
    auto prepend_loader_path = [&env_vars, &exe_dir](const std::string& extra_dirs) {
#ifdef _WIN32
        std::string path = extra_dirs.empty() ? exe_dir : (extra_dirs + ";" + exe_dir);
        if (const char* p = std::getenv("PATH")) path += std::string(";") + p;
        env_vars.push_back({"PATH", path});
#else
        std::string ld = extra_dirs.empty() ? exe_dir : (extra_dirs + ":" + exe_dir);
        if (const char* p = std::getenv("LD_LIBRARY_PATH")) ld += std::string(":") + p;
        env_vars.push_back({"LD_LIBRARY_PATH", ld});
#endif
    };
    if (backend == "rocm") {
        const std::string arch = SystemInfo::get_rocm_arch();
        std::string dirs;
        if (!arch.empty()) {
            dirs = BackendUtils::join_runtime_dirs(
                BackendUtils::get_therock_lib_paths(arch));
        }
        prepend_loader_path(dirs);
    } else if (is_cuda) {
        prepend_loader_path("");
    }

    LOG(INFO, "trellis-server") << "Starting " << exe_path << " on port " << port_ << std::endl;

    ServerCommand command;
    command.program = exe_path;
    command.args = std::move(args);
    command.env = std::move(env_vars);
    command.port = port_;
    start_server(std::make_unique<NativeProcess>(ProcessOutput{is_debug(), true}), command);
}

void TrellisServer::model_3d_generations(const json& request, httplib::DataSink& sink) {
    if (!request.contains("image") || !request["image"].is_string()) {
        return;  // handler already validated; nothing to stream
    }
    std::string b64 = request["image"].get<std::string>();
    auto comma = b64.find(',');
    if (b64.rfind("data:", 0) == 0 && comma != std::string::npos) {
        b64 = b64.substr(comma + 1);
    }
    std::string image = utils::JsonUtils::base64_decode(b64);

    const auto sniffed = utils::sniff_image(image);
    if (!sniffed.ok()) {
        const std::string payload = json{{"error", {
            {"message", "unsupported image format: expected PNG, JPEG, BMP, or GIF"},
            {"type", "invalid_request_error"},
            {"status_code", 400}}}}.dump();
        sink.write(payload.data(), payload.size());
        return;
    }

    std::vector<utils::MultipartField> fields;
    fields.push_back({"image", image, "input." + sniffed.extension, sniffed.mime});
    if (request.contains("seed")) {
        fields.push_back({"seed", std::to_string(request["seed"].get<int>()), "", ""});
    }
    if (request.contains("resolution")) {
        std::string res = request["resolution"].is_string()
                              ? request["resolution"].get<std::string>()
                              : std::to_string(request["resolution"].get<int>());
        fields.push_back({"resolution", res, "", ""});
    }
    if (request.contains("bg_removal") && request["bg_removal"].is_string()) {
        fields.push_back({"bg_removal", request["bg_removal"].get<std::string>(), "", ""});
    }
    if (request.contains("uv") && request["uv"].is_string()) {
        fields.push_back({"uv", request["uv"].get<std::string>(), "", ""});
    }

    auto fail = [&sink](const std::string& message) {
        const std::string payload =
            json{{"error", {{"message", message}, {"type", "backend_error"}}}}.dump();
        sink.write(payload.data(), payload.size());
    };
    try {
        // Preserve both the server request cancellation and the
        // client disconnect cancellation introduced by this PR.
        auto resp = utils::HttpClient::post_multipart(
            get_base_url() + "/generate",
            fields,
            utils::HttpClient::kNoTimeout,
            utils::HttpSecurityPolicy::TrustedLoopback,
            utils::RequestCancelToken{nullptr,
                [parent = current_request_cancel_context(), &sink]() {
                    return parent.cancelled() ||
                           (sink.is_writable && !sink.is_writable());
                }});
        if (resp.status_code < 200 || resp.status_code >= 300) {
            LOG(ERROR, "trellis-server") << "generation failed (HTTP " << resp.status_code
                                         << "): " << resp.body << std::endl;
            fail("generation failed (HTTP " + std::to_string(resp.status_code) + ")");
            return;
        }
        sink.write(resp.body.data(), resp.body.size());
    } catch (const utils::HttpClientCancellationException& e) {
        LOG(WARNING, "trellis-server") << "3D generation cancelled: " << e.what() << std::endl;
        fail(e.what());
    } catch (const utils::HttpClientException& e) {
        const int code = e.curl_code();
        const bool disconnected = code == CURLE_COULDNT_CONNECT ||
                                  code == CURLE_GOT_NOTHING ||
                                  code == CURLE_SEND_ERROR ||
                                  code == CURLE_RECV_ERROR ||
                                  code == CURLE_PARTIAL_FILE;
        if (disconnected || !is_backend_alive()) {
            LOG(WARNING, "trellis-server") << "3D backend connection lost: " << e.what()
                                           << "; requesting reload" << std::endl;
            if (!was_watchdog_triggered()) {
                request_backend_reset_from_watchdog(
                    "TRELLIS 3D backend connection lost: " + std::string(e.what()));
            }
            throw BackendStreamRetryableReset(get_watchdog_reset_reason());
        }
        LOG(ERROR, "trellis-server") << "model_3d_generations failed: " << e.what() << std::endl;
        fail(e.what());
    } catch (const std::exception& e) {
        LOG(ERROR, "trellis-server") << "model_3d_generations failed: " << e.what() << std::endl;
        fail(e.what());
    }
}

}  // namespace backends

namespace backends {

namespace {
class TrellisOps : public BackendOps {
public:
    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        (void)info;
        std::filesystem::path root = lemon::utils::path_from_utf8(ctx.model_cache_path);
        std::filesystem::path snap = hf_cache::active_snapshot_path(root);
        if (!snap.empty() && hf_cache::exists(snap)) {
            return lemon::utils::path_to_utf8(snap);
        }
        return ctx.model_cache_path;
    }
};
}  // namespace

namespace trellis {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<TrellisServer>(ctx);
}

const BackendSpec* spec() { return make_spec<TrellisServer>(descriptor); }
const BackendOps* ops() { return single_ops<TrellisOps>(); }

}  // namespace trellis
}  // namespace backends
}  // namespace lemon
