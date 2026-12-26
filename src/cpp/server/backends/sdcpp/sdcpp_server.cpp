#include "lemon/backends/sdcpp/sdcpp_server.h"
#include "lemon/backends/sdcpp/sdcpp.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backend_manager.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/error_types.h"
#include "lemon/system_info.h"
#include <httplib.h>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <thread>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <set>
#include <lemon/utils/aixlog.hpp>

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace backends {

namespace {
bool is_rocm_backend(const std::string& backend) {
    return backend == "rocm" || backend == "rocm-stable";
}

bool is_cuda_backend(const std::string& backend) {
    return backend == "cuda";
}

std::string resolve_sdcpp_backend(const std::string& backend) {
    if (backend == "rocm") {
        std::string channel = "stable";
        if (auto* cfg = RuntimeConfig::global()) {
            channel = cfg->rocm_channel();
        }
        // sd.cpp has no nightly build - fall back to stable
        if (channel == "nightly") {
            channel = "stable";
        }
        return "rocm-" + channel;
    }
    return backend;
}

std::string trim_version_prefix(const std::string& version) {
    if (!version.empty() && version[0] == 'v') {
        return version.substr(1);
    }
    return version;
}

std::string trim_to_major_minor(const std::string& version) {
    // Trim to MAJOR.MINOR format (e.g., "7.12.0" -> "7.12")
    std::string trimmed = trim_version_prefix(version);
    size_t second_dot = trimmed.find('.', trimmed.find('.') + 1);
    if (second_dot != std::string::npos) {
        return trimmed.substr(0, second_dot);
    }
    return trimmed;
}

std::string get_therock_version() {
    auto config = JsonUtils::load_from_file(utils::get_resource_path("resources/backend_versions.json"));
    if (!config.contains("therock") || !config["therock"].is_object() ||
        !config["therock"].contains("version") || !config["therock"]["version"].is_string()) {
        throw std::runtime_error("backend_versions.json is missing 'therock.version'");
    }
    // stable-diffusion.cpp release assets include full ROCm runtime version in filenames
    // (for example: rocm-7.12.0), so keep the patch component.
    return trim_version_prefix(config["therock"]["version"].get<std::string>());
}

struct SdLaunchEnv {
    std::string program;
    std::string working_dir;
    std::vector<std::pair<std::string, std::string>> env;
};

// The process environment sd-server needs to find its runtime libraries. Shared
// by load() and the --list-devices probe so both see the same devices.
SdLaunchEnv sdcpp_launch_env(const std::string& resolved_backend, const std::string& exe_path) {
    SdLaunchEnv launch;
    auto& env_vars = launch.env;
    fs::path exe_dir = fs::path(exe_path).parent_path();
#ifdef _WIN32
    fs::path executable_path = fs::absolute(fs::path(exe_path));
    exe_dir = executable_path.parent_path();
#endif

#ifndef _WIN32
    std::string lib_path = exe_dir.string();

    if (resolved_backend == "rocm-stable") {
        std::string rocm_arch = SystemInfo::get_rocm_arch();
        if (!rocm_arch.empty()) {
            std::string therock_dirs = BackendUtils::join_runtime_dirs(
                BackendUtils::get_therock_lib_paths(rocm_arch));
            if (!therock_dirs.empty()) {
                lib_path = therock_dirs + ":" + lib_path;
            }
        }
    }

    const char* existing_ld_path = std::getenv("LD_LIBRARY_PATH");
    if (existing_ld_path && strlen(existing_ld_path) > 0) {
        lib_path = lib_path + ":" + std::string(existing_ld_path);
    }

    env_vars.push_back({"LD_LIBRARY_PATH", lib_path});
    LOG(DEBUG, "SDServer") << "Setting LD_LIBRARY_PATH=" << lib_path << std::endl;
#else
    // ROCm builds on Windows require hipblaslt.dll, rocblas.dll, amdhip64.dll, etc.
    // These DLLs are distributed alongside sd-server.exe but need PATH to be set for loading
    if (is_rocm_backend(resolved_backend)) {
        std::string new_path = path_to_utf8(exe_dir);

        if (resolved_backend == "rocm-stable") {
            std::string rocm_arch = SystemInfo::get_rocm_arch();
            if (!rocm_arch.empty()) {
                std::vector<std::string> therock_dirs = BackendUtils::get_therock_lib_paths(rocm_arch);
                std::string therock_bin = therock_dirs.empty() ? std::string() : therock_dirs.front();
                if (!therock_bin.empty()) {
                    for (auto it = therock_dirs.rbegin(); it != therock_dirs.rend(); ++it) {
                        new_path = *it + ";" + new_path;
                    }

                    BackendUtils::stage_therock_hip_runtime(rocm_arch, exe_dir);
                }
            }
        }

        const char* existing_path = std::getenv("PATH");
        if (existing_path && strlen(existing_path) > 0) {
            new_path = new_path + ";" + std::string(existing_path);
        }
        env_vars.push_back({"PATH", new_path});

        LOG(INFO, "SDServer") << "ROCm backend: added " << path_to_utf8(exe_dir) << " to PATH" << std::endl;
    } else if (is_cuda_backend(resolved_backend)) {
        // CUDA Windows builds bundle cudart64_*.dll, cublas64_*.dll, etc. next to
        // sd-server.exe.
        std::string new_path = path_to_utf8(exe_dir);

        const char* existing_path = std::getenv("PATH");
        if (existing_path && strlen(existing_path) > 0) {
            new_path += ";" + std::string(existing_path);
        }
        env_vars.push_back({"PATH", new_path});
        LOG(DEBUG, "SDServer") << "Prepending CUDA exe dir to PATH: " << path_to_utf8(exe_dir) << std::endl;
    }
#endif

    launch.program = exe_path;
#ifdef _WIN32
    launch.program = path_to_utf8(executable_path);
    launch.working_dir = path_to_utf8(executable_path.parent_path());
#endif
    return launch;
}

using GgmlDevices = std::vector<std::pair<std::string, std::string>>;

struct DeviceProbe {
    GgmlDevices devices;
    std::string error;
};

// A failed probe is cached too, so a broken build is not re-run on every request.
GgmlDevices probe_sdcpp_devices(const std::string& resolved_backend, const std::string& exe_path) {
    static std::mutex cache_mutex;
    static std::map<std::string, DeviceProbe> cache;

    std::error_code ec;
    const auto mtime = fs::last_write_time(path_from_utf8(exe_path), ec);
    const std::string key = exe_path + "|" +
        (ec ? std::string() : std::to_string(
            std::chrono::duration_cast<std::chrono::microseconds>(
                mtime.time_since_epoch()).count()));
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(key);
        if (it != cache.end()) {
            if (!it->second.error.empty()) throw std::runtime_error(it->second.error);
            return it->second.devices;
        }
    }

    DeviceProbe probe;
    try {
        const SdLaunchEnv launch = sdcpp_launch_env(resolved_backend, exe_path);
        std::string output;
        // stderr carries ggml's init logging; only stdout holds the device table.
        const int rc = ProcessManager::run_process_with_output(
            launch.program, {"--list-devices"},
            [&output](const std::string& line) { output += line + "\n"; return true; },
            launch.working_dir, 60, /*capture_stderr=*/false, launch.env);
        if (rc != 0) {
            probe.error = "sd-server --list-devices failed with exit code " + std::to_string(rc);
        } else {
            probe.devices = BackendUtils::parse_ggml_device_list(output);
        }
    } catch (const std::exception& e) {
        probe.error = std::string("sd-server --list-devices failed: ") + e.what();
    }
    LOG(DEBUG, "SDServer") << "sd-server (" << resolved_backend << ") reports "
                           << probe.devices.size() << " device(s)"
                           << (probe.error.empty() ? "" : ": " + probe.error) << std::endl;

    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        cache[key] = probe;
    }
    if (!probe.error.empty()) throw std::runtime_error(probe.error);
    return probe.devices;
}

int generate_random_seed() {
    return static_cast<int>(std::random_device{}() & 0x7fffffffU);
}
}

InstallParams SDServer::get_install_params(const std::string& backend, const std::string& version) {
    InstallParams params;
    params.repo = "lemonade-sdk/stable-diffusion.cpp";
    std::string resolved_backend = resolve_sdcpp_backend(backend);

    // Transform generated sd.cpp versions for asset names:
    // e.g. master-672-1f9ee88 -> master-1f9ee88
    std::string short_version = version;
    size_t first_dash = version.find('-');
    size_t second_dash = first_dash == std::string::npos
        ? std::string::npos
        : version.find('-', first_dash + 1);

    if (first_dash != std::string::npos && second_dash != std::string::npos) {
        std::string middle = version.substr(first_dash + 1, second_dash - first_dash - 1);
        bool middle_is_number = !middle.empty();
        for (char ch : middle) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) {
                middle_is_number = false;
                break;
            }
        }

        if (middle_is_number) {
            short_version = version.substr(0, first_dash) + "-" +
                            version.substr(second_dash + 1);
        }
    }

    if (resolved_backend == "metal") {
#if defined(__APPLE__)
        params.filename = "sd-" + short_version + "-bin-Darwin-macOS-*-arm64.zip";
#endif
    } else if (is_rocm_backend(resolved_backend)) {
        std::string target_arch = SystemInfo::get_rocm_arch();

        if (target_arch.empty()) {
            throw std::runtime_error(
                SystemInfo::get_unsupported_backend_error("sd-cpp", "rocm")
            );
        }
#ifdef _WIN32
        params.filename = "sd-" + short_version + "-bin-win-rocm-" + get_therock_version() + "-x64.zip";
#elif defined(__linux__)
        params.filename = "sd-" + short_version + "-bin-Linux-Ubuntu-24.04-x86_64-rocm-" +
                  get_therock_version() + ".zip";
#else
        throw std::runtime_error("ROCm sd.cpp only supported on Windows and Linux");
#endif
        } else if (resolved_backend == "vulkan") {
    #ifdef _WIN32
        params.filename = "sd-" + short_version + "-bin-win-vulkan-x64.zip";
    #elif defined(__linux__)
        params.filename = "sd-" + short_version + "-bin-Linux-Ubuntu-24.04-x86_64-vulkan.zip";
    #else
        throw std::runtime_error("Vulkan sd.cpp only supported on Windows and Linux");
    #endif
    } else if (is_cuda_backend(resolved_backend)) {
        std::string target_arch = SystemInfo::get_cuda_arch();
        if (target_arch.empty()) {
            throw std::runtime_error(
                SystemInfo::get_unsupported_backend_error("sd-cpp", "cuda")
            );
        }
#ifdef _WIN32
        params.filename = "sd-" + short_version + "-windows-cuda-" + target_arch + "-x64.zip";
#elif defined(__linux__)
#if defined(__aarch64__)
        params.filename = "sd-" + short_version + "-ubuntu-cuda-" + target_arch + "-arm64.tar.xz";
#else
        params.filename = "sd-" + short_version + "-ubuntu-cuda-" + target_arch + "-x64.tar.xz";
#endif
#else
        throw std::runtime_error("CUDA sd.cpp is currently supported on Windows and Linux only");
#endif
    } else {
        // CPU build (default)
    #ifdef _WIN32
        params.filename = "sd-" + short_version + "-bin-win-cpu-x64.zip";
#elif defined(__linux__)
        params.filename = "sd-" + short_version + "-bin-Linux-Ubuntu-24.04-x86_64.zip";
#else
        throw std::runtime_error("Unsupported platform for stable-diffusion.cpp");
#endif
    }

    return params;
}

std::vector<std::pair<std::string, std::string>> SDServer::list_devices(const std::string& backend) {
    return probe_sdcpp_devices(resolve_sdcpp_backend(backend),
                               BackendUtils::get_backend_binary_path(*sdcpp::spec(), backend));
}

SDServer::SDServer(const std::string& log_level, ModelManager* model_manager, BackendManager* backend_manager)
    : WrappedServer("sd-server", log_level, model_manager, backend_manager) {
    LOG(DEBUG, "SDServer") << "Created with log_level=" << log_level << std::endl;
}

std::vector<std::string> sdcpp_component_args(const ModelInfo& model_info,
                                              const std::set<std::string>& user_flags) {
    static const std::pair<const char*, const char*> components[] = {
        {"high_noise_diffusion_model", "--high-noise-diffusion-model"},
        {"clip_vision", "--clip_vision"},
        {"llm_vision", "--llm_vision"},
        {"embeddings_connectors", "--embeddings-connectors"},
        {"audio_vae", "--audio-vae"},
        {"audio_encoder", "--audio-encoder"},
    };
    std::vector<std::string> args;
    for (const auto& [role, flag] : components) {
        if (model_info.checkpoint(role).empty() || user_flags.count(flag) > 0) continue;
        const std::string path = model_info.resolved_path(role);
        if (path.empty() || !fs::is_regular_file(path_from_utf8(path))) {
            throw std::runtime_error(std::string("sd-cpp checkpoint '") + role +
                                     "' not found: " + model_info.checkpoint(role));
        }
        args.insert(args.end(), {flag, path});
    }
    return args;
}

void SDServer::load(const std::string& model_name,
                    const ModelInfo& model_info,
                    const RecipeOptions& options,
                    bool /* do_not_upgrade */) {
    LOG(INFO, "SDServer") << "Loading model: " << model_name << std::endl;
    LOG(DEBUG, "SDServer") << "Per-model settings: " << options.to_log_string() << std::endl;

    std::string backend = options.string_option("sd-cpp_backend").value_or("");
    if (backend.empty()) {
        auto supported = SystemInfo::get_supported_backends("sd-cpp");
        backend = supported.backends.empty() ? "cpu" : supported.backends[0];
    }
    std::string resolved_backend = resolve_sdcpp_backend(backend);
    std::string sdcpp_args = options.string_option("sdcpp_args").value_or("");
    const std::string selected_device = options.get_option("sd-cpp_device");

    RuntimeConfig::validate_backend_choice("sdcpp", backend);

    // Update device type based on the actual backend selected.
    // The descriptor defaults sd-cpp to CPU; rocm/vulkan/metal/cuda variants are GPU backends.
    if (backend == "rocm" || backend == "vulkan" || backend == "metal" || backend == "cuda") {
        device_type_ = DEVICE_GPU;
    } else {
        device_type_ = DEVICE_CPU;
    }

    backend_manager_->install_backend(sdcpp::spec()->recipe, backend, false, nullptr, load_cancel_flag());

    std::string model_path = model_info.resolved_path("main");
    std::string llm_path = model_info.resolved_path("text_encoder");
    // sd-cpp routes the text encoder by family: --llm for LLM-style encoders
    // (Flux2/Qwen-Image use qwen, LTX uses gemma), --t5xxl for T5-family ones
    // (Wan uses umt5). The slots are independent -- HunyuanVideo 1.5 fills both
    // -- and a model declares which it fills by the checkpoint keys it
    // provides, so neither is guessed from the filename.
    std::string t5xxl_path = model_info.resolved_path("t5xxl");
    std::string vae_path = model_info.resolved_path("vae");

    if (model_path.empty()) {
        throw std::runtime_error("Model file not found for checkpoint: " + model_info.checkpoint());
    }

    if (fs::is_directory(model_path)) {
        throw std::runtime_error("Model path is a directory, not a file: " + model_path);
    }

    if (!fs::exists(model_path)) {
        throw std::runtime_error("Model file does not exist: " + model_path);
    }

    LOG(DEBUG, "SDServer") << "Using model: " << model_path << std::endl;

    std::string exe_path = BackendUtils::get_backend_binary_path(*sdcpp::spec(), backend);

    port_ = choose_port();
    if (port_ == 0) {
        throw std::runtime_error("Failed to find an available port");
    }

    LOG(INFO, "SDServer") << "Starting server on port " << port_ << " (backend: " << backend << ")" << std::endl;

    std::vector<std::string> args = {
        "--listen-port", std::to_string(port_)
    };

    if ((llm_path.empty() && t5xxl_path.empty()) || vae_path.empty()) {
        args.push_back("-m");
        args.push_back(model_path);
        if (!t5xxl_path.empty()) {
            args.push_back("--t5xxl");
            args.push_back(t5xxl_path);
        }
    } else {
        args.push_back("--diffusion-model");
        args.push_back(model_path);
        if (!llm_path.empty()) {
            args.push_back("--llm");
            args.push_back(llm_path);
        }
        if (!t5xxl_path.empty()) {
            args.push_back("--t5xxl");
            args.push_back(t5xxl_path);
        }
        args.push_back("--vae");
        args.push_back(vae_path);
    }

    if (is_debug()) {
        args.push_back("-v");
    }

    std::set<std::string> reserved_flags = {
        "-m",
        "--model",
        "--diffusion-model",
        "--llm",
        "--t5xxl",
        "--vae",
        "-v",
        "--listen-port"
    };
    // Keep existing custom --backend support when the GUI device is automatic.
    // An explicit selection must not be overridden by sdcpp_args.
    if (!selected_device.empty() && selected_device != "auto") {
        reserved_flags.insert("--backend");
    }

    // Parse the user's arguments before adding any of our own, so a flag they
    // set explicitly is not also appended by us. These are not in
    // reserved_flags on purpose -- passing them is legitimate, it just must not
    // produce the same flag twice on the command line.
    std::vector<std::string> custom_args_vec;
    std::set<std::string> user_flags;
    if (!sdcpp_args.empty()) {
        std::string validation_error = validate_custom_args(sdcpp_args, reserved_flags);
        if (!validation_error.empty()) {
            throw std::invalid_argument(
                "Invalid custom sd-server arguments:\n" + validation_error
            );
        }

        LOG(DEBUG, "SDServer") << "Adding custom arguments: " << sdcpp_args << std::endl;
        custom_args_vec = parse_custom_args(sdcpp_args);
        for (const std::string& token : custom_args_vec) {
            if (token.rfind("--", 0) == 0 || (token.size() > 1 && token[0] == '-')) {
                user_flags.insert(token);
            }
        }
    }

    const std::vector<std::string> component_args = sdcpp_component_args(model_info, user_flags);
    args.insert(args.end(), component_args.begin(), component_args.end());

    if (resolved_backend == "vulkan") {
        std::vector<std::string> applied;
        for (const char* flag : {"--vae-tiling", "--diffusion-fa"}) {
            if (user_flags.count(flag) == 0) {
                args.push_back(flag);
                applied.push_back(flag);
            }
        }
        if (!applied.empty()) {
            std::ostringstream joined;
            for (size_t i = 0; i < applied.size(); ++i) {
                if (i > 0) joined << " ";
                joined << applied[i];
            }
            LOG(INFO, "SDServer")
                << "Applying Vulkan SD workaround: " << joined.str() << std::endl;
        }
    }

    args.insert(args.end(), custom_args_vec.begin(), custom_args_vec.end());

    const SdLaunchEnv launch = sdcpp_launch_env(resolved_backend, exe_path);
    std::vector<std::pair<std::string, std::string>> env_vars = launch.env;
    const std::string& process_exe_path = launch.program;
    const std::string& working_dir = launch.working_dir;

    const bool explicit_device = !selected_device.empty() && selected_device != "auto";
    if (explicit_device && (resolved_backend == "vulkan" || is_rocm_backend(resolved_backend))) {
        const std::string prefix = resolved_backend == "vulkan" ? "vulkan" : "rocm";
        // ggml numbers ROCm devices in HIP order, so a GPU id resolves to its HIP index.
        const std::string device = BackendUtils::ggml_device_for_selection(
            BackendUtils::resolve_gpu_selection(selected_device, resolved_backend), prefix,
            probe_sdcpp_devices(resolved_backend, exe_path));
        args.push_back("--backend");
        args.push_back(device);
        LOG(INFO, "SDServer") << "Selecting " << device << " via --backend" << std::endl;
    } else if (is_cuda_backend(resolved_backend)) {
        BackendUtils::apply_accelerator_device_env_vars(env_vars, "SDServer",
                                                        resolved_backend, selected_device,
                                                        SystemInfo::get_cuda_arch());
    } else if (explicit_device && !is_rocm_backend(resolved_backend) &&
               resolved_backend != "vulkan" &&
               !(resolved_backend == "metal" && selected_device == "metal") &&
               !(resolved_backend == "cpu" && selected_device == "cpu")) {
        throw std::invalid_argument("Device '" + selected_device +
                                    "' is incompatible with sd.cpp backend '" + resolved_backend + "'");
    }

    ServerCommand command;
    command.program = process_exe_path;
    command.args = std::move(args);
    command.env = std::move(env_vars);
    command.port = port_;
    command.ready_endpoint = "/";
    start_server(std::make_unique<NativeProcess>(ProcessOutput{is_debug(), false}, working_dir),
                 command);
}

json SDServer::build_extra_args(const json& request, bool include_flow_shift) const {
    // sd-server reads these from inside <sd_cpp_extra_args>{...}</sd_cpp_extra_args>
    // in the prompt (via SDGenerationParams::from_json_str); top-level copies on
    // the HTTP body are ignored except for `size` / `n` / `prompt`. sd-cpp
    // master nests steps/method/scheduler/flow_shift under "sample_params" and
    // cfg scale under "sample_params.guidance"; the old flat keys (`steps`,
    // `cfg_scale`) are silently ignored.
    // Per-value precedence, highest → lowest: per-request body fields, then the
    // effective recipe options. A value no layer sets is omitted, letting
    // sd-server apply its own defaults.
    json extra_args;
    json sample_params = json::object();
    json guidance = json::object();

    auto resolve_int = [&](const std::string& key, int fallback) -> int {
        if (request.contains(key) && request[key].is_number_integer()) {
            return request[key].get<int>();
        }
        return fallback;
    };
    auto resolve_string = [&](const std::string& key, const std::string& fallback) -> std::string {
        if (request.contains(key) && request[key].is_string()) {
            return request[key].get<std::string>();
        }
        return fallback;
    };
    auto option_int = [&](const std::string& key) -> int {
        return recipe_options_.stored_int_option(key).value_or(0);
    };
    auto option_string = [&](const std::string& key) -> std::string {
        return recipe_options_.has_option(key) ? recipe_options_.string_option(key).value_or("") : "";
    };

    // steps -> sample_params.sample_steps
    int steps = resolve_int("steps", option_int("steps"));
    if (steps > 0) sample_params["sample_steps"] = steps;

    // cfg_scale -> sample_params.guidance.txt_cfg
    // 0.0 is a valid explicit value (disables CFG guidance); omit the key when no
    // layer names it or its value is unusable, leaving the default to sd-server.
    if (request.contains("cfg_scale") && request["cfg_scale"].is_number()) {
        guidance["txt_cfg"] = request["cfg_scale"].get<float>();
    } else if (const auto cfg = recipe_options_.stored_number_option("cfg_scale")) {
        guidance["txt_cfg"] = static_cast<float>(*cfg);
    }

    // sample_method -> sample_params.sample_method
    std::string sample_method = resolve_string("sample_method", option_string("sampling_method"));
    if (!sample_method.empty()) sample_params["sample_method"] = sample_method;

    // flow_shift -> sample_params.flow_shift
    // Like cfg_scale, 0.0 is a real value here; omit when unset or unusable.
    if (include_flow_shift) {
        if (request.contains("flow_shift") && request["flow_shift"].is_number()) {
            sample_params["flow_shift"] = request["flow_shift"].get<float>();
        } else if (const auto shift = recipe_options_.stored_number_option("flow_shift")) {
            sample_params["flow_shift"] = static_cast<float>(*shift);
        }
    }

    if (!guidance.empty()) {
        sample_params["guidance"] = guidance;
    }
    if (!sample_params.empty()) {
        extra_args["sample_params"] = sample_params;
    }

    // seed stays top-level in from_json_str. Negative seeds mean "random" for
    // Lemonade, so generate a concrete seed instead of letting sd-server fall
    // back to its deterministic default.
    if (request.contains("seed") && request["seed"].is_number_integer()) {
        int seed = request["seed"].get<int>();
        extra_args["seed"] = seed >= 0 ? seed : generate_random_seed();
    }

    return extra_args;
}

std::string SDServer::resolve_size(const json& request) const {
    if (request.contains("size") && request["size"].is_string()) {
        return request["size"].get<std::string>();
    }
    if (request.contains("width") && request.contains("height") &&
        request["width"].is_number_integer() && request["height"].is_number_integer()) {
        return std::to_string(request["width"].get<int>()) + "x"
             + std::to_string(request["height"].get<int>());
    }
    // A size reaches sd-server only when an option layer names both edges.
    const auto w = recipe_options_.stored_int_option("width");
    const auto h = recipe_options_.stored_int_option("height");
    if (!w || !h || *w <= 0 || *h <= 0) return "";
    return std::to_string(*w) + "x" + std::to_string(*h);
}

// ICompletionServer implementation - not supported for image generation
json SDServer::chat_completion(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Chat completion", "sd-cpp (image generation model)")
    );
}

json SDServer::completion(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Text completion", "sd-cpp (image generation model)")
    );
}

json SDServer::responses(const json& /* request */) {
    return ErrorResponse::from_exception(
        UnsupportedOperationException("Responses", "sd-cpp (image generation model)")
    );
}

json SDServer::image_generations(const json& request) {
    // sd-server uses OpenAI-compatible format.
    //
    // See PR #1173: https://github.com/leejet/stable-diffusion.cpp/pull/1173
    // for the <sd_cpp_extra_args> convention.
    json sd_request = request;

    // sd-server's /v1/images/generations reads size only from top-level
    // `size: "WxH"` -- separate `width`/`height` fields are silently dropped.
    // Collapse them here so both client styles work, and fill in the model's own
    // size when nothing is specified (important for OmniRouter tool calls, which
    // pass only the prompt).
    std::string size = resolve_size(sd_request);
    sd_request.erase("width");
    sd_request.erase("height");
    if (!size.empty()) {
        sd_request["size"] = size;
    }

    json extra_args = build_extra_args(request);

    std::string prompt = sd_request.value("prompt", "");
    prompt += " <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";
    sd_request["prompt"] = prompt;

    LOG(DEBUG, "SDServer") << "Forwarding request to sd-server: "
                  << sd_request.dump(2) << std::endl;

    // Image generation can take 20+ minutes; no total inference deadline.
    return forward_request("/v1/images/generations", sd_request);
}

json SDServer::video_generations(const json& request, std::atomic<bool>* cancel,
                                 const ProgressFn& progress) {
    if (request.contains("output_format") && request["output_format"] == "mp4") {
        return ErrorResponse::from_exception(
            InvalidRequestException("stable-diffusion.cpp video supports output_format webm, webp or avi"));
    }

    // /sdcpp/v1/vid_gen is sd-cpp's NATIVE route and takes a real JSON body --
    // unlike /v1/images/generations, which is OpenAI-shaped and reads its
    // parameters from a <sd_cpp_extra_args> blob smuggled inside the prompt.
    // Reusing that convention here silently loses every parameter (the server
    // falls back to 512x512) and corrupts the prompt with the blob text, so the
    // body is built from scratch. Field names and nesting come from the
    // backend's own /sdcpp/v1/capabilities defaults.
    json body = json::object();
    body["prompt"] = request.value("prompt", std::string());
    if (request.contains("negative_prompt") && request["negative_prompt"].is_string()) {
        body["negative_prompt"] = request["negative_prompt"];
    }

    if (request.contains("image") && !request["image"].is_null()) {
        body["init_image"] = request["image"];
    }
    // VACE reads init_image as the image the clip should look like, not as its first frame.
    if (request.contains("reference_media") && !request["reference_media"].is_null()) {
        const auto& references = request["reference_media"];
        if (!references.is_array() || references.size() != 1 || references[0].contains("frame") ||
            body.contains("init_image")) {
            return ErrorResponse::from_exception(InvalidRequestException(
                "stable-diffusion.cpp video takes one reference, without a frame or a first_frame"));
        }
        body["init_image"] = references[0].at("media");
    }
    if (request.contains("end_image") && !request["end_image"].is_null()) {
        body["end_image"] = request["end_image"];
    }
    // sd-server decodes the file itself, sampled at fps, and keeps at most the frame
    // count it generates.
    if (request.contains("control_video") && !request["control_video"].is_null()) {
        body["control_video"] = request["control_video"];
    }
    if (request.contains("conditioning_strength") && request["conditioning_strength"].is_number()) {
        body["vace_strength"] = request["conditioning_strength"];
    }

    // Prefer explicit request dimensions, then the model's recipe options.
    // Omitted entirely when neither supplies them, so sd-server keeps its own
    // defaults rather than us inventing a resolution the model wasn't trained on.
    auto dimension = [&](const char* key) -> std::optional<int> {
        if (request.contains(key) && request[key].is_number_integer()) {
            return request[key].get<int>();
        }
        if (recipe_options_.has_option(key)) {
            json value = recipe_options_.get_option(key);
            if (value.is_number() && value.get<int>() > 0) return value.get<int>();
        }
        return std::nullopt;
    };
    if (auto width = dimension("width")) body["width"] = *width;
    if (auto height = dimension("height")) body["height"] = *height;

    // Same ladder, but with the descriptor's default as a last rung rather
    // than stopping at what this model happens to set -- see the video_frames
    // option in sdcpp.h for why leaving it unset is not a viable outcome.
    auto video_param = [&](const char* key) -> std::optional<int> {
        if (request.contains(key) && request[key].is_number_integer()) {
            return request[key].get<int>();
        }
        json value = recipe_options_.get_option(key);
        if (value.is_number() && value.get<int>() > 0) return value.get<int>();
        return std::nullopt;
    };
    const auto fps = video_param("fps");
    std::optional<int> frames;
    if (request.contains("video_frames") && request["video_frames"].is_number_integer()) {
        frames = request["video_frames"].get<int>();
    } else if (request.contains("duration") && request["duration"].is_number()) {
        // sd.cpp only generates 4n+1 frames and floors any other count, which
        // would cut a short clip by up to a third, so round to the nearest one.
        const double wanted = request["duration"].get<double>() * fps.value_or(16);
        const double max_steps = static_cast<double>((std::numeric_limits<int>::max() - 1) / 4);
        const double steps = std::clamp(std::round((wanted - 1.0) / 4.0), 0.0, max_steps);
        frames = 4 * static_cast<int>(steps) + 1;
    } else {
        frames = video_param("video_frames");
    }
    if (frames) body["video_frames"] = *frames;
    if (fps) body["fps"] = *fps;
    // A negative seed means random, as for images; sd-server would otherwise
    // fall back to its fixed default and give every clip the same noise.
    if (request.contains("seed") && request["seed"].is_number_integer()) {
        const int64_t seed = request["seed"].get<int64_t>();
        body["seed"] = seed >= 0 ? seed : static_cast<int64_t>(generate_random_seed());
    }
    if (request.contains("output_format") && request["output_format"].is_string()) {
        body["output_format"] = request["output_format"];
    }

    // Sampling knobs live under sample_params, and cfg under its guidance
    // object -- flat top-level copies are ignored by this route.
    json sample_params = json::object();
    auto sampling = [&](const char* request_key, const char* option_key) -> std::optional<double> {
        if (request.contains(request_key) && request[request_key].is_number()) {
            return request[request_key].get<double>();
        }
        if (recipe_options_.has_option(option_key)) {
            json value = recipe_options_.get_option(option_key);
            if (value.is_number()) return value.get<double>();
        }
        return std::nullopt;
    };
    if (auto steps = sampling("steps", "steps")) {
        // A recipe option is not range-checked like a request, and casting a double
        // outside int's range is undefined.
        if (*steps >= 1 && *steps <= std::numeric_limits<int>::max())
            sample_params["sample_steps"] = static_cast<int>(*steps);
    }
    if (auto flow_shift = sampling("flow_shift", "flow_shift")) {
        sample_params["flow_shift"] = *flow_shift;
    }
    if (request.contains("sampling_method") && request["sampling_method"].is_string()) {
        sample_params["sample_method"] = request["sampling_method"];
    } else if (recipe_options_.has_option("sampling_method")) {
        json method = recipe_options_.get_option("sampling_method");
        if (method.is_string()) {
            sample_params["sample_method"] = method;
        }
    }
    if (auto cfg = sampling("cfg_scale", "cfg_scale")) {
        sample_params["guidance"] = json{{"txt_cfg", *cfg}};
    }
    if (!sample_params.empty()) {
        body["sample_params"] = sample_params;
    }

    // A cancel that lands while the model is loading must not reach sd-server:
    // it starts generating at once, so the cancel below would have to stop it.
    if (cancel && cancel->load()) {
        return ErrorResponse::from_exception(
            BackendException(server_name_, "video generation canceled", 499));
    }

    if (body.contains("init_image") || body.contains("end_image") || body.contains("control_video")) {
        LOG(DEBUG, "SDServer") << "Forwarding conditioned video request to sd-server" << std::endl;
    } else {
        LOG(DEBUG, "SDServer") << "Forwarding video request to sd-server: "
                               << body.dump(2) << std::endl;
    }

    // vid_gen is asynchronous: it answers 202 with a job handle and does the
    // work in the background. forward_request reports any non-200 as a backend
    // error, so the 202 body is accepted here and the job polled to completion.
    // The submit carries the job's cancel flag so a stalled sd-server cannot
    // hold a cancel or a shutdown for the 300 s default timeout.
    json accepted;
    {
        RequestCancelScope cancel_scope(utils::RequestCancelToken{cancel, nullptr});
        accepted = forward_request("/sdcpp/v1/vid_gen", body, 0);
    }
    const bool submitted = !(accepted.contains("error") && accepted["error"].is_object() &&
                             accepted["error"].value("status_code", 0) != 202);
    if (cancel && cancel->load() && !submitted) {
        // The abort can land after sd-server queued the clip but before its
        // 202 reached us, which leaves a job with no handle to cancel it by.
        LOG(INFO, "SDServer") << "video submit canceled before sd-server answered; "
                              << "stopping sd-server in case it accepted the clip" << std::endl;
        stop_server();
        return ErrorResponse::from_exception(
            BackendException(server_name_, "video generation canceled", 499));
    }
    const json* handle = &accepted;
    if (accepted.contains("error") && accepted["error"].is_object()) {
        const json& err = accepted["error"];
        if (err.value("status_code", 0) == 202 && err.contains("details") &&
            err["details"].is_object() && err["details"].contains("response")) {
            handle = &err["details"]["response"];
        } else {
            return accepted;
        }
    }

    const std::string poll_url = handle->value("poll_url", std::string());
    if (poll_url.empty()) {
        // Some builds may answer synchronously; pass that straight through.
        return *handle;
    }

    // sd-server only cancels a job that is still queued: once frames are being
    // produced it answers 409 and keeps the GPU busy. Stopping the process is the
    // only way to free it, and returning after the stop keeps the job from
    // reporting canceled while the clip is still running. stop_server() rather
    // than a watchdog reset, which the router would answer by reloading and
    // replaying the canceled request; the next request reloads the model instead.
    // Both calls answer at once from a healthy sd-server, so a short timeout
    // only cuts off a stalled one; the global 300 s default would hold a cancel
    // or a shutdown for that long.
    static constexpr long kBackendCallTimeoutSeconds = 5;

    auto cancel_backend_job = [this, &poll_url]() {
        json reply;
        try {
            reply = forward_request(poll_url + "/cancel", json::object(),
                                    kBackendCallTimeoutSeconds);
        } catch (const std::exception& e) {
            reply = {{"error", {{"message", e.what()}}}};
        }
        if (!(reply.contains("error") && reply["error"].is_object())) {
            LOG(INFO, "SDServer") << "canceled backend video job " << poll_url << std::endl;
            return;
        }
        LOG(INFO, "SDServer") << "backend declined to cancel " << poll_url << ": "
                              << reply["error"].dump() << "; stopping sd-server" << std::endl;
        stop_server();
    };

    // No wall-clock deadline: a long clip legitimately runs for many minutes.
    // Give up when the caller cancels, or when the backend dies, which
    // is_backend_alive() catches via forward_get_request.
    constexpr int kMaxFailedPolls = 5;
    int failed_polls = 0;
    while (true) {
        if (cancel && cancel->load()) {
            cancel_backend_job();
            return ErrorResponse::from_exception(
                BackendException(server_name_, "video generation canceled", 499));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        json status = forward_get_request(poll_url, kBackendCallTimeoutSeconds);
        // A job payload always carries a string "status"; anything else is a
        // transport/backend error envelope from forward_get_request. Checking
        // for a "status" field rather than for "error" matters: the job payload
        // itself always has an "error" key, null while the job is healthy.
        if (!status.contains("status") || !status["status"].is_string()) {
            // A dead backend is left to the router, which reloads it and retries.
            if (!is_backend_alive()) {
                return status;
            }
            if (++failed_polls < kMaxFailedPolls) {
                continue;
            }
            // Failing the job while sd-server may still be generating would free the
            // slot with the GPU still busy, the same mismatch a refused cancel causes.
            LOG(WARNING, "SDServer") << "lost track of video job " << poll_url << " after "
                                     << failed_polls << " failed polls: " << status.dump()
                                     << "; stopping sd-server" << std::endl;
            stop_server();
            return status;
        }
        failed_polls = 0;
        const std::string state = status.value("status", std::string());
        if (state == "queued" || state == "generating") {
            if (progress && status.contains("progress") && status["progress"].is_object()) {
                const json& reported = status["progress"];
                auto count = [&](const char* key) {
                    return reported.contains(key) && reported[key].is_number_integer() ? reported[key] : json(nullptr);
                };
                const bool named = reported.contains("stage") && reported["stage"].is_string();
                progress({{"stage", named ? reported["stage"].get<std::string>() : std::string()},
                          {"completed", count("completed")},
                          {"total", count("total")}});
            }
            continue;
        }
        if (!status.value("error", json()).is_null()) {
            return ErrorResponse::from_exception(
                BackendException(server_name_, status["error"].dump(), 500));
        }
        if (status.contains("result") && !status["result"].is_null()) {
            return status["result"];
        }
        return status;
    }
}

json SDServer::image_edits(const json& request) {
    // Use sd-server's /v1/images/edits endpoint (EDIT mode).
    // Images are placed into ref_images, which works well with editing models
    // like Qwen-Edit and Flux Klein 4b/9b.
    // The endpoint expects multipart/form-data (like the OpenAI API).

    json extra_args = build_extra_args(request);

    std::string prompt = request.value("prompt", "");
    prompt += " <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";

    std::vector<MultipartField> fields;
    fields.push_back({"prompt", prompt, "", ""});
    fields.push_back({"n", std::to_string(request.value("n", 1)), "", ""});
    std::string size = resolve_size(request);
    if (!size.empty()) {
        fields.push_back({"size", size, "", ""});
    }

    if (request.contains("image_files") && request["image_files"].is_array()
        && !request["image_files"].empty()) {
        // A repeated multipart image[] is one reference, in its upload order.
        for (const auto& image : request["image_files"]) {
            std::string image_binary = JsonUtils::base64_decode(
                image.at("data").get<std::string>());
            std::string filename = image.value("filename", std::string("image.png"));
            std::string mime = image.value("content_type", std::string("application/octet-stream"));
            fields.push_back({"image[]", image_binary,
                              filename.empty() ? "image.png" : filename,
                              mime.empty() ? "application/octet-stream" : mime});
        }
    } else if (request.contains("image_data")) {
        // Backward compatibility for direct single-image requests.
        std::string image_binary = JsonUtils::base64_decode(
            request["image_data"].get<std::string>());
        fields.push_back({"image[]", image_binary,
                          request.value("image_filename", std::string("image.png")),
                          request.value("image_content_type", std::string("image/png"))});
    }
    if (request.contains("mask_data")) {
        std::string mask_binary = JsonUtils::base64_decode(
            request["mask_data"].get<std::string>());
        fields.push_back({"mask", mask_binary, "mask.png", "image/png"});
    }

    LOG(DEBUG, "SDServer") << "Forwarding image edits to /v1/images/edits (multipart)"
                  << " prompt=" << prompt
                  << " n=" << request.value("n", 1)
                  << " size=" << size
                  << std::endl;

    return forward_multipart_request("/v1/images/edits", fields);
}

json SDServer::image_variations(const json& request) {
    // The official OpenAI variations API does not take a prompt parameter,
    // but sd-server's /v1/images/edits implementation requires one. We therefore
    // send a synthetic "variation" prompt that embeds inference parameters so
    // the subprocess behaves consistently with our recipe_options defaults.
    json extra_args = build_extra_args(request, /*include_flow_shift=*/false);

    std::string prompt = "variation <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";

    std::vector<MultipartField> fields;
    fields.push_back({"prompt", prompt, "", ""});
    fields.push_back({"n", std::to_string(request.value("n", 1)), "", ""});
    std::string size = resolve_size(request);
    if (!size.empty()) {
        fields.push_back({"size", size, "", ""});
    }

    if (request.contains("image_data")) {
        std::string image_binary = JsonUtils::base64_decode(
            request["image_data"].get<std::string>());
        fields.push_back({"image[]", image_binary, "image.png", "image/png"});
    }

    LOG(DEBUG, "SDServer") << "Forwarding image variations to /v1/images/edits (multipart)"
                  << " prompt=variation"
                  << " n=" << request.value("n", 1)
                  << " size=" << size
                  << std::endl;

    return forward_multipart_request("/v1/images/edits", fields);
}

std::string SDServer::upscale_via_cli(
    const std::string& b64_image,
    const std::string& upscale_model_path,
    double /* upscale_factor */) {

    std::string backend;
    if (auto* cfg = RuntimeConfig::global()) {
        json recipe_opts = cfg->recipe_options("");
        if (recipe_opts.contains("sd-cpp_backend") &&
            recipe_opts["sd-cpp_backend"].is_string()) {
            backend = recipe_opts["sd-cpp_backend"].get<std::string>();
        }
    }
    if (backend.empty()) {
        auto supported = SystemInfo::get_supported_backends("sd-cpp");
        backend = supported.backends.empty() ? "cpu" : supported.backends[0];
    }

    std::string exe_dir = BackendUtils::get_backend_binary_path(*sdcpp::spec(), backend);
    std::filesystem::path cli_exe = std::filesystem::path(exe_dir).parent_path() /
#ifdef _WIN32
        "sd-cli.exe";
#else
        "sd-cli";
#endif

    if (!fs::exists(cli_exe)) {
        LOG(ERROR, "SDServer") << "sd-cli binary not found at: "
            << cli_exe.string() << std::endl;
        return "";
    }

    std::string resolved_backend = backend;
    if (backend == "rocm") {
        std::string channel = "stable";
        if (auto* cfg = RuntimeConfig::global()) {
            channel = cfg->rocm_channel_for_recipe("sd-cpp");
        }
        resolved_backend = "rocm-" + channel;
    }
    std::vector<std::pair<std::string, std::string>> env_vars =
        sdcpp_launch_env(resolved_backend, cli_exe.string()).env;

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
        suffix << "sd-upscale-" << nonce << "-" << std::hex << dis(rd);
        fs::path candidate = runtime_base / suffix.str();

        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            temp_dir = candidate;
            break;
        }
    }

    if (temp_dir.empty()) {
        LOG(ERROR, "SDServer") << "Failed to create temporary directory for upscale" << std::endl;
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

    std::vector<std::string> cli_args = {
        "-M", "upscale",
        "--upscale-model", upscale_model_path,
        "-i", input_path.string(),
        "-o", output_path.string()
    };

    // inherit_output = true so subprocess stderr/stdout is visible in server
    // logs for debugging failed upscale operations
    auto proc = ProcessManager::start_process(
        cli_exe.string(), cli_args, "", true, false, env_vars);

    int exit_code = ProcessManager::wait_for_exit(proc, 300);

    std::string result;
    if (exit_code == 0 && fs::exists(output_path)) {
        std::ifstream in(output_path, std::ios::binary);
        std::string upscaled_data(
            (std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>());
        result = JsonUtils::base64_encode(upscaled_data);
        LOG(INFO, "SDServer") << "ESRGAN upscale complete ("
            << raw.size() << " -> " << upscaled_data.size() << " bytes)" << std::endl;
    } else {
        LOG(WARNING, "SDServer") << "ESRGAN upscale failed (exit code: "
            << exit_code << ", model: " << upscale_model_path
            << ", cli: " << cli_exe.string() << ")" << std::endl;
    }

    return result;
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace sdcpp {

class SDCppOps final : public BackendOps {
public:
    std::optional<std::vector<std::pair<std::string, std::string>>> runtime_devices(
        const std::string& backend) const override {
        if (backend != "rocm" && backend != "vulkan") return std::nullopt;
        return SDServer::list_devices(backend);
    }
};

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<SDServer>(ctx);
}

const BackendSpec* spec() { return make_spec<SDServer>(descriptor); }
const BackendOps* ops() { return single_ops<SDCppOps>(); }
}  // namespace sdcpp
}  // namespace backends
}  // namespace lemon
