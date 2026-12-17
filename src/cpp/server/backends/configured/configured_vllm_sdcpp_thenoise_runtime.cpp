#include "configured_vllm_sdcpp_thenoise_runtime_internal.h"

#include "lemon/backend_manager.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/thenoise/thenoise_bundle.h"
#include "lemon/backends/thenoise/thenoise_server.h"
#include "lemon/backends/vllm/vllm_arg_resolver.h"
#include "lemon/error_types.h"
#include "lemon/model_manager.h"
#include "lemon/models/registry_types.h"
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/aixlog.hpp"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/wrapped_server.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace lemon::backends::runtime {
namespace {

namespace fs = std::filesystem;
using namespace lemon::utils;

int generate_random_seed() {
    return static_cast<int>(std::random_device{}() & 0x7fffffffU);
}

std::string registry_repo_id_from_checkpoint(const std::string& checkpoint) {
    const auto sep = checkpoint.find(':');
    return sep == std::string::npos ? checkpoint : checkpoint.substr(0, sep);
}

std::string parse_quant_method(const std::string& config_json) {
    try {
        const json j = json::parse(config_json);
        if (j.contains("quantization_config")) {
            const auto& qc = j["quantization_config"];
            if (qc.contains("quant_method") && qc["quant_method"].is_string()) {
                return qc["quant_method"].get<std::string>();
            }
        }
    } catch (const std::exception&) {
    }
    return "";
}

void copy_if_present(json& target, const json& source, const char* key) {
    if (source.contains(key)) target[key] = source[key];
}

void merge_chat_template_kwarg(json& target, const json& source, const char* key) {
    if (!source.contains(key)) return;
    if (!target.contains("chat_template_kwargs")) target["chat_template_kwargs"] = json::object();
    if (target["chat_template_kwargs"].is_object() && !target["chat_template_kwargs"].contains(key)) {
        target["chat_template_kwargs"][key] = source[key];
    }
}

void add_reasoning_effort_template_kwargs(json& target, const json& source) {
    merge_chat_template_kwarg(target, source, "reasoning_effort");
    if (!source.contains("reasoning_effort") || !source["reasoning_effort"].is_string() ||
        !target["chat_template_kwargs"].is_object() ||
        target["chat_template_kwargs"].contains("enable_thinking")) {
        return;
    }
    target["chat_template_kwargs"]["enable_thinking"] =
        source["reasoning_effort"].get<std::string>() != "none";
}

void backup_invalid_vllm_model_config(const std::string& config_path) {
    fs::path backup_path = path_from_utf8(config_path);
    backup_path += ".corrupted";
    std::error_code ec;
    fs::rename(path_from_utf8(config_path), backup_path, ec);
    if (!ec) {
        LOG(WARNING, "vLLM") << "Renamed invalid vLLM model config to "
                             << path_to_utf8(backup_path) << std::endl;
    }
}

json load_vllm_model_config(const std::string& config_path,
                            const std::string& model_name,
                            const std::string& model_id) {
    const std::string fallback_message = "; continuing with user vllm_args only";
    if (!fs::exists(path_from_utf8(config_path))) {
        LOG(WARNING, "vLLM") << "vLLM model config not found at "
                             << config_path << fallback_message << std::endl;
        return json::object();
    }
    json config;
    try {
        config = JsonUtils::load_from_file(config_path);
    } catch (const std::exception& e) {
        LOG(WARNING, "vLLM") << "Ignoring unreadable vLLM model config at "
                             << config_path << ": " << e.what()
                             << fallback_message << std::endl;
        backup_invalid_vllm_model_config(config_path);
        return json::object();
    }
    try {
        (void)resolve_vllm_args(model_name, model_id, config, "");
    } catch (const std::exception& e) {
        LOG(WARNING, "vLLM") << "Ignoring invalid vLLM model config at "
                             << config_path << ": " << e.what()
                             << fallback_message << std::endl;
        backup_invalid_vllm_model_config(config_path);
        return json::object();
    }
    return config;
}

std::string detect_quant_method(const std::string& repo_id,
                                const fs::path& local_snapshot,
                                RegistryId registry_source,
                                const fs::path& cache_root) {
    if (!local_snapshot.empty()) {
        const fs::path cfg = local_snapshot / "config.json";
        if (fs::exists(cfg)) {
            std::ifstream f(cfg);
            std::stringstream buf;
            buf << f.rdbuf();
            const std::string result = parse_quant_method(buf.str());
            if (!result.empty()) return result;
        }
    }
    const models::RegistryDescriptor* descriptor = models::descriptor_for(registry_source);
    if (descriptor == nullptr || descriptor->endpoint_default.empty()) return "";
    if (!cache_root.empty()) {
        const fs::path snapshots = cache_root /
            hf_cache::repo_id_to_cache_dir_name(repo_id, registry_source.str()) / "snapshots";
        if (fs::exists(snapshots)) {
            for (const auto& entry : fs::directory_iterator(snapshots)) {
                if (!entry.is_directory()) continue;
                const fs::path cfg = entry.path() / "config.json";
                if (!fs::exists(cfg)) continue;
                std::ifstream f(cfg);
                std::stringstream buf;
                buf << f.rdbuf();
                const std::string result = parse_quant_method(buf.str());
                if (!result.empty()) return result;
            }
        }
    }
    const std::string url = descriptor->endpoint_default + "/" + repo_id + "/resolve/" +
                            descriptor->default_revision + "/config.json";
    const auto resp = HttpClient::get(url);
    if (resp.status_code == 200) return parse_quant_method(resp.body);
    LOG(DEBUG, "vLLM") << "Could not fetch config.json for " << repo_id
                       << " (http " << resp.status_code << "); skipping quant detection" << std::endl;
    return "";
}

std::string with_prepended_pythonpath(const fs::path& dir) {
    const char* current = std::getenv("PYTHONPATH");
    return dir.string() + ((current && current[0] != '\0') ? std::string(":") + current : "");
}

fs::path create_runtime_temp_dir(const std::string& prefix) {
    const fs::path runtime_base = path_from_utf8(get_runtime_dir());
    std::random_device rd;
    std::uniform_int_distribution<unsigned int> dis(0, 0xFFFFFF);
    std::error_code ec;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto nonce = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::ostringstream suffix;
        suffix << prefix << nonce << "-" << std::hex << dis(rd);
        fs::path candidate = runtime_base / suffix.str();
        ec.clear();
        if (fs::create_directory(candidate, ec)) return candidate;
    }
    return {};
}

fs::path write_vllm_rocm_startup_shim() {
    fs::path dir = create_runtime_temp_dir("vllm-rocm-shim-");
    if (dir.empty()) {
        throw std::runtime_error("Failed to create temporary directory for vLLM ROCm startup shim");
    }
    const fs::path file = dir / "sitecustomize.py";
    std::ofstream out(file, std::ios::trunc);
    if (!out.is_open()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        throw std::runtime_error("Unable to write vLLM ROCm startup shim: " + file.string());
    }
    out << R"PY(# Auto-generated by Lemonade for the vLLM ROCm backend.
import sys

try:
    import vllm.utils.import_utils as _vllm_import_utils

    def _disabled_import_pynvml():
        raise ModuleNotFoundError(
            "vLLM NVML probe disabled by Lemonade for the ROCm backend"
        )

    _vllm_import_utils.import_pynvml = _disabled_import_pynvml
except (ImportError, AttributeError) as exc:
    print(
        f"Lemonade warning: unable to disable vLLM NVML probe: {exc}",
        file=sys.stderr,
    )
)PY";
    if (!out.good()) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        throw std::runtime_error("Failed to write vLLM ROCm startup shim: " + file.string());
    }
    return dir;
}

bool host_c_toolchain_missing() {
#ifdef __linux__
    auto has = [](const char* name) {
        for (const char* dir : {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib"}) {
            std::error_code ec;
            if (fs::exists(fs::path(dir) / name, ec)) return true;
        }
        return false;
    };
    return !has("crti.o") || !has("libgomp.so.1");
#else
    return false;
#endif
}

std::string registry_protocol(const RegistryId& source) {
    const models::RegistryDescriptor* descriptor = models::descriptor_for(source);
    return descriptor != nullptr ? descriptor->download_protocol : std::string();
}

bool is_rocm_sdcpp_backend(const std::string& backend) {
    return backend == "rocm" || backend == "rocm-stable";
}

std::string resolve_sdcpp_backend(const std::string& backend, const std::string& rocm_fallback = "stable") {
    if (backend == "rocm") {
        std::string channel = "stable";
        if (const auto* cfg = RuntimeConfig::global()) channel = cfg->rocm_channel();
        if (channel == "nightly" && !rocm_fallback.empty()) channel = rocm_fallback;
        return "rocm-" + channel;
    }
    return backend;
}

struct SdLaunchEnv {
    std::string program;
    std::string working_dir;
    std::vector<std::pair<std::string, std::string>> env;
};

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
        const std::string rocm_arch = SystemInfo::get_rocm_arch();
        if (!rocm_arch.empty()) {
            const std::string therock_dirs = BackendUtils::join_runtime_dirs(
                BackendUtils::get_therock_lib_paths(rocm_arch));
            if (!therock_dirs.empty()) lib_path = therock_dirs + ":" + lib_path;
        }
    }
    const char* existing_ld_path = std::getenv("LD_LIBRARY_PATH");
    if (existing_ld_path && std::strlen(existing_ld_path) > 0) {
        lib_path = lib_path + ":" + std::string(existing_ld_path);
    }
    env_vars.push_back({"LD_LIBRARY_PATH", lib_path});
    LOG(DEBUG, "SDServer") << "Setting LD_LIBRARY_PATH=" << lib_path << std::endl;
#else
    if (is_rocm_sdcpp_backend(resolved_backend)) {
        std::string new_path = path_to_utf8(exe_dir);
        if (resolved_backend == "rocm-stable") {
            const std::string rocm_arch = SystemInfo::get_rocm_arch();
            if (!rocm_arch.empty()) {
                const std::vector<std::string> therock_dirs = BackendUtils::get_therock_lib_paths(rocm_arch);
                if (!therock_dirs.empty() && !therock_dirs.front().empty()) {
                    for (auto it = therock_dirs.rbegin(); it != therock_dirs.rend(); ++it) {
                        new_path = *it + ";" + new_path;
                    }
                    BackendUtils::stage_therock_hip_runtime(rocm_arch, exe_dir);
                }
            }
        }
        const char* existing_path = std::getenv("PATH");
        if (existing_path && std::strlen(existing_path) > 0) new_path = new_path + ";" + std::string(existing_path);
        env_vars.push_back({"PATH", new_path});
    } else if (resolved_backend == "cuda") {
        std::string new_path = path_to_utf8(exe_dir);
        const char* existing_path = std::getenv("PATH");
        if (existing_path && std::strlen(existing_path) > 0) new_path += ";" + std::string(existing_path);
        env_vars.push_back({"PATH", new_path});
    }
#endif

    launch.program = exe_path;
#ifdef _WIN32
    launch.program = path_to_utf8(executable_path);
    launch.working_dir = path_to_utf8(executable_path.parent_path());
#endif
    return launch;
}

struct DeviceProbe {
    std::vector<std::pair<std::string, std::string>> devices;
    std::string error;
};

std::vector<std::pair<std::string, std::string>> probe_sdcpp_devices(
    const std::string& resolved_backend,
    const std::string& exe_path,
    const std::string& flag = "--list-devices") {
    static std::mutex cache_mutex;
    static std::map<std::string, DeviceProbe> cache;

    std::error_code ec;
    const auto mtime = fs::last_write_time(path_from_utf8(exe_path), ec);
    const std::string key = exe_path + "|" + flag + "|" +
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
        const int rc = ProcessManager::run_process_with_output(
            launch.program, {flag},
            [&output](const std::string& line) { output += line + "\n"; return true; },
            launch.working_dir, 60, false, launch.env);
        if (rc != 0) {
            probe.error = "sd-server " + flag + " failed with exit code " + std::to_string(rc);
        } else {
            probe.devices = BackendUtils::parse_ggml_device_list(output);
        }
    } catch (const std::exception& e) {
        probe.error = std::string("sd-server ") + flag + " failed: " + e.what();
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

#ifdef _WIN32
bool create_private_job_directory(const fs::path& dir) {
    const auto fail = [&](DWORD code) {
        return fs::filesystem_error("Could not create a private TheNoise job cache", dir,
                                    std::error_code(static_cast<int>(code), std::system_category()));
    };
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

class PrivateJobCacheProcess final : public NativeProcess {
public:
    explicit PrivateJobCacheProcess(ProcessOutput output) : NativeProcess(output) {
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

    ~PrivateJobCacheProcess() override {
        stop();
        std::error_code ec;
        fs::remove_all(cache_dir_, ec);
        if (ec) {
            LOG(WARNING, "TheNoise") << "Could not remove job cache: " << ec.message() << std::endl;
        }
    }

    std::string cache_dir() const { return path_to_utf8(cache_dir_); }

private:
    fs::path cache_dir_;
};

json split_lora_specs(const std::string& specs) {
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

#ifdef _WIN32
void launch_bundled_python(std::string& exe_path,
                           std::vector<std::string>& args,
                           std::vector<std::pair<std::string, std::string>>& env_vars,
                           const std::string& backend) {
    const thenoise_bundle::Launch launch = thenoise_bundle::make_launch(
        exe_path, get_environment_variable_utf8("PATH"), backend);
    exe_path = launch.executable;
    args.insert(args.begin(), launch.args.begin(), launch.args.end());
    env_vars = launch.env_vars;
}
#endif

std::string resolve_size_for(const RecipeOptions& options, const json& request) {
    if (request.contains("size") && request["size"].is_string()) {
        return request["size"].get<std::string>();
    }
    if (request.contains("width") && request.contains("height") &&
        request["width"].is_number_integer() && request["height"].is_number_integer()) {
        return std::to_string(request["width"].get<int>()) + "x"
             + std::to_string(request["height"].get<int>());
    }
    const auto w = options.stored_int_option("width");
    const auto h = options.stored_int_option("height");
    if (!w || !h || *w <= 0 || *h <= 0) return "";
    return std::to_string(*w) + "x" + std::to_string(*h);
}

json build_sdcpp_extra_args(const RecipeOptions& options, const json& request, bool include_flow_shift) {
    json extra_args;
    json sample_params = json::object();
    json guidance = json::object();

    auto resolve_int = [&](const std::string& key, int fallback) -> int {
        if (request.contains(key) && request[key].is_number_integer()) return request[key].get<int>();
        return fallback;
    };
    auto resolve_string = [&](const std::string& key, const std::string& fallback) -> std::string {
        if (request.contains(key) && request[key].is_string()) return request[key].get<std::string>();
        return fallback;
    };
    const int steps = resolve_int("steps", options.stored_int_option("steps").value_or(0));
    if (steps > 0) sample_params["sample_steps"] = steps;

    if (request.contains("cfg_scale") && request["cfg_scale"].is_number()) {
        guidance["txt_cfg"] = request["cfg_scale"].get<float>();
    } else if (const auto cfg = options.stored_number_option("cfg_scale")) {
        guidance["txt_cfg"] = static_cast<float>(*cfg);
    }

    const std::string opt_method = options.has_option("sampling_method")
        ? options.string_option("sampling_method").value_or("") : "";
    const std::string sample_method = resolve_string("sample_method", opt_method);
    if (!sample_method.empty()) sample_params["sample_method"] = sample_method;

    if (include_flow_shift) {
        if (request.contains("flow_shift") && request["flow_shift"].is_number()) {
            sample_params["flow_shift"] = request["flow_shift"].get<float>();
        } else if (const auto shift = options.stored_number_option("flow_shift")) {
            sample_params["flow_shift"] = static_cast<float>(*shift);
        }
    }

    if (!guidance.empty()) sample_params["guidance"] = guidance;
    if (!sample_params.empty()) extra_args["sample_params"] = sample_params;

    if (request.contains("seed") && request["seed"].is_number_integer()) {
        const int seed = request["seed"].get<int>();
        extra_args["seed"] = seed >= 0 ? seed : generate_random_seed();
    }
    return extra_args;
}

json build_thenoise_request(const ServerBridge& bridge, const std::string& kind, const json& request) {
    json body = json::object();
    const auto& options = bridge.recipe_options;
    const auto supplied = [&](const char* key) {
        return request.contains(key) && !request[key].is_null();
    };

    if (supplied("prompt")) body["prompt"] = request["prompt"];
    if (supplied("negative_prompt")) {
        body["negative_prompt"] = request["negative_prompt"];
    } else if (auto stored = options.string_option("negative_prompt"); stored && !stored->empty()) {
        body["negative_prompt"] = *stored;
    }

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
        } else if (auto w = options.stored_int_option("width"); w && *w > 0) {
            body["width"] = *w;
        }
        if (supplied("height") && request["height"].is_number_integer()) {
            body["height"] = request["height"];
        } else if (auto h = options.stored_int_option("height"); h && *h > 0) {
            body["height"] = *h;
        }
    }

    if (supplied("steps") && request["steps"].is_number_integer()) {
        body["steps"] = request["steps"];
    } else if (auto steps = options.stored_int_option("steps"); steps && *steps > 0) {
        body["steps"] = *steps;
    }

    if (supplied("cfg_scale") && request["cfg_scale"].is_number()) {
        body["guidance_scale"] = request["cfg_scale"];
    } else if (auto cfg = options.stored_number_option("cfg_scale"); cfg && *cfg >= 0.0) {
        body["guidance_scale"] = *cfg;
    }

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

    if (supplied("sampler") && request["sampler"].is_string() &&
        !request["sampler"].get_ref<const std::string&>().empty()) {
        body["sampler"] = request["sampler"];
    } else if (supplied("sampling_method") && request["sampling_method"].is_string() &&
               !request["sampling_method"].get_ref<const std::string&>().empty()) {
        body["sampler"] = request["sampling_method"];
    } else if (auto sampler = options.string_option("sampler"); sampler && !sampler->empty()) {
        body["sampler"] = *sampler;
    }

    if (supplied("flow_shift") && request["flow_shift"].is_number()) {
        body["flow_shift"] = request["flow_shift"];
    } else if (auto shift = options.stored_number_option("flow_shift"); shift && *shift != 0.0) {
        body["flow_shift"] = *shift;
    }

    if (kind == "video") {
        if (supplied("fps") && request["fps"].is_number_integer()) {
            body["fps"] = request["fps"];
        } else if (auto fps = options.stored_int_option("fps"); fps && *fps > 0) {
            body["fps"] = *fps;
        }
        if (supplied("video_frames") && request["video_frames"].is_number_integer()) {
            body["frames"] = request["video_frames"];
        } else if (!supplied("duration")) {
            if (auto frames = options.stored_int_option("video_frames"); frames && *frames > 0) {
                body["frames"] = *frames;
            }
        }
    }

    if (kind == "mesh") {
        if (supplied("octree_resolution") && request["octree_resolution"].is_number_integer()) {
            body["octree_resolution"] = request["octree_resolution"];
        } else if (auto octree = options.stored_int_option("octree_resolution"); octree && *octree != 0) {
            body["octree_resolution"] = *octree;
        }
        if (supplied("triangles") && request["triangles"].is_number()) {
            body["triangles"] = request["triangles"];
        } else if (auto triangles = options.stored_number_option("triangles"); triangles) {
            body["triangles"] = *triangles;
        }
    }

    if (kind == "text2image" || kind == "edit") {
        if (supplied("qwen_vae_enhance") && request["qwen_vae_enhance"].is_boolean()) {
            body["qwen_vae_enhance"] = request["qwen_vae_enhance"];
        } else if (options.bool_option("qwen_vae_enhance").value_or(false)) {
            body["qwen_vae_enhance"] = true;
        }
        for (const char* key : {"film_grain", "sharpening"}) {
            if (supplied(key) && request[key].is_number()) {
                body[key] = request[key];
            } else if (auto stored = options.number_option(key); stored && *stored > 0.0) {
                body[key] = *stored;
            }
        }
    }

    if (supplied("upscale")) body["upscale"] = request["upscale"];

    if (supplied("lora_specs")) {
        body["lora_specs"] = request["lora_specs"].is_string()
            ? split_lora_specs(request["lora_specs"].get<std::string>())
            : request["lora_specs"];
    } else if (auto specs = options.string_option("lora_specs"); specs && !specs->empty()) {
        body["lora_specs"] = split_lora_specs(*specs);
    }

    const auto optimization_list = [](const std::string& value) {
        return value == "none" ? json::array() : split_lora_specs(value);
    };
    if (supplied("optimizations")) {
        if (request["optimizations"].is_string()) {
            if (!request["optimizations"].get_ref<const std::string&>().empty()) {
                body["optimizations"] = optimization_list(request["optimizations"].get<std::string>());
            }
        } else {
            body["optimizations"] = request["optimizations"];
        }
    } else if (auto stored = options.string_option("optimizations"); stored && !stored->empty()) {
        body["optimizations"] = optimization_list(*stored);
    }

    std::set<std::string> handled{
        "prompt", "negative_prompt", "width", "height", "size",
        "steps", "cfg_scale", "seed", "sampler",
        "sampling_method", "flow_shift", "lora_specs", "optimizations", "upscale",
        "model", "ctx_size", "n",
    };
    if (const auto* desc = descriptor_for("thenoise")) {
        for (const auto& opt : desc->options) {
            handled.insert(opt.name);
        }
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
    for (const auto& [key, value] : request.items()) {
        if (handled.count(key) || value.is_null()) continue;
        body[key] = value;
    }
    return body;
}

json thenoise_image_job(const ServerBridge& bridge, const std::string& kind, json body) {
    json status;
    HttpResponse content;
    auto result = thenoise_run_job(bridge, kind, body, WrappedServer::current_request_cancel_context(),
                                   status, content, 120, std::chrono::milliseconds::zero());
    if (!result.is_null()) return result;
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

long profile_readiness_timeout(const BackendDefinition& definition) {
    const auto& timeout = definition.records.at("launch").at("readiness").at("timeout");
    return timeout.is_number_integer() ? timeout.get<long>() : WrappedServer::kDefaultStartupTimeoutSeconds;
}

PreparedProfileLaunch prepare_vllm_launch(const ProfileLaunchRequest& req) {
    LOG(INFO, "vLLM") << "Loading model: " << req.model_name << std::endl;
    const std::string vllm_backend = req.options.get_option("vllm_backend");
    const std::string vllm_args = req.options.get_option("vllm_args");
    const int ctx_size = req.options.get_option("ctx_size");

    RuntimeConfig::validate_backend_choice("vllm", vllm_backend);
    const std::string resolved_backend = BackendManager::canonical_backend_name(req.spec.recipe, vllm_backend);
    req.backend_manager->install_backend(req.spec.recipe, resolved_backend);

    const std::string model_id = req.model_info.checkpoint();
    if (model_id.empty()) {
        throw std::runtime_error("Model checkpoint (registry ID) not found for: " + req.model_name);
    }

    const RegistryId registry_source = parse_remote_registry_source(req.model_info.registry_source);
    std::string model_target = model_id;
    fs::path active_snapshot;
    const fs::path cache_root = req.model_manager != nullptr
        ? path_from_utf8(req.model_manager->get_hf_cache_dir()) : fs::path();

    if (!req.ops.resolves_download_protocol(registry_protocol(registry_source))) {
        if (req.model_manager == nullptr) {
            throw std::runtime_error("Model manager is unavailable while resolving a local snapshot");
        }
        const std::string repo_id = registry_repo_id_from_checkpoint(model_id);
        const fs::path repo_cache = cache_root /
            hf_cache::repo_id_to_cache_dir_name(repo_id, req.model_info.registry_source);
        active_snapshot = hf_cache::active_snapshot_path(repo_cache);
        if (active_snapshot.empty() || !fs::exists(active_snapshot)) {
            throw std::runtime_error(
                "Local snapshot is not downloaded or refs/main is invalid for: " + req.model_name);
        }
        model_target = path_to_utf8(active_snapshot);
    }

    const std::string vllm_model_config_path = get_resource_path("resources/vllm_model_config.json");
    const json vllm_model_config = load_vllm_model_config(vllm_model_config_path, req.model_name, model_id);
    const VLLMArgResolution resolved_vllm_args = resolve_vllm_args(req.model_name, model_id, vllm_model_config, vllm_args);

    const int port = req.choose_port();
    const std::string executable = BackendUtils::get_backend_binary_path(req.spec, resolved_backend);

    std::vector<std::string> args = {
        "--model", model_target,
        "--port", std::to_string(port),
        "--host", "127.0.0.1",
        "--served-model-name", req.model_name,
    };

    const std::string rocm_arch = SystemInfo::get_rocm_arch();
    const DeviceClassLaunchPolicy launch_policy = device_class_launch_policy(
        rocm_arch, resolved_vllm_args.has_memory_budget_arg, resolved_vllm_args.has_enforce_eager);
    if (launch_policy.enforce_eager) args.push_back("--enforce-eager");
    args.push_back("--max-model-len");
    args.push_back(std::to_string(ctx_size));

    const std::string quant_method = detect_quant_method(
        registry_repo_id_from_checkpoint(model_id), active_snapshot, registry_source, cache_root);
    if (quant_method == "awq" && launch_policy.force_awq_kernel) {
        if (!resolved_vllm_args.has_quantization_arg) {
            args.push_back("--quantization");
            args.push_back("awq");
        }
        const bool effective_awq = !resolved_vllm_args.has_quantization_arg ||
                                   resolved_vllm_args.quantization_arg == "awq";
        if (effective_awq && !resolved_vllm_args.has_dtype_arg) {
            args.push_back("--dtype");
            args.push_back("float16");
        }
    }

    args.push_back("--enable-prefix-caching");
    if (launch_policy.cap_kv_cache) {
        args.push_back("--kv-cache-memory-bytes");
        args.push_back(kKvCacheCapArg);
        uint64_t free_bytes = 0;
        uint64_t total_bytes = 0;
        if (SystemInfo::get_rocm_device_memory(rocm_arch, free_bytes, total_bytes)) {
            const double utilization = shared_memory_gpu_utilization(free_bytes, total_bytes);
            if (utilization > 0.0) {
                std::ostringstream formatted;
                formatted << std::fixed << std::setprecision(2) << utilization;
                args.push_back("--gpu-memory-utilization");
                args.push_back(formatted.str());
            }
        }
    }

    if (!resolved_vllm_args.speculative_config.empty()) {
        args.push_back("--speculative-config");
        args.push_back(resolved_vllm_args.speculative_config);
    }
    if (!resolved_vllm_args.args.empty()) {
        args.insert(args.end(), resolved_vllm_args.args.begin(), resolved_vllm_args.args.end());
    }

    std::vector<std::pair<std::string, std::string>> env_vars;
    fs::path shim_dir;
    if (resolved_backend.rfind("rocm", 0) == 0) {
        shim_dir = write_vllm_rocm_startup_shim();
        env_vars.push_back({"PYTHONPATH", with_prepended_pythonpath(shim_dir)});
    }
    const auto& launch_env_set = req.definition.records.at("launch").at("environment").value("set", json::array());
    for (size_t i = 0; i < launch_env_set.size(); ++i) {
        env_vars.emplace_back(launch_env_set[i]["name"].get<std::string>(),
                              launch_env_set[i]["value"].get<std::string>());
    }

    PreparedProfileLaunch out;
    out.backend = vllm_backend;
    out.temp_dir = std::move(shim_dir);
    out.max_model_len = ctx_size;
    out.plan.command.program = executable;
    out.plan.command.args = std::move(args);
    out.plan.command.env = std::move(env_vars);
    out.plan.command.port = port;
    out.plan.command.ready_endpoint = req.definition.records.at("launch").at("readiness").at("path").get<std::string>();
    const bool inherit_output = (req.log_level == "info") || (req.log_level == "debug") || (req.log_level == "trace");
    out.plan.output = {inherit_output, true};
    out.plan.readiness_timeout_seconds = profile_readiness_timeout(req.definition);
    out.plan.watchdog_enabled = req.definition.records.at("launch").at("watchdog").at("policy") == "standard";
    return out;
}

PreparedProfileLaunch prepare_sdcpp_launch(const ProfileLaunchRequest& req) {
    LOG(INFO, "SDServer") << "Loading model: " << req.model_name << std::endl;
    std::string backend = req.options.string_option("sd-cpp_backend").value_or("");
    if (backend.empty()) {
        const auto supported = SystemInfo::get_supported_backends("sd-cpp");
        backend = supported.backends.empty() ? "cpu" : supported.backends[0];
    }
    const std::string resolved_backend = resolve_sdcpp_backend(backend);
    const std::string sdcpp_args = req.options.string_option("sdcpp_args").value_or("");
    const std::string selected_device = req.options.get_option("sd-cpp_device");

    RuntimeConfig::validate_backend_choice("sdcpp", backend);
    if (req.set_device) {
        const bool is_gpu = (backend == "rocm" || backend == "vulkan" || backend == "metal" || backend == "cuda");
        req.set_device(is_gpu ? DEVICE_GPU : DEVICE_CPU);
    }

    req.backend_manager->install_backend(req.spec.recipe, backend, false, nullptr, req.load_cancel_flag);

    const std::string model_path = req.model_info.resolved_path("main");
    const std::string llm_path = req.model_info.resolved_path("text_encoder");
    const std::string t5xxl_path = req.model_info.resolved_path("t5xxl");
    const std::string vae_path = req.model_info.resolved_path("vae");

    if (model_path.empty()) throw std::runtime_error("Model file not found for checkpoint: " + req.model_info.checkpoint());
    if (fs::is_directory(model_path)) throw std::runtime_error("Model path is a directory, not a file: " + model_path);
    if (!fs::exists(model_path)) throw std::runtime_error("Model file does not exist: " + model_path);

    const std::string exe_path = BackendUtils::get_backend_binary_path(req.spec, backend);
    const int port = req.choose_port();
    if (port == 0) throw std::runtime_error("Failed to find an available port");

    std::vector<std::string> args = {"--listen-port", std::to_string(port)};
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

    const bool is_debug = (req.log_level == "debug" || req.log_level == "trace");
    if (is_debug) args.push_back("-v");

    std::set<std::string> reserved_flags = {
        "-m", "--model", "--diffusion-model", "--llm", "--t5xxl", "--vae", "-v", "--listen-port"
    };
    const bool explicit_device = !selected_device.empty() && selected_device != "auto";
    if (explicit_device) reserved_flags.insert("--backend");

    std::vector<std::string> custom_args_vec;
    std::set<std::string> user_flags;
    if (!sdcpp_args.empty()) {
        const std::string err = validate_custom_args(sdcpp_args, reserved_flags);
        if (!err.empty()) throw std::invalid_argument("Invalid custom sd-server arguments:\n" + err);
        custom_args_vec = parse_custom_args(sdcpp_args);
        for (const auto& token : custom_args_vec) {
            if (token.rfind("--", 0) == 0 || (token.size() > 1 && token[0] == '-')) user_flags.insert(token);
        }
    }

    if (resolved_backend == "vulkan") {
        for (const char* flag : {"--vae-tiling", "--diffusion-fa"}) {
            if (user_flags.count(flag) == 0) args.push_back(flag);
        }
    }
    args.insert(args.end(), custom_args_vec.begin(), custom_args_vec.end());

    const SdLaunchEnv launch = sdcpp_launch_env(resolved_backend, exe_path);
    auto env_vars = launch.env;

    if (explicit_device && (resolved_backend == "vulkan" || is_rocm_sdcpp_backend(resolved_backend))) {
        const std::string prefix = resolved_backend == "vulkan" ? "vulkan" : "rocm";
        const std::string device = BackendUtils::ggml_device_for_selection(
            BackendUtils::resolve_gpu_selection(selected_device, resolved_backend), prefix,
            probe_sdcpp_devices(resolved_backend, exe_path));
        args.push_back("--backend");
        args.push_back(device);
    } else if (resolved_backend == "cuda") {
        BackendUtils::apply_accelerator_device_env_vars(env_vars, "SDServer",
                                                        resolved_backend, selected_device,
                                                        SystemInfo::get_cuda_arch());
    } else if (explicit_device && !is_rocm_sdcpp_backend(resolved_backend) &&
               resolved_backend != "vulkan" &&
               !(resolved_backend == "metal" && selected_device == "metal") &&
               !(resolved_backend == "cpu" && selected_device == "cpu")) {
        throw std::invalid_argument("Device '" + selected_device +
                                    "' is incompatible with sd.cpp backend '" + resolved_backend + "'");
    }

    PreparedProfileLaunch out;
    out.backend = backend;
    out.plan.command.program = launch.program;
    out.plan.command.args = std::move(args);
    out.plan.command.env = std::move(env_vars);
    out.plan.command.port = port;
    out.plan.command.ready_endpoint = req.definition.records.at("launch").at("readiness").at("path").get<std::string>();
    out.plan.working_directory = launch.working_dir;
    out.plan.output = {is_debug, false};
    out.plan.readiness_timeout_seconds = profile_readiness_timeout(req.definition);
    out.plan.watchdog_enabled = true;
    return out;
}

PreparedProfileLaunch prepare_thenoise_launch(const ProfileLaunchRequest& req) {
    LOG(INFO, "TheNoise") << "Loading model: " << req.model_name << std::endl;
    const std::string backend = resolve_thenoise_backend(req.options.get_option("thenoise_backend"));
    RuntimeConfig::validate_backend_choice("thenoise", backend);
    const std::string selected_device = req.options.get_option("thenoise_device");
    const std::string custom_args = req.options.string_option("thenoise_args").value_or("");
    const std::string args_error = utils::validate_custom_args(
        custom_args, thenoise::reserved_custom_arg_flags(), true);
    if (!args_error.empty()) {
        throw std::invalid_argument("Invalid custom thenoise arguments:\n" + args_error);
    }
    if (req.set_device) req.set_device(DEVICE_GPU);

    req.backend_manager->install_backend(req.spec.recipe, backend);

    const auto model_type = get_model_type_from_labels(req.model_info.labels);
    const bool is_mesh = model_type == ModelType::MESH;
    const std::string dit_path = req.model_info.resolved_path("main");
    const std::string vae_path = req.model_info.resolved_path("vae");
    const std::string text_encoder_path = req.model_info.resolved_path("text_encoder");

    if (dit_path.empty()) throw std::runtime_error("Model file not found for DiT checkpoint: " + req.model_info.checkpoint("main"));
    if (!fs::exists(fs::path(dit_path))) throw std::runtime_error("DiT model file does not exist: " + dit_path);
    const bool vae_required = (!is_mesh && model_type != ModelType::VIDEO) || !req.model_info.checkpoint("vae").empty();
    if ((vae_required || !vae_path.empty()) && (vae_path.empty() || !fs::exists(path_from_utf8(vae_path)))) {
        throw std::runtime_error("VAE model file not found: " + vae_path);
    }
    const bool text_encoder_required = !is_mesh || !req.model_info.checkpoint("text_encoder").empty();
    if ((text_encoder_required || !text_encoder_path.empty()) &&
        (text_encoder_path.empty() || !fs::exists(path_from_utf8(text_encoder_path)))) {
        throw std::runtime_error("Text encoder model file not found: " + text_encoder_path);
    }

    std::string exe_path = BackendUtils::get_backend_binary_path(req.spec, backend);
    const int port = req.choose_port();
    if (port == 0) throw std::runtime_error("Failed to find an available port");

    std::vector<std::string> args = {"serve", "--dit", dit_path};
    if (!text_encoder_path.empty()) args.insert(args.end(), {"--text-encoder", text_encoder_path});
    args.insert(args.end(), {"--host", "127.0.0.1", "--port", std::to_string(port)});
    if (!vae_path.empty()) args.insert(args.end(), {"--vae", vae_path});

    const std::pair<const char*, const char*> video_components[] = {
        {"dit_low", "--dit-low"},
        {"audio_vae", "--audio-vae"},
        {"spatial_upscaler", "--spatial-upscaler"},
        {"text_projection", "--text-projection"},
    };
    for (const auto& [role, flag] : video_components) {
        if (req.model_info.checkpoint(role).empty()) continue;
        const auto path = req.model_info.resolved_path(role);
        if (path.empty() || !fs::is_regular_file(path_from_utf8(path))) {
            throw std::runtime_error(std::string("TheNoise checkpoint '") + role +
                                     "' not found: " + req.model_info.checkpoint(role));
        }
        args.insert(args.end(), {flag, path});
    }

    if (const auto* cfg = RuntimeConfig::global()) {
        const std::string lora_dir = cfg->backend_string("thenoise", "lora_dir");
        const std::string upscaler_dir = cfg->backend_string("thenoise", "upscaler_dir");
        if (!lora_dir.empty()) args.insert(args.end(), {"--lora-dir", lora_dir});
        if (!upscaler_dir.empty()) args.insert(args.end(), {"--upscaler-dir", upscaler_dir});
    }

    const bool is_debug = (req.log_level == "debug" || req.log_level == "trace");
    auto process = std::make_unique<PrivateJobCacheProcess>(ProcessOutput{is_debug, false});
    args.insert(args.end(), {"--cache-dir", process->cache_dir()});

    if (!custom_args.empty()) {
        LOG(DEBUG, "TheNoise") << "Adding custom arguments: " << custom_args << std::endl;
        const std::vector<std::string> tokens = utils::parse_custom_args(custom_args);
        args.insert(args.end(), tokens.begin(), tokens.end());
    }

    std::vector<std::pair<std::string, std::string>> env_vars;
#ifdef _WIN32
    launch_bundled_python(exe_path, args, env_vars, backend);
#endif
    BackendUtils::apply_accelerator_device_env_vars(env_vars, "TheNoise", backend, selected_device);

    PreparedProfileLaunch out;
    out.backend = backend;
    out.custom_process = std::move(process);
    out.plan.command.program = exe_path;
    out.plan.command.args = std::move(args);
    out.plan.command.env = std::move(env_vars);
    out.plan.command.port = port;
    out.plan.command.ready_endpoint = req.definition.records.at("launch").at("readiness").at("path").get<std::string>();
    out.plan.output = {is_debug, false};
    out.plan.readiness_timeout_seconds = profile_readiness_timeout(req.definition);
    out.plan.watchdog_enabled = true;
    return out;
}

}  // namespace

std::map<std::string, nlohmann::json> parse_prometheus_metrics_text(
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& mappings) {
    std::map<std::string, nlohmann::json> attrs;
    std::istringstream stream(body);
    std::string line;
    while (std::getline(stream, line)) {
        for (const auto& [prom_key, span_key] : mappings) {
            if (line.rfind(prom_key, 0) == 0 &&
                (line.size() == prom_key.size() || line[prom_key.size()] == '{' ||
                 line[prom_key.size()] == ' ' || line[prom_key.size()] == '\t')) {
                const size_t last_space = line.find_last_of(" \t");
                if (last_space != std::string::npos) {
                    try {
                        attrs[span_key] = std::stod(line.substr(last_space + 1));
                    } catch (...) {}
                }
                break;
            }
        }
    }
    return attrs;
}

std::vector<std::pair<std::string, std::string>> probe_configured_runtime_devices(
    const BackendDefinition& definition,
    const std::string& backend) {
    const auto& rd = definition.records.at("runtime_devices");
    const std::string fallback = rd.value("rocm_channel_fallback", "");
    const std::string flag = rd.at("flag").get<std::string>();
    const auto* spec = spec_for(definition.recipe);
    if (!spec) return {};
    return probe_sdcpp_devices(resolve_sdcpp_backend(backend, fallback),
                               BackendUtils::get_backend_binary_path(*spec, backend), flag);
}

PreparedProfileLaunch prepare_profile_launch(const ProfileLaunchRequest& req) {
    const std::string profile = req.definition.records.at("launch").at("profile").get<std::string>();
    if (profile == "vllm_rocm") return prepare_vllm_launch(req);
    if (profile == "sdcpp") return prepare_sdcpp_launch(req);
    if (profile == "thenoise") return prepare_thenoise_launch(req);
    throw std::invalid_argument("Unknown launch profile: " + profile);
}

void cleanup_profile_temp_dir(std::filesystem::path& dir, const std::string& log_category) {
    if (dir.empty()) return;
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (ec) {
        LOG(WARNING, log_category.c_str()) << "Failed to remove startup temp directory: "
                                           << dir << " (" << ec.message() << ")" << std::endl;
    }
    dir.clear();
}

std::string append_startup_hints(const std::string& message, const std::vector<std::string>& hints) {
    std::string err = message;
    for (const auto& hint : hints) {
        if (hint == "gfx1151_cwsr" && needs_gfx1151_cwsr_fix()) {
            err += ". Your kernel may be missing the gfx1151 CWSR fix — "
                   "see https://lemonade-server.ai/gfx1151_linux.html";
        } else if (hint == "posix_c_toolchain" && host_c_toolchain_missing()) {
            err += ". vLLM needs the system C toolchain: install gcc "
                   "(e.g. 'sudo apt install gcc' or 'sudo dnf install gcc')";
        }
    }
    return err;
}

json fit_context_max_tokens(const RequestContextFit& fit,
                            const ServerBridge& bridge,
                            const json& request) {
    auto finalize = [&](const json& value) {
        return fit.legacy_max_tokens_alias ? JsonUtils::with_legacy_max_tokens_alias(value) : value;
    };
    if (bridge.max_model_len <= 0) return finalize(request);
    const bool has_mct = request.contains("max_completion_tokens") &&
        (request["max_completion_tokens"].is_number_integer() || request["max_completion_tokens"].is_number_unsigned());
    const bool has_mt = request.contains("max_tokens") &&
        (request["max_tokens"].is_number_integer() || request["max_tokens"].is_number_unsigned());
    if (!has_mct && !has_mt) return finalize(request);

    const int64_t requested = has_mct ? request["max_completion_tokens"].get<int64_t>()
                                      : request["max_tokens"].get<int64_t>();
    const int64_t preflight = std::min<int64_t>(fit.threshold, bridge.max_model_len);
    if (requested <= 0 || requested <= preflight) return finalize(request);

    json tok_req = {{"model", bridge.model_name}};
    if (request.contains("messages")) {
        tok_req["messages"] = request["messages"];
        for (const char* key : {"add_generation_prompt", "continue_final_message", "add_special_tokens",
                                "chat_template", "chat_template_kwargs", "media_io_kwargs",
                                "mm_processor_kwargs", "tools"}) {
            copy_if_present(tok_req, request, key);
        }
        merge_chat_template_kwarg(tok_req, request, "documents");
        add_reasoning_effort_template_kwargs(tok_req, request);
    } else if (request.contains("prompt")) {
        tok_req["prompt"] = request["prompt"];
        copy_if_present(tok_req, request, "add_special_tokens");
    } else {
        return finalize(request);
    }

    const json resp = bridge.forward_post(fit.tokenize_path, tok_req, 0);
    if (resp.contains("error")) return finalize(request);

    int64_t input_tokens = 0;
    if (resp.contains("count") && (resp["count"].is_number_integer() || resp["count"].is_number_unsigned())) {
        input_tokens = resp["count"].get<int64_t>();
    } else if (resp.contains("token_count") && (resp["token_count"].is_number_integer() || resp["token_count"].is_number_unsigned())) {
        input_tokens = resp["token_count"].get<int64_t>();
    } else if (resp.contains("tokens") && resp["tokens"].is_array()) {
        input_tokens = static_cast<int64_t>(resp["tokens"].size());
    } else if (resp.contains("token_ids") && resp["token_ids"].is_array()) {
        input_tokens = static_cast<int64_t>(resp["token_ids"].size());
    }
    if (input_tokens <= 0) return finalize(request);

    const int64_t available = bridge.max_model_len - input_tokens;
    if (available <= 0 || requested <= available) return finalize(request);

    json modified = request;
    if (has_mct) modified["max_completion_tokens"] = available;
    if (has_mt) modified["max_tokens"] = available;
    return finalize(modified);
}

json sdcpp_image_generations(const ServerBridge& bridge, const json& request) {
    json sd_request = request;
    const std::string size = resolve_size_for(bridge.recipe_options, sd_request);
    sd_request.erase("width");
    sd_request.erase("height");
    if (!size.empty()) sd_request["size"] = size;
    const json extra_args = build_sdcpp_extra_args(bridge.recipe_options, request, true);
    std::string prompt = sd_request.value("prompt", "");
    prompt += " <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";
    sd_request["prompt"] = prompt;
    return bridge.forward_post("/v1/images/generations", sd_request, HttpClient::kNoTimeout);
}

json sdcpp_image_edits(const ServerBridge& bridge, const json& request) {
    const json extra_args = build_sdcpp_extra_args(bridge.recipe_options, request, true);
    std::string prompt = request.value("prompt", "");
    prompt += " <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";

    std::vector<MultipartField> fields;
    fields.push_back({"prompt", prompt, "", ""});
    fields.push_back({"n", std::to_string(request.value("n", 1)), "", ""});
    const std::string size = resolve_size_for(bridge.recipe_options, request);
    if (!size.empty()) fields.push_back({"size", size, "", ""});

    if (request.contains("image_files") && request["image_files"].is_array() && !request["image_files"].empty()) {
        for (const auto& image : request["image_files"]) {
            const std::string bin = JsonUtils::base64_decode(image.at("data").get<std::string>());
            const std::string filename = image.value("filename", std::string("image.png"));
            const std::string mime = image.value("content_type", std::string("application/octet-stream"));
            fields.push_back({"image[]", bin, filename.empty() ? "image.png" : filename,
                              mime.empty() ? "application/octet-stream" : mime});
        }
    } else if (request.contains("image_data")) {
        const std::string bin = JsonUtils::base64_decode(request["image_data"].get<std::string>());
        fields.push_back({"image[]", bin,
                          request.value("image_filename", std::string("image.png")),
                          request.value("image_content_type", std::string("image/png"))});
    }
    if (request.contains("mask_data")) {
        const std::string bin = JsonUtils::base64_decode(request["mask_data"].get<std::string>());
        fields.push_back({"mask", bin, "mask.png", "image/png"});
    }
    return bridge.forward_multipart("/v1/images/edits", fields, HttpClient::kNoTimeout);
}

json sdcpp_image_variations(const ServerBridge& bridge, const OperationProgram& op, const json& request) {
    const json extra_args = build_sdcpp_extra_args(bridge.recipe_options, request, op.include_flow_shift);
    const std::string prefix = op.synthetic_prompt.empty() ? "variation" : op.synthetic_prompt;
    const std::string prompt = prefix + " <sd_cpp_extra_args>" + extra_args.dump() + "</sd_cpp_extra_args>";

    std::vector<MultipartField> fields;
    fields.push_back({"prompt", prompt, "", ""});
    fields.push_back({"n", std::to_string(request.value("n", 1)), "", ""});
    const std::string size = resolve_size_for(bridge.recipe_options, request);
    if (!size.empty()) fields.push_back({"size", size, "", ""});

    if (request.contains("image_data")) {
        const std::string bin = JsonUtils::base64_decode(request["image_data"].get<std::string>());
        fields.push_back({"image[]", bin, "image.png", "image/png"});
    }
    return bridge.forward_multipart(op.path, fields, HttpClient::kNoTimeout);
}

json sdcpp_video_generations(const ServerBridge& bridge, const json& request, std::atomic<bool>* cancel,
                             const IVideoServer::ProgressFn& progress) {
    if (request.contains("output_format") && request["output_format"] == "mp4") {
        return ErrorResponse::from_exception(
            InvalidRequestException("stable-diffusion.cpp video supports output_format webm, webp or avi"));
    }

    const auto& options = bridge.recipe_options;
    json body = json::object();
    body["prompt"] = request.value("prompt", std::string());
    if (request.contains("negative_prompt") && request["negative_prompt"].is_string()) {
        body["negative_prompt"] = request["negative_prompt"];
    }
    if (request.contains("image") && !request["image"].is_null()) body["init_image"] = request["image"];
    if (request.contains("reference_media") && !request["reference_media"].is_null()) {
        const auto& references = request["reference_media"];
        if (!references.is_array() || references.size() != 1 || !references[0].is_object() ||
            references[0].contains("frame") || !references[0].contains("media") || body.contains("init_image")) {
            return ErrorResponse::from_exception(InvalidRequestException(
                "stable-diffusion.cpp video takes one reference, without a frame or a first_frame"));
        }
        body["init_image"] = references[0]["media"];
    }
    if (request.contains("end_image") && !request["end_image"].is_null()) body["end_image"] = request["end_image"];
    if (request.contains("control_video") && !request["control_video"].is_null()) {
        body["control_video"] = request["control_video"];
    }
    if (request.contains("conditioning_strength") && request["conditioning_strength"].is_number()) {
        body["vace_strength"] = request["conditioning_strength"];
    }

    auto dimension = [&](const char* key) -> std::optional<int> {
        if (request.contains(key) && request[key].is_number_integer()) return request[key].get<int>();
        if (options.has_option(key)) {
            const json value = options.get_option(key);
            if (value.is_number() && value.get<int>() > 0) return value.get<int>();
        }
        return std::nullopt;
    };
    if (const auto w = dimension("width")) body["width"] = *w;
    if (const auto h = dimension("height")) body["height"] = *h;

    auto video_param = [&](const char* key) -> std::optional<int> {
        if (request.contains(key) && request[key].is_number_integer()) return request[key].get<int>();
        const json value = options.get_option(key);
        if (value.is_number() && value.get<int>() > 0) return value.get<int>();
        return std::nullopt;
    };
    const auto fps = video_param("fps");
    std::optional<int> frames;
    if (request.contains("video_frames") && request["video_frames"].is_number_integer()) {
        frames = request["video_frames"].get<int>();
    } else if (request.contains("duration") && request["duration"].is_number()) {
        const double wanted = request["duration"].get<double>() * fps.value_or(16);
        const double max_steps = static_cast<double>((std::numeric_limits<int>::max() - 1) / 4);
        const double steps = std::clamp(std::round((wanted - 1.0) / 4.0), 0.0, max_steps);
        frames = 4 * static_cast<int>(steps) + 1;
    } else {
        frames = video_param("video_frames");
    }
    if (frames) body["video_frames"] = *frames;
    if (fps) body["fps"] = *fps;
    if (request.contains("seed") && request["seed"].is_number_integer()) {
        const int64_t seed = request["seed"].get<int64_t>();
        body["seed"] = seed >= 0 ? seed : static_cast<int64_t>(generate_random_seed());
    }
    if (request.contains("output_format") && request["output_format"].is_string()) {
        body["output_format"] = request["output_format"];
    }

    json sample_params = json::object();
    auto sampling = [&](const char* req_key, const char* opt_key) -> std::optional<double> {
        if (request.contains(req_key) && request[req_key].is_number()) return request[req_key].get<double>();
        if (options.has_option(opt_key)) {
            const json value = options.get_option(opt_key);
            if (value.is_number()) return value.get<double>();
        }
        return std::nullopt;
    };
    if (const auto steps = sampling("steps", "steps")) {
        if (*steps >= 1 && *steps <= std::numeric_limits<int>::max()) {
            sample_params["sample_steps"] = static_cast<int>(*steps);
        }
    }
    if (const auto shift = sampling("flow_shift", "flow_shift")) sample_params["flow_shift"] = *shift;
    if (request.contains("sampling_method") && request["sampling_method"].is_string()) {
        sample_params["sample_method"] = request["sampling_method"];
    } else if (options.has_option("sampling_method")) {
        const json method = options.get_option("sampling_method");
        if (method.is_string()) sample_params["sample_method"] = method;
    }
    if (const auto cfg = sampling("cfg_scale", "cfg_scale")) {
        sample_params["guidance"] = json{{"txt_cfg", *cfg}};
    }
    if (!sample_params.empty()) body["sample_params"] = sample_params;

    if (cancel && cancel->load()) {
        return ErrorResponse::from_exception(
            BackendException(bridge.server_name, "video generation canceled", 499));
    }

    json accepted;
    {
        WrappedServer::RequestCancelScope cancel_scope(utils::RequestCancelToken{cancel, nullptr});
        accepted = bridge.forward_post("/sdcpp/v1/vid_gen", body, 0);
    }
    const bool submitted = !(accepted.contains("error") && accepted["error"].is_object() &&
                             accepted["error"].value("status_code", 0) != 202);
    if (cancel && cancel->load() && !submitted) {
        bridge.stop_server();
        return ErrorResponse::from_exception(
            BackendException(bridge.server_name, "video generation canceled", 499));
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
    if (poll_url.empty()) return *handle;

    static constexpr long kBackendCallTimeoutSeconds = 5;
    auto cancel_backend_job = [&]() {
        json reply;
        try {
            reply = bridge.forward_post(poll_url + "/cancel", json::object(), kBackendCallTimeoutSeconds);
        } catch (const std::exception& e) {
            reply = {{"error", {{"message", e.what()}}}};
        }
        if (!(reply.contains("error") && reply["error"].is_object())) return;
        bridge.stop_server();
    };

    constexpr int kMaxFailedPolls = 5;
    int failed_polls = 0;
    while (true) {
        if (cancel && cancel->load()) {
            cancel_backend_job();
            return ErrorResponse::from_exception(
                BackendException(bridge.server_name, "video generation canceled", 499));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        json status = bridge.forward_get(poll_url, kBackendCallTimeoutSeconds);
        if (!status.contains("status") || !status["status"].is_string()) {
            if (!bridge.is_alive()) return status;
            if (++failed_polls < kMaxFailedPolls) continue;
            bridge.stop_server();
            return status;
        }
        failed_polls = 0;
        const std::string state = status.value("status", std::string());
        if (state == "queued" || state == "generating") {
            if (progress && status.contains("progress") && status["progress"].is_object()) {
                const json& reported = status["progress"];
                const auto count = [&](const char* key) {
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
                BackendException(bridge.server_name, status["error"].dump(), 500));
        }
        if (status.contains("result") && !status["result"].is_null()) return status["result"];
        return status;
    }
}

json thenoise_run_job(const ServerBridge& bridge,
                      const std::string& kind,
                      const json& body,
                      const RequestCancelToken& cancel,
                      json& status,
                      HttpResponse& content,
                      long content_timeout,
                      std::chrono::milliseconds render_timeout,
                      std::chrono::milliseconds poll_interval,
                      const IVideoServer::ProgressFn& progress) {
    constexpr long control_timeout = 5;
    constexpr int max_control_failures = 3;
    const int max_poll_failures = kind == "mesh" ? 12 : max_control_failures;
    constexpr auto cancel_grace = std::chrono::minutes(5);
    const auto canceled = [&] { return cancel.cancelled(); };
    const auto error = [&](const std::string& message, int code = 0) {
        return BackendException("thenoise", message, code).to_json();
    };
    const auto canceled_result = [&](bool settled) {
        auto result = error(kind + " generation canceled", 499);
        if (settled) result["error"]["details"]["backend_job_settled"] = true;
        return result;
    };
    if (canceled()) return canceled_result(true);

    if (!bridge.is_alive()) return error("backend is not running");
    const auto scope = bridge.acquire_request_scope ? bridge.acquire_request_scope() : nullptr;
    const auto base = bridge.base_url();
    const auto pid = bridge.process_id();
    const auto same_backend = [&] {
        return bridge.is_alive() && bridge.process_id() == pid && bridge.base_url() == base;
    };
    const auto post = [&](const std::string& path, const json& payload, long timeout) {
        auto response = HttpClient::post(base + path, payload.dump(),
                                         {{"Content-Type", "application/json"}}, timeout,
                                         HttpSecurityPolicy::TrustedLoopback);
        bridge.note_activity();
        return response;
    };
    const auto get = [&](const std::string& path, long timeout, const RequestCancelToken& token = {}) {
        auto response = HttpClient::get(base + path, {}, timeout,
                                        HttpSecurityPolicy::TrustedLoopback, 0, token, false);
        bridge.note_activity();
        return response;
    };
    bool render_timed_out = false;
    const auto lost_job = [&](const std::string& message) {
        LOG(WARNING, "TheNoise") << kind << " job not safely settled: " << message << std::endl;
        bridge.stop_server();
        if (canceled()) return canceled_result(false);
        return error(message, render_timed_out ? 504 : 0);
    };

    const auto render_deadline = render_timeout.count() > 0
        ? std::chrono::steady_clock::now() + render_timeout
        : std::chrono::steady_clock::time_point::max();
    const bool image = kind == "text2image" || kind == "edit";
    const auto image_transport_timeout = [&](long cap) -> long {
        if (!image || render_timeout.count() <= 0) return cap;
        const auto remaining = std::chrono::ceil<std::chrono::seconds>(
            render_deadline - std::chrono::steady_clock::now()).count();
        return std::clamp<long>(static_cast<long>(remaining), 1, cap);
    };
    const auto submit_timeout = [&]() -> long {
        return kind == "video" ? control_timeout : image_transport_timeout(30);
    };

    std::string job_path;
    try {
        if (canceled()) return canceled_result(true);
        if (image && std::chrono::steady_clock::now() >= render_deadline) {
            return error(kind + " generation timed out", 504);
        }
        auto response = post("/jobs/" + kind, body, submit_timeout());
        while (image && response.status_code == 429 &&
               json::parse(response.body, nullptr, false) == json{{"error", "job queue is full"}}) {
            if (canceled()) return canceled_result(true);
            if (std::chrono::steady_clock::now() >= render_deadline) return error(kind + " job queue is full", 429);
            std::this_thread::sleep_for(poll_interval);
            if (canceled()) return canceled_result(true);
            if (std::chrono::steady_clock::now() >= render_deadline) return error(kind + " job queue is full", 429);
            if (!same_backend()) return error("backend is not running");
            response = post("/jobs/" + kind, body, submit_timeout());
        }
        if (response.status_code != 202) {
            const auto message = kind + " submission failed (HTTP " + std::to_string(response.status_code) + "): " + response.body;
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
            cancel_deadline = now + cancel_grace;
        }
        if (cancel_requested && !cancel_sent) {
            try {
                const auto response = post(job_path + "/cancel", json::object(), control_timeout);
                cancel_sent = response.status_code == 200 || response.status_code == 409;
            } catch (const std::exception&) {
            }
            if (!cancel_sent) ++cancel_failures;
        }
        try {
            const auto response = get(job_path, control_timeout);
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
                const json& reported = status["progress"];
                const auto counted = [&](const char* key) {
                    return reported.contains(key) && reported[key].is_number_integer();
                };
                const bool named = reported.contains("stage") && reported["stage"].is_string();
                const int64_t of = counted("of") ? reported["of"].get<int64_t>() : 0;
                progress({{"stage", named ? reported["stage"].get<std::string>() : std::string()},
                          {"completed", of > 0 && counted("step") ? reported["step"] : json(nullptr)},
                          {"total", of > 0 ? json(of) : json(nullptr)}});
            }
        } catch (const std::exception& e) {
            if (!bridge.is_alive() || ++poll_failures >= max_poll_failures) {
                return lost_job(e.what());
            }
        }
        if (cancel_failures >= max_control_failures) {
            return lost_job("could not deliver " + kind + " cancellation");
        }
        if (std::chrono::steady_clock::now() >= cancel_deadline) {
            return lost_job(kind + " cancellation did not settle within five minutes");
        }
        std::this_thread::sleep_for(poll_interval);
    }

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
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        content = get(job_path + "/content", image_transport_timeout(content_timeout), cancel);
        if (canceled()) return canceled_result(true);
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        if (content.status_code != 200 || content.body.empty()) {
            return error("could not retrieve " + kind + " content (HTTP " + std::to_string(content.status_code) + ")");
        }
        return nullptr;
    } catch (const std::exception& e) {
        if (canceled()) return canceled_result(true);
        if (image_deadline_expired()) return error(kind + " generation timed out", 504);
        return error(kind + " content failed: " + e.what());
    }
}

json thenoise_image_generations(const ServerBridge& bridge, const json& request) {
    if (bridge.model_type == ModelType::MESH) {
        return ErrorResponse::from_exception(
            InvalidRequestException("The loaded TheNoise model is a mesh model, not an image model"));
    }
    const int n = std::max(1, request.value("n", 1));
    json data = json::array();
    for (int i = 0; i < n; ++i) {
        json body = build_thenoise_request(bridge, "text2image", request);
        json resp = thenoise_image_job(bridge, "text2image", std::move(body));
        if (resp.contains("error")) return resp;
        data.push_back(resp);
    }
    return {{"created", static_cast<long long>(std::time(nullptr))}, {"data", data}};
}

json thenoise_image_edits(const ServerBridge& bridge, const json& request) {
    if (bridge.model_type == ModelType::MESH) {
        return ErrorResponse::from_exception(
            InvalidRequestException("The loaded TheNoise model is a mesh model, not an image model"));
    }
    const int n = std::max(1, request.value("n", 1));
    json data = json::array();
    for (int i = 0; i < n; ++i) {
        json body = build_thenoise_request(bridge, "edit", request);
        if (request.contains("image_files") && request["image_files"].is_array() && !request["image_files"].empty()) {
            json references = json::array();
            for (const auto& image : request["image_files"]) references.push_back(image.at("data"));
            body["image"] = references.size() == 1 ? references[0] : references;
        } else if (request.contains("image_data") && !request["image_data"].is_null()) {
            body["image"] = request["image_data"];
        } else if (request.contains("image") && !request["image"].is_null()) {
            body["image"] = request["image"];
        }
        json resp = thenoise_image_job(bridge, "edit", std::move(body));
        if (resp.contains("error")) return resp;
        data.push_back(resp);
    }
    return {{"created", static_cast<long long>(std::time(nullptr))}, {"data", data}};
}

json thenoise_video_generations(const ServerBridge& bridge, const json& request, std::atomic<bool>* cancel,
                                const IVideoServer::ProgressFn& progress) {
    auto token = WrappedServer::current_request_cancel_context();
    if (cancel) token.flag = cancel;
    const auto error = [&](const std::string& message, int code = 0) {
        return BackendException("thenoise", message, code).to_json();
    };
    if (token.cancelled()) {
        auto result = error("video generation canceled", 499);
        result["error"]["details"]["backend_job_settled"] = true;
        return result;
    }

    json body = build_thenoise_request(bridge, "video", request);
    json references = json::array();
    const auto supplied = [&](const char* key) { return request.contains(key) && !request[key].is_null(); };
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
    auto result = thenoise_run_job(bridge, "video", body, token, status, clip, 120,
                                   std::chrono::milliseconds::zero(), std::chrono::milliseconds(250), progress);
    if (!result.is_null()) return result;
    try {
        const auto& resolved = status.at("resolved");
        const auto frames = resolved.at("frame_count").get<int>();
        const auto fps = resolved.at("fps").get<int>();
        const auto actual_format = resolved.at("output_format").get<std::string>();
        if (frames <= 0 || fps <= 0 || actual_format != format) return error("invalid completed video metadata");
        const auto mime = format == "mp4" ? "video/mp4" : "video/webm";
        const auto type = clip.headers.find("content-type");
        if (type == clip.headers.end() || type->second != mime) {
            return error("could not retrieve encoded video (HTTP " + std::to_string(clip.status_code) + ")");
        }
        return {{"b64_json", JsonUtils::base64_encode(clip.body)},
                {"mime_type", mime}, {"output_format", actual_format},
                {"frame_count", frames}, {"fps", fps}, {"duration", static_cast<double>(frames) / fps}};
    } catch (const std::exception& e) {
        return error(std::string("video content failed: ") + e.what());
    }
}

void thenoise_model_3d_generations(const ServerBridge& bridge, const json& request, httplib::DataSink& sink) {
    auto fail = [&sink](const std::string& message, int status = 502) {
        const std::string payload = json{{"error", {
            {"message", message}, {"type", status < 500 ? "invalid_request_error" : "backend_error"},
            {"status_code", status}}}}.dump();
        sink.write(payload.data(), payload.size());
    };
    if (bridge.model_type != ModelType::MESH) {
        fail("The loaded TheNoise model does not support 3D generation", 400);
        return;
    }
    const auto format = request.value("response_format", std::string("glb"));
    if (format != "glb" && format != "stl" && format != "obj") {
        fail("TheNoise mesh output format must be glb, stl or obj", 400);
        return;
    }

    std::string image = request.at("image").get<std::string>();
    if (image.rfind("data:", 0) == 0) image = image.substr(image.find(',') + 1);
    image.erase(std::remove(image.begin(), image.end(), '\r'), image.end());
    image.erase(std::remove(image.begin(), image.end(), '\n'), image.end());

    json body = build_thenoise_request(bridge, "mesh", request);
    body["image"] = std::move(image);
    body["output_format"] = format;

    std::unique_lock<std::mutex> mesh_lock;
    if (bridge.mesh_mutex) mesh_lock = std::unique_lock<std::mutex>(*bridge.mesh_mutex);
    json status;
    HttpResponse response;
    const auto result = thenoise_run_job(bridge, "mesh", body, WrappedServer::current_request_cancel_context(),
                                         status, response, 1800, std::chrono::seconds(1800));
    if (!result.is_null()) {
        const auto& err = result.at("error");
        fail(err.value("message", std::string("TheNoise mesh generation failed")), err.value("status_code", 502));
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
            if (size < 84 || read_u32(80) == 0 || (size - 84) % 50 != 0 ||
                read_u32(80) != (size - 84) / 50) {
                fail("TheNoise returned an invalid or truncated STL file");
                return;
            }
        } else if (response.body.rfind("v ", 0) != 0 || response.body.find("\nf ") == std::string::npos) {
            fail("TheNoise did not return an OBJ mesh");
            return;
        }
        sink.write(response.body.data(), response.body.size());
    } catch (const std::exception& e) {
        LOG(ERROR, "TheNoise") << "Mesh generation failed: " << e.what() << std::endl;
        fail(e.what());
    }
}

std::string execute_cli_upscale(const ServerBridge& bridge,
                                const CliUpscaleConfig& cfg,
                                const std::string& b64_image,
                                const std::string& upscale_model_path,
                                double upscale_factor) {
    const std::string recipe = bridge.definition.recipe;
    std::string backend;
    if (!cfg.backend_option.empty() && bridge.recipe_options.has_option(cfg.backend_option)) {
        backend = bridge.recipe_options.get_option(cfg.backend_option).get<std::string>();
    }
    if (backend.empty()) {
        if (const auto* rcfg = RuntimeConfig::global()) {
            if (!cfg.backend_option.empty()) {
                const json opts = rcfg->recipe_options("");
                if (opts.contains(cfg.backend_option) && opts[cfg.backend_option].is_string()) {
                    backend = opts[cfg.backend_option].get<std::string>();
                }
            }
            if (backend.empty()) backend = rcfg->backend_string(recipe, "backend");
        }
    }
    if (backend.empty() || backend == "auto") {
        const auto supported = SystemInfo::get_supported_backends(recipe);
        if (!supported.backends.empty()) {
            backend = supported.backends.front();
        } else if (!cfg.default_backend.empty()) {
            backend = cfg.default_backend;
        } else {
            throw std::runtime_error("No supported " + recipe + " GPU backend: " + supported.not_supported_error);
        }
    }
    if (cfg.install_if_missing) {
        RuntimeConfig::validate_backend_choice(recipe, backend);
        if (bridge.backend_manager) bridge.backend_manager->install_backend(bridge.spec.recipe, backend);
    }

    std::string exe_path = BackendUtils::get_backend_binary_path(bridge.spec, backend);
    if (!cfg.binary.is_null()) {
        const std::string bin_name = cfg.binary.is_string()
            ? cfg.binary.get<std::string>()
            : cfg.binary.at(native_platform().os).get<std::string>();
        exe_path = (fs::path(exe_path).parent_path() / bin_name).string();
    }
    if (!fs::exists(exe_path)) {
        LOG(ERROR, bridge.server_name.c_str()) << "Upscale binary not found at: " << exe_path << std::endl;
        return "";
    }

    const std::string raw = JsonUtils::base64_decode(b64_image);
    const fs::path temp_dir = create_runtime_temp_dir(recipe + "-upscale-");
    if (temp_dir.empty()) return "";

    struct TempDirGuard {
        fs::path path;
        ~TempDirGuard() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } guard{temp_dir};

    const fs::path input_path = temp_dir / "input.png";
    const fs::path output_path = temp_dir / "output.png";
    {
        std::ofstream out(input_path, std::ios::binary);
        out.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    }

    std::vector<std::string> args;
    for (const auto& token : cfg.args) {
        if (token == "{model}") args.push_back(upscale_model_path);
        else if (token == "{input}") args.push_back(input_path.string());
        else if (token == "{output}") args.push_back(output_path.string());
        else args.push_back(token);
    }
    if (!cfg.factor_flag.empty() && upscale_factor > 0.0) {
        args.push_back(cfg.factor_flag);
        args.push_back(std::to_string(upscale_factor));
    }

    std::vector<std::pair<std::string, std::string>> env_vars;
    if (!cfg.rocm_channel_fallback.empty()) {
        env_vars = sdcpp_launch_env(resolve_sdcpp_backend(backend, cfg.rocm_channel_fallback), exe_path).env;
    }
#ifdef _WIN32
    if (cfg.bundled_python_windows) {
        launch_bundled_python(exe_path, args, env_vars, backend);
    }
#endif
    if (!cfg.device_option.empty()) {
        const std::string selected_device = bridge.recipe_options.has_option(cfg.device_option)
            ? bridge.recipe_options.get_option(cfg.device_option).get<std::string>() : "";
        BackendUtils::apply_accelerator_device_env_vars(env_vars, bridge.server_name, backend, selected_device);
    }

    auto proc = ProcessManager::start_process(exe_path, args, "", true, false, env_vars);
    const int exit_code = ProcessManager::wait_for_exit(proc, 300);
    if (exit_code == -1) {
        ProcessManager::kill_process(proc);
    } else {
        ProcessManager::reap_process(proc);
    }

    if (exit_code == 0 && fs::exists(output_path)) {
        std::ifstream in(output_path, std::ios::binary);
        const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return JsonUtils::base64_encode(data);
    }
    return "";
}

}
