#include "lemon/backends/thenoise/thenoise_server.h"
#include "lemon/backends/thenoise/thenoise.h"
#include "lemon/backends/thenoise/thenoise_bundle.h"
#include "lemon/backends/thenoise/thenoise_env.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backend_manager.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/process_manager.h"
#include "lemon/error_types.h"
#include "lemon/model_types.h"
#include "lemon/system_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <utility>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace backends {

namespace {

#ifdef _WIN32
bool create_private_job_directory(const fs::path& dir) {
    const auto fail = [&](DWORD code) {
        return fs::filesystem_error("Could not create a private TheNoise job cache", dir,
                                    std::error_code(static_cast<int>(code), std::system_category()));
    };
    // CreateDirectoryW ignores security attributes on filesystems without ACLs.
    std::wstring volume(32768, L'\0');
    DWORD flags = 0;
    if (!GetVolumePathNameW(fs::absolute(dir.parent_path()).c_str(), volume.data(),
                            static_cast<DWORD>(volume.size())) ||
        !GetVolumeInformationW(volume.c_str(), nullptr, 0, nullptr, nullptr, &flags, nullptr, 0)) {
        throw fail(GetLastError());
    }
    if (!(flags & FILE_PERSISTENT_ACLS)) throw fail(ERROR_NOT_SUPPORTED);

    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) throw fail(GetLastError());
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size = 0;
    const BOOL got_user = GetTokenInformation(token, TokenUser, user, sizeof(user), &size);
    const DWORD token_error = got_user ? ERROR_SUCCESS : GetLastError();
    CloseHandle(token);
    if (!got_user) throw fail(token_error);

    // Grant the actual service/user SID access, not an inherited parent ACL.
    // Child job files and directories inherit the same restriction.
    alignas(ACL) BYTE acl_storage[sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) +
                                  SECURITY_MAX_SID_SIZE]{};
    auto acl = reinterpret_cast<PACL>(acl_storage);
    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeAcl(acl, sizeof(acl_storage), ACL_REVISION) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE,
                               FILE_ALL_ACCESS, reinterpret_cast<TOKEN_USER*>(user)->User.Sid) ||
        !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        throw fail(GetLastError());
    }
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
    if (CreateDirectoryW(dir.c_str(), &attributes)) return true;
    const DWORD code = GetLastError();
    if (code == ERROR_ALREADY_EXISTS) return false;
    throw fail(code);
}
#endif

// TheNoise cleans all managed job artifacts in its cache on shutdown.
// Give each subprocess its own directory, owned by that process wrapper.
class TheNoiseProcess final : public NativeProcess {
public:
    TheNoiseProcess(ProcessOutput output, fs::path env_dir)
        : NativeProcess(output), env_dir_(std::move(env_dir)) {
        const auto root = path_from_utf8(get_cache_dir()) / "thenoise-jobs";
        try {
            fs::create_directories(root);
            std::random_device random;
            for (int attempt = 0; attempt < 16; ++attempt) {
                auto dir = root / (std::to_string(random()) + "-" + std::to_string(random()));
#ifdef _WIN32
                if (create_private_job_directory(dir)) {
#else
                if (fs::create_directory(dir)) {
                    // No generated artifact is written before these permissions
                    // are set. Fail closed if restricting access fails.
                    std::error_code ec;
                    fs::permissions(dir, fs::perms::owner_all, ec);
                    if (ec) {
                        std::error_code cleanup_ec;
                        fs::remove(dir, cleanup_ec);
                        throw fs::filesystem_error("Could not restrict TheNoise job cache", dir, ec);
                    }
#endif
                    cache_dir_ = std::move(dir);
                    return;
                }
            }
            throw std::runtime_error("Could not create a private TheNoise job cache");
        } catch (const std::runtime_error& e) {
            throw ConfigurationException("TheNoise job cache '" + path_to_utf8(root) + "': " + e.what());
        }
    }

    ~TheNoiseProcess() override {
        // Also covers exceptions during launch, before WrappedServer owns us.
        stop();
        std::error_code ec;
        fs::remove_all(cache_dir_, ec);
        if (ec) {
            LOG(WARNING, "TheNoise") << "Could not remove job cache: " << ec.message() << std::endl;
        }
    }

    std::string start(const ServerCommand& command) override {
        if (!env_dir_.empty()) in_use_ = python_env::hold_env(thenoise::naming(), env_dir_);
        return NativeProcess::start(command);
    }

    std::string cache_dir() const { return path_to_utf8(cache_dir_); }

private:
    fs::path env_dir_;
    std::unique_ptr<python_env::FileLock> in_use_;
    fs::path cache_dir_;
};

int generate_random_seed() {
    return static_cast<int>(std::random_device{}() & 0x7fffffffU);
}

// Split a comma-separated list ("style:0.8,sub/detail:0.5") into an array of
// trimmed entries. Empty input yields an empty array.
json split_comma_list(const std::string& specs) {
    json result = json::array();
    std::istringstream ss(specs);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const size_t start = item.find_first_not_of(" \t");
        const size_t end = item.find_last_not_of(" \t");
        if (start == std::string::npos) continue;
        result.push_back(item.substr(start, end - start + 1));
    }
    return result;
}

std::string resolve_thenoise_backend(const std::string& requested) {
    if (!requested.empty() && requested != "auto") return requested;
    const auto supported = SystemInfo::get_supported_backends("thenoise");
    if (supported.backends.empty()) {
        throw std::runtime_error("No supported TheNoise GPU backend: " + supported.not_supported_error);
    }
    return supported.backends.front();
}

// How to run the thenoise CLI of an installed backend.
struct Runtime {
    std::string program;
    std::vector<std::string> args;  // ahead of the CLI arguments
    python_env::EnvVars env;
    fs::path env_dir;  // empty for a release bundle or the user's own build
};

Runtime installed_runtime(const std::string& backend) {
    if (thenoise::runs_env(backend)) {
        const auto env = python_env::usable_env(thenoise::host_env());
        if (!env) throw std::runtime_error("thenoise:" + backend + " is not installed");
        return {path_to_utf8(python_env::env_python(env->dir)), {"-I", "-m", "thenoise"},
                thenoise::runtime_env(env->dir), env->dir};
    }
    const std::string launcher = BackendUtils::get_backend_binary_path(*thenoise::spec(), backend);
#ifdef _WIN32
    const thenoise_bundle::Launch launch = thenoise_bundle::make_launch(
        launcher, get_environment_variable_utf8("PATH"), backend);
    return {launch.executable, launch.args, launch.env_vars, {}};
#else
    return {launcher, {}, {}, {}};
#endif
}

}  // namespace

InstallParams TheNoiseServer::get_install_params(const std::string& backend, const std::string& version) {
    InstallParams params;
    params.repo = "lemonade-sdk/thenoise";
    if (backend == "cuda") {
#if defined(__linux__) && defined(__x86_64__)
        params.filename = version + "-cuda-x64.tar.gz";
#elif defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64))
        params.filename = version + "-cuda-win-x64.zip";
#else
        throw std::runtime_error("TheNoise CUDA is supported on Linux and Windows x86_64 only");
#endif
        return params;
    }
    if (backend != "rocm") {
        throw std::runtime_error("TheNoise backend '" + backend + "' is not supported. Supported: rocm, cuda");
    }

    if (thenoise::installs_env(backend)) {
        return python_env::wheel_install_params(thenoise::host_env(), "thenoise");
    }
    params.filename = version + "-" + SystemInfo::rocm_asset_family(SystemInfo::get_rocm_arch()) +
                      "-win-x64.zip";
    return params;
}

bool TheNoiseServer::install(const std::string& backend, bool force,
                             DownloadProgressCallback progress_cb) {
    if (!thenoise::installs_env(backend)) return false;
    if (thenoise::runs_env(backend)) {
        thenoise::install_env(force, std::move(progress_cb));
    } else {
        python_env::InstallProgress(std::move(progress_cb), 1, 0).complete("thenoise:" + backend);
    }
    return true;
}

bool TheNoiseServer::uninstall(const std::string& backend) {
    if (!thenoise::installs_env(backend)) return false;
    python_env::remove_store(thenoise::env_layout());
    return true;
}

TheNoiseServer::TheNoiseServer(const std::string& log_level, ModelManager* model_manager, BackendManager* backend_manager)
    : WrappedServer("thenoise-server", log_level, model_manager, backend_manager) {
    LOG(DEBUG, "TheNoise") << "Created with log_level=" << log_level << std::endl;
}

void TheNoiseServer::load(const std::string& model_name,
                          const ModelInfo& model_info,
                          const RecipeOptions& options,
                          bool /* do_not_upgrade */) {
    LOG(INFO, "TheNoise") << "Loading model: " << model_name << std::endl;
    LOG(DEBUG, "TheNoise") << "Per-model settings: " << options.to_log_string() << std::endl;

    const std::string backend = resolve_thenoise_backend(options.get_option("thenoise_backend"));

    RuntimeConfig::validate_backend_choice("thenoise", backend);
    const std::string selected_device = options.get_option("thenoise_device");
    const std::string custom_args = options.string_option("thenoise_args").value_or("");
    const std::string args_error = utils::validate_custom_args(
        custom_args, thenoise::reserved_custom_arg_flags(), /*abbreviations*/ true);
    if (!args_error.empty()) {
        throw std::invalid_argument("Invalid custom thenoise arguments:\n" + args_error);
    }

    device_type_ = DEVICE_GPU;

    backend_manager_->install_backend(thenoise::spec()->recipe, backend);

    const auto model_type = get_model_type_from_labels(model_info.labels);
    const bool is_mesh = model_type == ModelType::MESH;
    std::string dit_path = model_info.resolved_path("main");
    std::string vae_path = model_info.resolved_path("vae");
    std::string text_encoder_path = model_info.resolved_path("text_encoder");

    if (dit_path.empty()) {
        throw std::runtime_error("Model file not found for DiT checkpoint: " + model_info.checkpoint("main"));
    }
    if (!fs::exists(fs::path(dit_path))) {
        throw std::runtime_error("DiT model file does not exist: " + dit_path);
    }
    // Video and mesh adapters may pack components into the main checkpoint.
    // Never ignore a declared missing component; image models still need both.
    const bool vae_required = (!is_mesh && model_type != ModelType::VIDEO) ||
                              !model_info.checkpoint("vae").empty();
    if ((vae_required || !vae_path.empty()) &&
        (vae_path.empty() || !fs::exists(path_from_utf8(vae_path)))) {
        throw std::runtime_error("VAE model file not found: " + vae_path);
    }
    const bool text_encoder_required = !is_mesh || !model_info.checkpoint("text_encoder").empty();
    if ((text_encoder_required || !text_encoder_path.empty()) &&
        (text_encoder_path.empty() || !fs::exists(path_from_utf8(text_encoder_path)))) {
        throw std::runtime_error("Text encoder model file not found: " + text_encoder_path);
    }

    LOG(DEBUG, "TheNoise") << "Using DiT: " << dit_path << std::endl;
    if (!vae_path.empty()) {
        LOG(DEBUG, "TheNoise") << "Using VAE: " << vae_path << std::endl;
    }
    if (!text_encoder_path.empty()) {
        LOG(DEBUG, "TheNoise") << "Using text encoder: " << text_encoder_path << std::endl;
    }

    Runtime runtime = installed_runtime(backend);

    port_ = choose_port();
    if (port_ == 0) {
        throw std::runtime_error("Failed to find an available port");
    }

    LOG(INFO, "TheNoise") << "Starting server on port " << port_ << " (backend: " << backend << ")" << std::endl;

    std::vector<std::string> args = runtime.args;
    args.insert(args.end(), {"serve", "--dit", dit_path});
    if (!text_encoder_path.empty()) {
        args.insert(args.end(), {"--text-encoder", text_encoder_path});
    }
    args.insert(args.end(), {"--host", "127.0.0.1", "--port", std::to_string(port_)});
    if (!vae_path.empty()) args.insert(args.end(), {"--vae", vae_path});

    // Optional components are named by role in the catalog. TheNoise decides
    // which ones its adapter needs (e.g. LTX 2.5 packs the text projections
    // into its text encoder). Do not infer components from checkpoint names.
    const std::pair<const char*, const char*> video_components[] = {
        {"dit_low", "--dit-low"},
        {"audio_vae", "--audio-vae"},
        {"spatial_upscaler", "--spatial-upscaler"},
        {"text_projection", "--text-projection"},
    };
    for (const auto& [role, flag] : video_components) {
        if (model_info.checkpoint(role).empty()) continue;
        const auto path = model_info.resolved_path(role);
        if (path.empty() || !fs::is_regular_file(path_from_utf8(path))) {
            throw std::runtime_error(std::string("TheNoise checkpoint '") + role +
                                     "' not found: " + model_info.checkpoint(role));
        }
        args.insert(args.end(), {flag, path});
    }

    // lora_dir / upscaler_dir are server-wide config (config.json
    // "thenoise" section) and are not overridable per model.
    std::string lora_dir;
    std::string upscaler_dir;
    if (auto* cfg = RuntimeConfig::global()) {
        lora_dir = cfg->backend_string("thenoise", "lora_dir");
        upscaler_dir = cfg->backend_string("thenoise", "upscaler_dir");
    }
    if (!lora_dir.empty()) {
        args.push_back("--lora-dir");
        args.push_back(lora_dir);
    }
    if (!upscaler_dir.empty()) {
        args.push_back("--upscaler-dir");
        args.push_back(upscaler_dir);
    }

    auto process = std::make_unique<TheNoiseProcess>(ProcessOutput{is_debug(), false},
                                                     runtime.env_dir);
    args.insert(args.end(), {"--cache-dir", process->cache_dir()});

    if (!custom_args.empty()) {
        LOG(DEBUG, "TheNoise") << "Adding custom arguments: " << custom_args << std::endl;
        const std::vector<std::string> tokens = utils::parse_custom_args(custom_args);
        args.insert(args.end(), tokens.begin(), tokens.end());
    }

    LOG(DEBUG, "TheNoise") << "Launching " << runtime.program << std::endl;
    BackendUtils::apply_accelerator_device_env_vars(runtime.env, "TheNoise", backend, selected_device);

    ServerCommand command;
    command.program = runtime.program;
    command.args = std::move(args);
    command.env = std::move(runtime.env);
    command.port = port_;
    // thenoise compiles the DiT with torch.compile on first load, which can take
    // several minutes; give it a generous startup window.
    start_server(std::move(process), command, 1800);
}

// ICompletionServer implementation - not supported for image generation
json TheNoiseServer::chat_completion(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Chat completion", "thenoise (image generation model)")
    );
}

json TheNoiseServer::completion(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Text completion", "thenoise (image generation model)")
    );
}

json TheNoiseServer::responses(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Responses", "thenoise (image generation model)")
    );
}

json TheNoiseServer::build_request(const std::string& kind, const json& request) const {
    json body;
    const auto supplied = [&](const char* key) {
        return request.contains(key) && !request[key].is_null();
    };

    if (supplied("prompt")) body["prompt"] = request["prompt"];
    if (supplied("negative_prompt")) {
        body["negative_prompt"] = request["negative_prompt"];
    } else if (auto stored = recipe_options_.string_option("negative_prompt"); stored && !stored->empty()) {
        body["negative_prompt"] = *stored;
    }

    // A size string ("1024x768") wins over per-edge values, which win over the
    // stored recipe.
    if (supplied("size") && request["size"].is_string()) {
        const auto size = request["size"].get<std::string>();
        const auto x = size.find('x');
        if (x != std::string::npos) {
            try {
                body["width"] = std::stoi(size.substr(0, x));
                body["height"] = std::stoi(size.substr(x + 1));
            } catch (...) {
                body.erase("width");
                body.erase("height");
            }
        }
    } else {
        if (supplied("width") && request["width"].is_number_integer()) {
            body["width"] = request["width"];
        } else if (auto w = recipe_options_.stored_int_option("width"); w && *w > 0) {
            body["width"] = *w;
        }
        if (supplied("height") && request["height"].is_number_integer()) {
            body["height"] = request["height"];
        } else if (auto h = recipe_options_.stored_int_option("height"); h && *h > 0) {
            body["height"] = *h;
        }
    }

    if (supplied("steps") && request["steps"].is_number_integer()) {
        body["steps"] = request["steps"];
    } else if (auto steps = recipe_options_.stored_int_option("steps"); steps && *steps > 0) {
        body["steps"] = *steps;
    }

    if (supplied("cfg_scale") && request["cfg_scale"].is_number()) {
        body["guidance_scale"] = request["cfg_scale"];
    } else if (auto cfg = recipe_options_.stored_number_option("cfg_scale"); cfg && *cfg >= 0.0) {
        body["guidance_scale"] = *cfg;
    }

    // Any negative seed requests random noise. Draw a concrete seed locally so
    // the forwarded request, its log line and the backend's job record all name
    // the seed that actually ran. The JSON "integer" schema accepts integral
    // floats, so normalize them; a float outside the int contract is forwarded
    // for the native schema to refuse, never dropped here. Branch on the number
    // kind: nlohmann's mixed signed/unsigned comparison wraps past INT64_MAX.
    if (supplied("seed") && request["seed"].is_number()) {
        const json& seed = request["seed"];
        if (seed.is_number_float()) {
            const double value = seed.get<double>();
            if (value < 0.0) {
                body["seed"] = json(generate_random_seed());
            } else if (std::floor(value) == value && value < 9223372036854775808.0) {
                body["seed"] = json(static_cast<int64_t>(value));
            } else {
                body["seed"] = seed;
            }
        } else if (!seed.is_number_unsigned() && seed.get<int64_t>() < 0) {
            body["seed"] = json(generate_random_seed());
        } else {
            body["seed"] = seed;
        }
    }

    // Video names its solver sampling_method, TheNoise names it sampler; both
    // spellings arrive here.
    if (supplied("sampler") && request["sampler"].is_string() &&
        !request["sampler"].get_ref<const std::string&>().empty()) {
        body["sampler"] = request["sampler"];
    } else if (supplied("sampling_method") && request["sampling_method"].is_string() &&
               !request["sampling_method"].get_ref<const std::string&>().empty()) {
        body["sampler"] = request["sampling_method"];
    } else if (auto sampler = recipe_options_.string_option("sampler"); sampler && !sampler->empty()) {
        body["sampler"] = *sampler;
    }

    if (supplied("flow_shift") && request["flow_shift"].is_number()) {
        body["flow_shift"] = request["flow_shift"];
    } else if (auto shift = recipe_options_.stored_number_option("flow_shift"); shift && *shift != 0.0) {
        // A stored 0 means "the model's own ladder".
        body["flow_shift"] = *shift;
    }

    if (kind == "video") {
        if (supplied("fps") && request["fps"].is_number_integer()) {
            body["fps"] = request["fps"];
        } else if (auto fps = recipe_options_.stored_int_option("fps"); fps && *fps > 0) {
            body["fps"] = *fps;
        }
        // Explicit frame count > explicit duration (a native field) > stored count.
        if (supplied("video_frames") && request["video_frames"].is_number_integer()) {
            body["frames"] = request["video_frames"];
        } else if (!supplied("duration")) {
            if (auto frames = recipe_options_.stored_int_option("video_frames"); frames && *frames > 0) {
                body["frames"] = *frames;
            }
        }
    }

    if (kind == "mesh") {
        if (supplied("octree_resolution") && request["octree_resolution"].is_number_integer()) {
            body["octree_resolution"] = request["octree_resolution"];
        } else if (auto octree = recipe_options_.stored_int_option("octree_resolution"); octree && *octree != 0) {
            body["octree_resolution"] = *octree;
        }
        if (supplied("triangles") && request["triangles"].is_number()) {
            body["triangles"] = request["triangles"];
        } else if (auto triangles = recipe_options_.stored_number_option("triangles"); triangles) {
            body["triangles"] = *triangles;
        }
    }

    if (kind == "text2image" || kind == "edit") {
        if (supplied("qwen_vae_enhance") && request["qwen_vae_enhance"].is_boolean()) {
            body["qwen_vae_enhance"] = request["qwen_vae_enhance"];
        } else if (recipe_options_.bool_option("qwen_vae_enhance").value_or(false)) {
            body["qwen_vae_enhance"] = true;
        }
        for (const char* key : {"film_grain", "sharpening"}) {
            if (supplied(key) && request[key].is_number()) {
                body[key] = request[key];
            } else if (auto stored = recipe_options_.number_option(key); stored && *stored > 0.0) {
                body[key] = *stored;
            }
        }
    }

    if (supplied("upscale")) body["upscale"] = request["upscale"];

    // A request may pass an array or an "a:0.8,b" string; the recipe stores a string.
    if (supplied("lora_specs")) {
        body["lora_specs"] = request["lora_specs"].is_string()
            ? split_comma_list(request["lora_specs"].get<std::string>())
            : request["lora_specs"];
    } else if (auto specs = recipe_options_.string_option("lora_specs"); specs && !specs->empty()) {
        body["lora_specs"] = split_comma_list(*specs);
    }

    // The recipe string is comma-separated; "none" requests the empty list,
    // which computes everything exactly. Omission or an empty string takes the
    // model's default set. A request may also pass an array directly, where
    // [] likewise disables every optimization.
    const auto optimization_list = [](const std::string& value) {
        return value == "none" ? json::array() : split_comma_list(value);
    };
    if (supplied("optimizations")) {
        if (request["optimizations"].is_string()) {
            if (!request["optimizations"].get_ref<const std::string&>().empty()) {
                body["optimizations"] = optimization_list(request["optimizations"].get<std::string>());
            }
        } else {
            body["optimizations"] = request["optimizations"];
        }
    } else if (auto stored = recipe_options_.string_option("optimizations"); stored && !stored->empty()) {
        body["optimizations"] = optimization_list(*stored);
    }

    // Pass through every parameter this adapter does not map so native knobs
    // reach the backend untouched. Skip keys mapped above under a Lemonade or
    // native name, recipe-only keys whose raw form means nothing to this
    // medium, Lemonade routing and job bookkeeping, and per-medium fields the
    // handler owns.
    std::set<std::string> handled{
        "prompt", "negative_prompt", "width", "height", "size",
        "steps", "cfg_scale", "seed", "sampler",
        "sampling_method", "flow_shift", "lora_specs", "optimizations", "upscale",
        "model", "ctx_size", "n",
    };
    for (const auto& opt : thenoise::descriptor.options) {
        handled.insert(opt.name);
    }
    if (kind == "text2image" || kind == "edit") {
        handled.insert({"image", "image_files", "image_data", "image_filename", "image_content_type"});
    }
    if (kind == "video") {
        handled.insert({"references", "control_video", "reference_media", "conditioning_strength",
                        "output_format", "clip_file"});
    }
    if (kind == "mesh") {
        handled.insert({"image", "output_format", "response_format", "resolution", "bg_removal", "uv"});
    }
    for (auto& [key, value] : request.items()) {
        if (handled.count(key) || value.is_null()) continue;
        body[key] = value;
    }

    return body;
}

json TheNoiseServer::image_generations(const json& request) {
    if (get_model_type() == ModelType::MESH) {
        return ErrorResponse::from_exception(
            InvalidRequestException("The loaded TheNoise model is a mesh model, not an image model"));
    }
    int n = request.value("n", 1);
    if (n < 1) n = 1;

    json data = json::array();
    for (int i = 0; i < n; ++i) {
        json body = build_request("text2image", request);
        LOG(DEBUG, "TheNoise") << "Forwarding request to thenoise: " << body.dump(2) << std::endl;

        json resp = image_job("text2image", std::move(body));
        if (resp.contains("error")) return resp;

        data.push_back(resp);
    }

    return {{"created", static_cast<long long>(std::time(nullptr))}, {"data", data}};
}

json TheNoiseServer::image_edits(const json& request) {
    if (get_model_type() == ModelType::MESH) {
        return ErrorResponse::from_exception(
            InvalidRequestException("The loaded TheNoise model is a mesh model, not an image model"));
    }
    int n = request.value("n", 1);
    if (n < 1) n = 1;

    json data = json::array();
    for (int i = 0; i < n; ++i) {
        json body = build_request("edit", request);
        if (request.contains("image_files") && request["image_files"].is_array()
            && !request["image_files"].empty()) {
            json references = json::array();
            for (const auto& image : request["image_files"]) {
                references.push_back(image.at("data"));
            }
            // TheNoise accepts a single base64 string or an array of strings.
            body["image"] = references.size() == 1 ? references[0] : references;
        } else if (request.contains("image_data") && !request["image_data"].is_null()) {
            body["image"] = request["image_data"];
        } else if (request.contains("image") && !request["image"].is_null()) {
            // The native representation (a base64 string or an array of them),
            // for JSON callers that did not go through the multipart upload
            // fields. TheNoise refuses any representation it cannot decode.
            body["image"] = request["image"];
        }

        LOG(DEBUG, "TheNoise") << "Forwarding image edit to thenoise: " << body.dump(2) << std::endl;

        json resp = image_job("edit", std::move(body));
        if (resp.contains("error")) return resp;

        data.push_back(resp);
    }

    return {{"created", static_cast<long long>(std::time(nullptr))}, {"data", data}};
}

json TheNoiseServer::image_variations(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Image variations", "thenoise")
    );
}

json TheNoiseServer::run_job(const std::string& kind, const json& body,
                             const RequestCancelToken& cancel, json& status,
                             HttpResponse& content, long content_timeout,
                             std::chrono::milliseconds render_timeout,
                             std::chrono::milliseconds poll_interval,
                             const ProgressFn& progress) {
    constexpr long control_timeout = 5;
    constexpr int max_control_failures = 3;
    // Mesh decoding/finishing can temporarily block the backend's status API.
    // Tolerate about a minute of poll timeouts without lengthening each poll
    // or changing the cancel-delivery failure limit.
    const int max_poll_failures = kind == "mesh" ? 12 : max_control_failures;
    constexpr auto cancel_grace = std::chrono::minutes(5);
    const auto canceled = [&] { return cancel.cancelled(); };
    const auto error = [&](const std::string& message, int status = 0) {
        return BackendException("thenoise", message, status).to_json();
    };
    const auto canceled_result = [&](bool settled) {
        auto result = error(kind + " generation canceled", 499);
        // The job service can keep a model it loaded for this request warm when
        // the backend has acknowledged that there is no inference left running.
        if (settled) result["error"]["details"]["backend_job_settled"] = true;
        return result;
    };
    if (canceled()) return canceled_result(true);

    if (!is_backend_alive()) return error("backend is not running");
    BackendRequestScope scope(*this, BackendRequestKind::NonStreaming);
    const auto base_url = get_base_url();
    const auto process_id = get_process_id();
    const auto same_backend = [&] {
        return is_backend_alive() && get_process_id() == process_id &&
               get_base_url() == base_url;
    };
    const auto post = [&](const std::string& path, const json& payload, long timeout) {
        auto response = HttpClient::post(base_url + path, payload.dump(),
                                        {{"Content-Type", "application/json"}}, timeout,
                                        HttpSecurityPolicy::TrustedLoopback);
        note_backend_activity();
        return response;
    };
    const auto get = [&](const std::string& path, long timeout,
                         const RequestCancelToken& token = {}) {
        auto response = HttpClient::get(base_url + path, {}, timeout,
                                       HttpSecurityPolicy::TrustedLoopback, 0, token, false);
        note_backend_activity();
        return response;
    };
    bool render_timed_out = false;
    // Recover only when the job cannot be safely settled: lost control of an
    // accepted job or a cancellation that cannot be delivered or settled.
    // Never release the inference slot while an orphan may still be running.
    const auto lost_job = [&](const std::string& message) {
        LOG(WARNING, "TheNoise") << kind << " job not safely settled: " << message << std::endl;
        stop_server();
        if (canceled()) return canceled_result(false);
        return error(message, render_timed_out ? 504 : 0);
    };

    const auto render_deadline = render_timeout.count() > 0
        ? std::chrono::steady_clock::now() + render_timeout
        : std::chrono::steady_clock::time_point::max();
    const bool image = kind == "text2image" || kind == "edit";
    const auto image_transport_timeout = [&](long cap) -> long {
        if (!image || render_timeout.count() <= 0) return cap;
        // HttpClient accepts whole seconds; round up rather than time out early.
        const auto remaining = std::chrono::ceil<std::chrono::seconds>(
            render_deadline - std::chrono::steady_clock::now()).count();
        return std::clamp<long>(static_cast<long>(remaining), 1, cap);
    };
    const auto submit_timeout = [&]() -> long {
        return kind == "video" ? control_timeout : image_transport_timeout(30);
    };
    std::string job_path;
    try {
        // Keep the short submit alive even if cancel is requested in flight;
        // we need its ID to cancel the accepted job rather than kill the model.
        if (canceled()) return canceled_result(true);
        if (image && std::chrono::steady_clock::now() >= render_deadline) {
            return error(kind + " generation timed out", 504);
        }
        auto response = post("/jobs/" + kind, body, submit_timeout());
        // Retry only TheNoise's explicit pre-enqueue queue-full refusal.
        // Admission shares the render deadline; do not replay uncertain submits.
        while (image && response.status_code == 429 &&
               json::parse(response.body, nullptr, false) == json{{"error", "job queue is full"}}) {
            if (canceled()) return canceled_result(true);
            if (std::chrono::steady_clock::now() >= render_deadline) {
                return error(kind + " job queue is full", 429);
            }
            std::this_thread::sleep_for(poll_interval);
            if (canceled()) return canceled_result(true);
            if (std::chrono::steady_clock::now() >= render_deadline) {
                return error(kind + " job queue is full", 429);
            }
            if (!same_backend()) return error("backend is not running");
            response = post("/jobs/" + kind, body, submit_timeout());
        }
        if (response.status_code != 202) {
            const auto message = kind + " submission failed (HTTP " + std::to_string(response.status_code) + "): " + response.body;
            // TheNoise's submit route returns a native {"error": "..."}
            // refusal for planning/decoding failures (including HTTP 500).
            // A native 503 can also come from worker startup after enqueueing.
            // Only the pinned backend's explicit pre-enqueue 503s are safe.
            const auto refusal = json::parse(response.body, nullptr, false);
            const bool native_refusal =
                (response.status_code == 500 && refusal.is_object() && refusal.size() == 1 &&
                 refusal.contains("error") && refusal["error"].is_string()) ||
                (response.status_code == 503 &&
                 (refusal == json{{"error", "no model is loaded"}} ||
                  refusal == json{{"error", "job service is shutting down"}}));
            if ((response.status_code >= 400 && response.status_code < 500) || native_refusal) {
                return canceled() ? canceled_result(true) : error(message, response.status_code);
            }
            return lost_job(message);
        }
        const auto id = json::parse(response.body).at("id").get<std::string>();
        if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) {
            return lost_job("invalid backend " + kind + " job ID");
        }
        job_path = "/jobs/" + id;
    } catch (const std::exception& e) {
        return lost_job(kind + " submission failed: " + e.what());
    }

    bool cancel_sent = false;
    int cancel_failures = 0;
    int poll_failures = 0;
    auto cancel_deadline = std::chrono::steady_clock::time_point::max();
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= render_deadline && !canceled()) render_timed_out = true;
        const bool cancel_requested = canceled() || render_timed_out;
        if (cancel_requested && cancel_deadline == std::chrono::steady_clock::time_point::max()) {
            // A GPU stage can legitimately take time to reach its next check.
            cancel_deadline = now + cancel_grace;
        }
        if (cancel_requested && !cancel_sent) {
            try {
                const auto response = post(job_path + "/cancel", json::object(), control_timeout);
                // 409 also occurs if a previous cancel reached the backend or
                // completion won the race. Poll for the actual terminal state.
                cancel_sent = response.status_code == 200 || response.status_code == 409;
            } catch (const std::exception&) {
                // The request may have reached TheNoise; polling is still safe.
            }
            if (!cancel_sent) ++cancel_failures;
        }
        try {
            const auto response = get(job_path, control_timeout);
            // The pinned job API prunes only terminal records. A native 404
            // from the same live backend therefore establishes settlement.
            if (response.status_code == 404 && same_backend() &&
                json::parse(response.body, nullptr, false) == json{{"error", "unknown job"}}) {
                if (canceled()) return canceled_result(true);
                if (render_timed_out || std::chrono::steady_clock::now() >= render_deadline) return error(kind + " generation timed out", 504);
                return error(kind + " job result no longer available");
            }
            if (response.status_code != 200) {
                throw std::runtime_error(kind + " status HTTP " + std::to_string(response.status_code));
            }
            status = json::parse(response.body);
            const auto state = status.at("status").get<std::string>();
            if (state == "completed" || state == "failed" || state == "canceled") break;
            if (state != "queued" && state != "running") {
                throw std::runtime_error("unexpected " + kind + " job state: " + state);
            }
            poll_failures = 0;
            if (progress && status.contains("progress") && status["progress"].is_object()) {
                // TheNoise reports a stage it cannot count with `of` 0.
                const json& reported = status["progress"];
                auto counted = [&](const char* key) {
                    return reported.contains(key) && reported[key].is_number_integer();
                };
                const bool named = reported.contains("stage") && reported["stage"].is_string();
                const int64_t of = counted("of") ? reported["of"].get<int64_t>() : 0;
                progress({{"stage", named ? reported["stage"].get<std::string>() : std::string()},
                          {"completed", of > 0 && counted("step") ? reported["step"] : json(nullptr)},
                          {"total", of > 0 ? json(of) : json(nullptr)}});
            }
        } catch (const std::exception& e) {
            if (!is_backend_alive() || ++poll_failures >= max_poll_failures) {
                return lost_job(e.what());
            }
        }
        if (cancel_failures >= max_control_failures) {
            return lost_job("could not deliver " + kind + " cancellation");
        }
        if (std::chrono::steady_clock::now() >= cancel_deadline) {
            // Even a known running state is unsafe to release after cancellation
            // has exceeded its grace period; stop the backend before returning.
            return lost_job(kind + " cancellation did not settle within five minutes");
        }
        std::this_thread::sleep_for(poll_interval);
    }

    // Cancel acceptance alone is not completion. A normal cancel or timeout
    // releases this inference slot only after a terminal state is observed.
    if (canceled()) return canceled_result(true);
    if (render_timed_out || std::chrono::steady_clock::now() >= render_deadline) return error(kind + " generation timed out", 504);
    const auto state = status.at("status").get<std::string>();
    if (state != "completed") {
        const auto detail = status.value("error", json(nullptr));
        return error(kind + " job " + state + (detail.is_null() ? "" : ": " + detail.dump()));
    }
    const auto image_deadline_expired = [&] {
        return image && std::chrono::steady_clock::now() >= render_deadline;
    };
    try {
        // The job is terminal. A failed or canceled one-shot download does
        // not leave inference running and must not stop the backend.
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        content = get(job_path + "/content", image_transport_timeout(content_timeout), cancel);
        if (canceled()) return canceled_result(true);
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        if (content.status_code != 200 || content.body.empty()) {
            return error("could not retrieve " + kind + " content (HTTP " +
                         std::to_string(content.status_code) + ")");
        }
        return nullptr;
    } catch (const std::exception& e) {
        if (canceled()) return canceled_result(true);
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        return error(kind + " content failed: " + e.what());
    }
}

json TheNoiseServer::image_job(const std::string& kind, json body) {
    json status;
    HttpResponse content;
    // Like video jobs, image jobs have no total render deadline. The bounded
    // control/content requests and explicit cancellation still apply.
    auto result = run_job(kind, body, current_request_cancel_context(), status, content);
    if (!result.is_null()) return result;
    // PNG is Lemonade's image response contract; an explicit native
    // output_format (webp, avif) is delivered verbatim to a caller that asked
    // for it by name.
    if (body.value("output_format", std::string("png")) == "png") {
        const auto type = content.headers.find("content-type");
        if (type == content.headers.end() ||
            (type->second != "image/png" && type->second != "image/x-png") ||
            content.body.compare(0, 8, "\x89PNG\r\n\x1a\n") != 0) {
            return BackendException("thenoise", "invalid image job content").to_json();
        }
    }
    return {{"b64_json", JsonUtils::base64_encode(content.body)}};
}

json TheNoiseServer::video_generations(const json& request, std::atomic<bool>* cancel,
                                       const ProgressFn& progress) {
    auto token = current_request_cancel_context();
    if (cancel) token.flag = cancel;
    const auto error = [&](const std::string& message, int status = 0) {
        return BackendException("thenoise", message, status).to_json();
    };
    if (token.cancelled()) {
        auto result = error("video generation canceled", 499);
        result["error"]["details"]["backend_job_settled"] = true;
        return result;
    }

    // build_request maps the shared vocabulary and passes native knobs
    // through; only Lemonade's reference roles and the container choice need
    // video-specific handling here.
    json body = build_request("video", request);
    json references = json::array();
    const auto supplied = [&](const char* key) {
        return request.contains(key) && !request[key].is_null();
    };
    if (supplied("control_video")) references.push_back({{"media", request["control_video"]}});
    if (supplied("reference_media")) {
        for (const auto& item : request["reference_media"]) references.push_back(item);
    }
    if (!references.empty()) body["references"] = std::move(references);

    const auto format = supplied("output_format") && request["output_format"].is_string()
        ? request["output_format"].get<std::string>() : std::string("webm");
    if ((supplied("output_format") && !request["output_format"].is_string()) ||
        (format != "webm" && format != "mp4")) {
        return ErrorResponse::from_exception(
            InvalidRequestException("TheNoise video supports output_format webm or mp4"));
    }
    body["output_format"] = format;

    json status;
    HttpResponse clip;
    auto result = run_job("video", body, token, status, clip, 120, std::chrono::milliseconds::zero(),
                          std::chrono::milliseconds(250), progress);
    if (!result.is_null()) return result;
    try {
        const auto& resolved = status.at("resolved");
        const auto frames = resolved.at("frame_count").get<int>();
        const auto fps = resolved.at("fps").get<int>();
        const auto actual_format = resolved.at("output_format").get<std::string>();
        if (frames <= 0 || fps <= 0 || actual_format != format) {
            return error("invalid completed video metadata");
        }
        const auto mime = format == "mp4" ? "video/mp4" : "video/webm";
        const auto type = clip.headers.find("content-type");
        if (type == clip.headers.end() || type->second != mime) {
            return error("could not retrieve encoded video (HTTP " + std::to_string(clip.status_code) + ")");
        }
        // Reuse Lemonade's existing video_store publishing path. Only metadata
        // and the clip filename are persisted in the public job record.
        return {{"b64_json", JsonUtils::base64_encode(clip.body)},
                {"mime_type", mime}, {"output_format", actual_format},
                {"frame_count", frames}, {"fps", fps}, {"duration", static_cast<double>(frames) / fps}};
    } catch (const std::exception& e) {
        return error(std::string("video content failed: ") + e.what());
    }
}

void TheNoiseServer::model_3d_generations(const json& request, httplib::DataSink& sink) {
    auto fail = [&sink](const std::string& message, int status = 502) {
        const std::string payload = json{{"error", {
            {"message", message}, {"type", status < 500 ? "invalid_request_error" : "backend_error"},
            {"status_code", status}}}}.dump();
        sink.write(payload.data(), payload.size());
    };

    if (get_model_type() != ModelType::MESH) {
        fail("The loaded TheNoise model does not support 3D generation", 400);
        return;
    }

    const auto format = request.value("response_format", std::string("glb"));
    if (format != "glb" && format != "stl" && format != "obj") {
        fail("TheNoise mesh output format must be glb, stl or obj", 400);
        return;
    }

    // Lemonade accepts data URLs and line-wrapped base64; TheNoise's mesh
    // endpoint expects strict base64.
    std::string image = request.at("image").get<std::string>();
    if (image.rfind("data:", 0) == 0) {
        image = image.substr(image.find(',') + 1);
    }
    image.erase(std::remove(image.begin(), image.end(), '\r'), image.end());
    image.erase(std::remove(image.begin(), image.end(), '\n'), image.end());

    json body = build_request("mesh", request);
    body["image"] = std::move(image);
    body["output_format"] = format;

    // Keep mesh requests serialized, including exceptional backend shutdown.
    std::lock_guard<std::mutex> mesh_lock(mesh_request_mutex_);
    json status;
    HttpResponse response;
    // Preserve the old mesh render timeout, separately from artifact transfer.
    const auto result = run_job("mesh", body, current_request_cancel_context(), status, response, 1800, std::chrono::seconds(1800));
    if (!result.is_null()) {
        const auto& err = result.at("error");
        fail(err.value("message", std::string("TheNoise mesh generation failed")),
             err.value("status_code", 502));
        return;
    }
    try {
        const auto read_u32 = [&response](size_t offset) {
            uint32_t value = 0;
            for (size_t i = 0; i < 4; ++i) {
                value |= static_cast<uint32_t>(static_cast<unsigned char>(response.body[offset + i])) << (8 * i);
            }
            return value;
        };
        const auto size = response.body.size();
        if (format == "glb") {
            if (size < 12 || response.body.compare(0, 4, "glTF") != 0 ||
                read_u32(4) != 2 || read_u32(8) != size) {
                fail("TheNoise returned an invalid or truncated GLB file");
                return;
            }
        } else if (format == "stl") {
            // TheNoise writes binary STL: 80-byte header, uint32 triangle count,
            // then 50 bytes per triangle. Use division to avoid overflow.
            if (size < 84 || read_u32(80) == 0 || (size - 84) % 50 != 0 ||
                read_u32(80) != (size - 84) / 50) {
                fail("TheNoise returned an invalid or truncated STL file");
                return;
            }
        } else if (response.body.rfind("v ", 0) != 0 || response.body.find("\nf ") == std::string::npos) {
            // TheNoise's OBJ writer starts with vertices and emits faces last.
            fail("TheNoise did not return an OBJ mesh");
            return;
        }
        sink.write(response.body.data(), response.body.size());
    } catch (const std::exception& e) {
        LOG(ERROR, "TheNoise") << "Mesh generation failed: " << e.what() << std::endl;
        fail(e.what());
    }
}

std::string TheNoiseServer::upscale_via_cli(
    const std::string& b64_image,
    const std::string& upscale_model_path,
    double upscale_factor) {

    std::string configured_backend;
    if (recipe_options_.has_option("thenoise_backend")) {
        configured_backend = recipe_options_.get_option("thenoise_backend").get<std::string>();
    }
    if (configured_backend.empty()) {
        if (auto* cfg = RuntimeConfig::global()) {
            configured_backend = cfg->backend_string("thenoise", "backend");
        }
    }
    const std::string backend = resolve_thenoise_backend(configured_backend);
    RuntimeConfig::validate_backend_choice("thenoise", backend);
    backend_manager_->install_backend(thenoise::spec()->recipe, backend);
    Runtime runtime = installed_runtime(backend);

    if (!fs::exists(runtime.program)) {
        LOG(ERROR, "TheNoise") << "thenoise binary not found at: " << runtime.program << std::endl;
        return "";
    }
    const auto in_use = runtime.env_dir.empty()
        ? nullptr : python_env::hold_env(thenoise::naming(), runtime.env_dir);

    std::string raw = JsonUtils::base64_decode(b64_image);

    fs::path runtime_base = path_from_utf8(get_runtime_dir());
    std::random_device rd;
    std::uniform_int_distribution<unsigned int> dis(0, 0xFFFFFF);

    fs::path temp_dir;
    std::error_code ec;
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto nonce = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::ostringstream suffix;
        suffix << "thenoise-upscale-" << nonce << "-" << std::hex << dis(rd);
        fs::path candidate = runtime_base / suffix.str();

        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            temp_dir = candidate;
            break;
        }
    }

    if (temp_dir.empty()) {
        LOG(ERROR, "TheNoise") << "Failed to create temporary directory for upscale" << std::endl;
        return "";
    }

    fs::path input_path = temp_dir / "input.png";
    fs::path output_path = temp_dir / "output.png";

    struct TempFileGuard {
        fs::path path;
        bool recursive = false;
        ~TempFileGuard() {
            std::error_code ec;
            if (recursive) {
                fs::remove_all(path, ec);
            } else {
                fs::remove(path, ec);
            }
        }
    };
    TempFileGuard dir_guard{temp_dir, true};
    TempFileGuard input_guard{input_path};
    TempFileGuard output_guard{output_path};

    {
        std::ofstream out(input_path, std::ios::binary);
        out.write(raw.data(), raw.size());
    }

    std::vector<std::string> args = runtime.args;
    args.insert(args.end(), {
        "upscale",
        "--pixel-upscaler", upscale_model_path,
        "--input", input_path.string(),
        "--out", output_path.string()
    });
    if (upscale_factor > 0.0) {
        args.push_back("--upscale-factor");
        args.push_back(std::to_string(upscale_factor));
    }

    const std::string selected_device = recipe_options_.has_option("thenoise_device")
        ? recipe_options_.get_option("thenoise_device").get<std::string>() : "";
    BackendUtils::apply_accelerator_device_env_vars(runtime.env, "TheNoise", backend, selected_device);
    auto proc = ProcessManager::start_process(
        runtime.program, args, "", true, false, runtime.env);

    int exit_code = ProcessManager::wait_for_exit(proc, 300);
    if (exit_code == -1) {
        LOG(WARNING, "TheNoise") << "Upscale timed out, killing PID " << proc.pid << std::endl;
        ProcessManager::kill_process(proc);
    } else {
        // Closes the process handle; on POSIX the child is already reaped.
        ProcessManager::reap_process(proc);
    }

    std::string result;
    if (exit_code == 0 && fs::exists(output_path)) {
        std::ifstream in(output_path, std::ios::binary);
        std::string upscaled_data(
            (std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>());
        result = JsonUtils::base64_encode(upscaled_data);
        LOG(INFO, "TheNoise") << "Upscale complete ("
            << raw.size() << " -> " << upscaled_data.size() << " bytes)" << std::endl;
    } else {
        LOG(WARNING, "TheNoise") << "Upscale failed (exit code: "
            << exit_code << ", model: " << upscale_model_path
            << ", cli: " << runtime.program << ")" << std::endl;
    }

    return result;
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace thenoise {

class TheNoiseOps : public python_env::LockedEnvOps {
protected:
    const python_env::ProfileNaming& profile_naming() const override { return naming(); }
    python_env::HostEnv host_env(const std::string&) const override { return thenoise::host_env(); }
    bool installs_env(const std::string& backend) const override { return runs_env(backend); }
};

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<TheNoiseServer>(ctx);
}


const BackendSpec* spec() {
    static const BackendSpec kSpec = [] {
        BackendSpec spec(descriptor.recipe, descriptor.binary, TheNoiseServer::get_install_params, true);
        spec.custom_install_fn = TheNoiseServer::install;
        spec.custom_uninstall_fn = TheNoiseServer::uninstall;
        return spec;
    }();
    return &kSpec;
}

const BackendOps* ops() { return single_ops<TheNoiseOps>(); }
}  // namespace thenoise
}  // namespace backends
}  // namespace lemon
