#include "lemon/backends/vllm/vllm_server.h"
#include "lemon/backends/vllm/vllm.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/hf_cache_util.h"
#include "lemon/backends/vllm/vllm_arg_resolver.h"
#include "lemon/backends/vllm/omni_uma_memory.h"
#include "lemon/model_manager.h"
#include <lemon/models/registry_types.h>
#include "lemon/runtime_config.h"
#include "lemon/system_info.h"
#include "lemon/utils/http_client.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/process_manager.h"
#include <lemon/utils/aixlog.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace backends {

static constexpr int64_t VLLM_MAX_TOKENS_PREFLIGHT_THRESHOLD = 8192;

static std::string registry_repo_id_from_checkpoint(const std::string& checkpoint) {
    const auto separator = checkpoint.find(':');
    return separator == std::string::npos ? checkpoint : checkpoint.substr(0, separator);
}

// Parse quantization_config.quant_method from a config.json body.
static std::string parse_quant_method(const std::string& config_json) {
    try {
        json j = json::parse(config_json);
        if (j.contains("quantization_config")) {
            const auto& qc = j["quantization_config"];
            if (qc.contains("quant_method") && qc["quant_method"].is_string()) {
                return qc["quant_method"].get<std::string>();
            }
        }
    } catch (const std::exception&) {
        // fall through
    }
    return "";
}

static void copy_if_present(json& target, const json& source, const char* key) {
    if (source.contains(key)) {
        target[key] = source[key];
    }
}

static void merge_chat_template_kwarg(json& target, const json& source, const char* key) {
    if (!source.contains(key)) {
        return;
    }
    if (!target.contains("chat_template_kwargs")) {
        target["chat_template_kwargs"] = json::object();
    }
    if (target["chat_template_kwargs"].is_object() &&
        !target["chat_template_kwargs"].contains(key)) {
        target["chat_template_kwargs"][key] = source[key];
    }
}

static void add_reasoning_effort_template_kwargs(json& target, const json& source) {
    merge_chat_template_kwarg(target, source, "reasoning_effort");
    if (!source.contains("reasoning_effort") || !source["reasoning_effort"].is_string() ||
        !target["chat_template_kwargs"].is_object() ||
        target["chat_template_kwargs"].contains("enable_thinking")) {
        return;
    }
    target["chat_template_kwargs"]["enable_thinking"] =
        source["reasoning_effort"].get<std::string>() != "none";
}

static void backup_invalid_vllm_model_config(const std::string& config_path) {
    fs::path backup_path = utils::path_from_utf8(config_path);
    backup_path += ".corrupted";

    std::error_code ec;
    fs::rename(utils::path_from_utf8(config_path), backup_path, ec);
    if (!ec) {
        LOG(WARNING, "vLLM") << "Renamed invalid vLLM model config to "
                             << utils::path_to_utf8(backup_path) << std::endl;
    }
}

static json load_vllm_model_config(const std::string& config_path,
                                   const std::string& model_name,
                                   const std::string& model_id) {
    const std::string fallback_message = "; continuing with user vllm_args only";
    if (!fs::exists(utils::path_from_utf8(config_path))) {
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

json VLLMServer::prepare_openai_request(const json& request) {
    return JsonUtils::with_legacy_max_tokens_alias(fit_openai_max_tokens_to_context(request));
}

// Returns quantization_config.quant_method for the model, or empty string.
// Prefers the active snapshot, then any snapshot of the repository, then the
// host's resolve URL; a host without one stops at the snapshot.
static std::string detect_quant_method(const std::string& repo_id,
                                       const fs::path& local_snapshot,
                                       RegistryId registry_source,
                                       const fs::path& cache_root) {
    if (!local_snapshot.empty()) {
        fs::path cfg = local_snapshot / "config.json";
        if (fs::exists(cfg)) {
            std::ifstream f(cfg);
            std::stringstream buf;
            buf << f.rdbuf();
            std::string result = parse_quant_method(buf.str());
            if (!result.empty()) return result;
        }
    }

    const models::RegistryDescriptor* descriptor = models::descriptor_for(registry_source);
    if (descriptor == nullptr || descriptor->endpoint_default.empty()) {
        return "";
    }

    if (!cache_root.empty()) {
        fs::path snapshots = cache_root /
            hf_cache::repo_id_to_cache_dir_name(repo_id, registry_source.str()) / "snapshots";
        if (fs::exists(snapshots)) {
            for (const auto& entry : fs::directory_iterator(snapshots)) {
                if (!entry.is_directory()) continue;
                fs::path cfg = entry.path() / "config.json";
                if (!fs::exists(cfg)) continue;
                std::ifstream f(cfg);
                std::stringstream buf;
                buf << f.rdbuf();
                std::string result = parse_quant_method(buf.str());
                if (!result.empty()) return result;
            }
        }
    }

    const std::string url = descriptor->endpoint_default + "/" + repo_id + "/resolve/" +
                            descriptor->default_revision + "/config.json";
    auto resp = HttpClient::get(url);
    if (resp.status_code == 200) {
        return parse_quant_method(resp.body);
    }

    LOG(DEBUG, "vLLM") << "Could not fetch config.json for " << repo_id
                       << " (http " << resp.status_code << "); skipping quant detection" << std::endl;
    return "";
}

static std::string with_prepended_pythonpath(const fs::path& dir) {
    const char separator = ':';
    const char* current = std::getenv("PYTHONPATH");
    return dir.string() + ((current && current[0] != '\0')
        ? std::string(1, separator) + current
        : "");
}

static fs::path create_vllm_rocm_shim_dir() {
    fs::path runtime_base = path_from_utf8(get_runtime_dir());
    std::random_device rd;
    std::uniform_int_distribution<unsigned int> dis(0, 0xFFFFFF);

    std::error_code ec;
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto nonce = static_cast<unsigned long long>(
            std::chrono::steady_clock::now().time_since_epoch().count());

        std::ostringstream suffix;
        suffix << "vllm-rocm-shim-" << nonce << "-" << std::hex << dis(rd);

        fs::path candidate = runtime_base / suffix.str();

        ec.clear();
        if (fs::create_directory(candidate, ec)) {
            return candidate;
        }
    }

    throw std::runtime_error("Failed to create temporary directory for vLLM ROCm startup shim");
}

static fs::path write_vllm_rocm_startup_shim() {
    fs::path dir = create_vllm_rocm_shim_dir();
    fs::path file = dir / "sitecustomize.py";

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

static void cleanup_vllm_rocm_shim_dir(fs::path& shim_dir) {
    if (shim_dir.empty()) {
        return;
    }

    std::error_code ec;
    fs::remove_all(shim_dir, ec);
    if (ec) {
        LOG(WARNING, "vLLM") << "Failed to remove vLLM ROCm startup shim directory: "
                             << shim_dir << " (" << ec.message() << ")"
                             << std::endl;
    }
    shim_dir.clear();
}

static void configure_vllm_rocm_env(
    const std::string& backend,
    std::vector<std::pair<std::string, std::string>>& env_vars,
    fs::path& shim_dir) {
    if (backend != "rocm") {
        return;
    }

    cleanup_vllm_rocm_shim_dir(shim_dir);

    // Avoid vLLM activating both CUDA and ROCm platform plugins on hybrid
    // AMD/NVIDIA hosts. Do not set CUDA_VISIBLE_DEVICES: ROCm PyTorch exposes
    // HIP devices through torch.cuda/torch.accelerator.
    shim_dir = write_vllm_rocm_startup_shim();
    env_vars.push_back({"PYTHONPATH", with_prepended_pythonpath(shim_dir)});
}

// Same check as the bundle's bin/vllm-server, which exits early without these:
// torch loads libgomp, and Triton links kernel launchers against crti.o.
static bool host_c_toolchain_missing() {
#ifdef __linux__
    auto has = [](const char* name) {
        for (const char* dir : {"/usr/lib/x86_64-linux-gnu", "/usr/lib64", "/usr/lib"}) {
            std::error_code ec;
            if (fs::exists(fs::path(dir) / name, ec)) {
                return true;
            }
        }
        return false;
    };
    return !has("crti.o") || !has("libgomp.so.1");
#else
    return false;
#endif
}

// Probe the same bundled PyTorch/HIP runtime and visible device as the Omni
// launcher. Sysfs VRAM total/used is not the HIP-visible pool on UMA systems.
static uint64_t omni_device_total(const fs::path& bin) {
    const auto root = bin.parent_path();
    const auto lib = root / "lib";
    fs::path packages;
    for (const auto& entry : fs::directory_iterator(lib)) {
        const auto candidate = entry.path() / "site-packages";
        if (!fs::is_directory(candidate / "torch")) continue;
        if (!packages.empty()) {
            throw std::runtime_error("Ambiguous bundled vLLM Omni Python environment");
        }
        packages = candidate;
    }
    const auto python = bin / "python3";
    if (packages.empty() || !fs::is_regular_file(python)) {
        throw std::runtime_error("Missing bundled vLLM Omni Python environment");
    }
    // Match the bundle launcher's library search path without a shell or the
    // system Python. Inherit the GPU visibility settings used by the launcher.
    std::string libraries = path_to_utf8(lib) + ":" + path_to_utf8(packages / "torch/lib") +
        ":" + path_to_utf8(packages / "_rocm_sdk_core/lib/llvm/lib");
    std::vector<std::string> rocm_libraries;
    for (const auto& entry : fs::directory_iterator(packages)) {
        if (entry.path().filename().string().rfind("_rocm_sdk_", 0) == 0 &&
            fs::is_directory(entry.path() / "lib")) {
            rocm_libraries.push_back(path_to_utf8(entry.path() / "lib"));
        }
    }
    std::sort(rocm_libraries.begin(), rocm_libraries.end());
    for (const auto& dir : rocm_libraries) libraries += ":" + dir;
    if (const char* inherited = std::getenv("LD_LIBRARY_PATH"); inherited && *inherited) {
        libraries += ":" + std::string(inherited);
    }
    uint64_t total = 0;
    std::string diagnostic;
    const std::string marker = "LEMONADE_OMNI_DEVICE_TOTAL=";
    const int rc = ProcessManager::run_process_with_output(path_to_utf8(python),
        {"-I", "-c", "import torch; "
         "assert torch.version.hip and torch.cuda.get_device_properties(0).gcnArchName.split(':')[0] == 'gfx1151'; "
         "print('LEMONADE_OMNI_DEVICE_TOTAL=' + str(torch.cuda.mem_get_info(0)[1]))"},
        [&](const std::string& line) {
            if (line.rfind(marker, 0) == 0) {
                std::istringstream value(line.substr(marker.size()));
                value >> total;
            } else if (!line.empty()) {
                diagnostic = line;
            }
            return true;
        }, "", 120, true, {{"LD_LIBRARY_PATH", libraries}});
    if (rc != 0 || total == 0) {
        throw std::runtime_error("Cannot determine HIP device memory for vLLM Omni on gfx1151" +
                                 (diagnostic.empty() ? std::string() : ": " + diagnostic));
    }
    return total;
}

InstallParams VLLMServer::get_install_params(const std::string& backend, const std::string& version) {
    InstallParams params;

    if (backend == "omni-rocm") {
#ifdef __linux__
        // Device-all packaging uses the exact release tag, not a GPU-family suffix.
        // Hardware qualification is independent of the archive name.
        if (version.rfind("vllm-omni", 0) != 0 ||
            version.find("-rocm-device-all-") == std::string::npos) {
            throw std::runtime_error("Invalid vLLM Omni device-all release: " + version);
        }
        params.repo = "lemonade-sdk/vllm-omni";
        params.filename = version + "-x64.tar.gz";
#else
        throw std::runtime_error("vLLM Omni extension requires Linux");
#endif
    } else if (backend == "rocm") {
#ifdef __linux__
        // AMD publishes one "device-all" bundle for every supported GPU, so the
        // pin is the bundle's file name without ".tar.gz".
        if (version.rfind("vllm-portable-", 0) != 0) {
            throw std::runtime_error(
                "vLLM ROCm version '" + version + "' is not an AMD vLLM bundle "
                "(vllm-portable-...); lemonade-sdk/vllm-rocm builds are no longer installed. "
                "Set vllm.rocm_bin to 'builtin', or to the bin directory of an extracted bundle.");
        }
        params.filename = version + ".tar.gz";
        params.url =
            "https://rocm.frameworks-nightlies.amd.com/whl-multi-arch-staging/vllm/tarball/" +
            params.filename;
#else
        throw std::runtime_error("vLLM ROCm is only supported on Linux");
#endif
    } else {
        throw std::runtime_error("vLLM backend '" + backend + "' is not supported. Supported: rocm, omni-rocm");
    }

    return params;
}

VLLMServer::VLLMServer(const std::string& log_level, ModelManager* model_manager, BackendManager* backend_manager)
    : WrappedServer("vllm-server", log_level, model_manager, backend_manager) {
}

VLLMServer::~VLLMServer() {
    unload();
}

static std::string registry_protocol(const RegistryId& source) {
    const models::RegistryDescriptor* descriptor = models::descriptor_for(source);
    return descriptor != nullptr ? descriptor->download_protocol : std::string();
}

void VLLMServer::load(const std::string& model_name,
                     const ModelInfo& model_info,
                     const RecipeOptions& options,
                     bool do_not_upgrade) {
    LOG(INFO, "vLLM") << "Loading model: " << model_name << std::endl;

    std::string vllm_backend = options.get_option("vllm_backend");
    std::string vllm_args = options.get_option("vllm_args");
    int ctx_size = options.get_option("ctx_size");
    max_model_len_ = ctx_size;
    omni_runtime_ = model_info.extra<std::string>("runtime", "") == "vllm-omni";
    omni_default_voice_ = model_info.extra<std::string>("omni_default_voice", "");
    omni_tts_task_type_ = model_info.extra<std::string>("omni_tts_task_type", "");

    RuntimeConfig::validate_backend_choice("vllm", vllm_backend);
    if (omni_runtime_ && vllm_backend != "rocm" && vllm_backend != "omni-rocm") {
        throw std::runtime_error("vLLM Omni requires the ROCm backend on gfx1151");
    }
    // Refuse unsupported hardware before the parent can download a large archive.
    if ((omni_runtime_ || vllm_backend == "omni-rocm") &&
        SystemInfo::rocm_asset_family(SystemInfo::get_rocm_arch()) != "gfx1151") {
        throw std::runtime_error("vLLM Omni is currently supported only on gfx1151");
    }
    // Omni bundles also contain the normal vllm-server. Prefer an installed
    // Omni bundle for regular models; an Omni model always requires that bundle.
    const bool omni_installed = !BackendUtils::find_executable_in_install_dir(
        BackendUtils::get_install_directory(vllm::spec()->recipe, "omni-rocm"),
        vllm::spec()->binary).empty();
    const std::string rocm_bin = BackendUtils::get_bin_config_value("vllm", "rocm");
    const bool builtin_rocm = rocm_bin.empty() || rocm_bin == "builtin";
    const std::string runtime_backend =
        (omni_runtime_ || vllm_backend == "omni-rocm" ||
         (vllm_backend == "rocm" && omni_installed && builtin_rocm)) ? "omni-rocm" : vllm_backend;
    // Protect the chosen distribution from sibling removal across the tracked
    // install (which may run on another thread) and subprocess startup.
    auto startup_guard = backend_manager_->lock_vllm_startup(runtime_backend);
    backend_manager_->install_backend(vllm::spec()->recipe, runtime_backend);

    std::string model_id = model_info.checkpoint();
    if (model_id.empty()) {
        throw std::runtime_error("Model checkpoint (registry ID) not found for: " + model_name);
    }

    const RegistryId registry_source =
        parse_remote_registry_source(model_info.registry_source);
    std::string model_target = model_id;
    fs::path active_snapshot;
    const fs::path cache_root = model_manager_ != nullptr
                                    ? path_from_utf8(model_manager_->get_hf_cache_dir())
                                    : fs::path();

    // An engine that cannot resolve the id itself gets the normalized active
    // snapshot, so it stays offline and uses the exact revision Lemonade recorded
    // for update checks.
    if (!vllm::ops()->resolves_download_protocol(registry_protocol(registry_source))) {
        if (model_manager_ == nullptr) {
            throw std::runtime_error("Model manager is unavailable while resolving a local snapshot");
        }
        const std::string repo_id = registry_repo_id_from_checkpoint(model_id);
        const fs::path repo_cache = cache_root /
            hf_cache::repo_id_to_cache_dir_name(repo_id, model_info.registry_source);
        active_snapshot = hf_cache::active_snapshot_path(repo_cache);
        if (active_snapshot.empty() || !fs::exists(active_snapshot)) {
            throw std::runtime_error(
                "Local snapshot is not downloaded or refs/main is invalid for: " + model_name);
        }
        model_target = path_to_utf8(active_snapshot);
    }

    LOG(DEBUG, "vLLM") << "Using model target: " << model_target << std::endl;

    // Omni is an optional vLLM runtime variant, NOT another Lemonade recipe.
    // It needs its own launcher/argv; the ordinary vLLM launch path below is unchanged.
    if (omni_runtime_) {
        port_ = choose_port();
        const fs::path normal_launcher = path_from_utf8(
            BackendUtils::get_backend_binary_path(*vllm::spec(), runtime_backend));
        const fs::path omni_launcher = normal_launcher.parent_path() / "vllm-omni-server";
        if (!fs::exists(omni_launcher)) {
            throw std::runtime_error("The vLLM Omni package has no vllm-omni-server launcher");
        }
        std::vector<std::string> omni_args = {
            "serve", model_target, "--omni", "--host", "127.0.0.1",
            "--port", std::to_string(port_), "--served-model-name", model_name,
        };
        // Multi-stage TTS deploys define different sequence limits per stage.
        // A global --max-model-len from the generic 32k auto-context setting
        // can override their codec/generator limits and break startup.
        if (ctx_size > 0 && !model_info.extra<bool>("omni_preserve_stage_context", false)) {
            omni_args.push_back("--max-model-len");
            omni_args.push_back(std::to_string(ctx_size));
        }
        if (model_info.extra<bool>("omni_trust_remote_code", false)) {
            omni_args.push_back("--trust-remote-code");
        }
        if (model_info.extra<bool>("omni_enforce_eager", false)) {
            omni_args.push_back("--enforce-eager");
        }
        const std::string config_name =
            model_info.extra<std::string>("omni_deploy_config", "");
        if (!config_name.empty()) {
            // Resolve a bundled vllm_omni/deploy filename, never an arbitrary user path.
            if (config_name.find('/') != std::string::npos ||
                config_name.find('\\') != std::string::npos ||
                config_name == "." || config_name == "..") {
                throw std::runtime_error("Invalid vLLM Omni deploy config filename");
            }
            fs::path deploy_path;
            if (config_name == "qwen2_5_omni_1gpu.yaml") {
                deploy_path = path_from_utf8(utils::get_resource_path(
                    "resources/omni_deploy/qwen2_5_omni_1gpu.yaml"));
                if (!fs::is_regular_file(deploy_path)) {
                    throw std::runtime_error("Missing Lemonade single-GPU Omni deploy resource");
                }
            }
            const fs::path lib_root = normal_launcher.parent_path().parent_path() / "lib";
            if (deploy_path.empty() && fs::exists(lib_root)) {
                for (const auto& entry : fs::directory_iterator(lib_root)) {
                    const fs::path candidate = entry.path() / "site-packages" /
                                               "vllm_omni" / "deploy" / config_name;
                    if (fs::is_regular_file(candidate)) {
                        deploy_path = candidate;
                        break;
                    }
                }
            }
            if (deploy_path.empty()) {
                throw std::runtime_error("Bundled vLLM Omni deploy config missing: " + config_name);
            }
            omni_args.push_back("--deploy-config");
            omni_args.push_back(path_to_utf8(deploy_path));
        }
        // Integrated gfx1151 uses system RAM. The VRAM sysfs "used" reading
        // can disagree with HIP's UMA pool, so never gate Omni on its free ratio.
        // The bundled deploy YAMLs otherwise reserve most of a 128 GiB machine.
        const auto device_total = omni_device_total(normal_launcher.parent_path());
        const OmniUmaBudget memory = detect_omni_uma_budget(device_total);
        std::vector<double> portions;
        if (config_name == "qwen2_5_omni_1gpu.yaml") {
            portions = {0.55, 0.28, 0.17};
        } else if (config_name == "qwen3_tts.yaml") {
            portions = {0.65, 0.35};
        } else if (model_id == "mistralai/Voxtral-4B-TTS-2603") {
            portions = {0.85, 0.15};
        } else if (model_id == "fishaudio/s2-pro") {
            portions = {0.85, 0.15};
        } else {
            throw std::runtime_error(
                "Unknown gfx1151 Omni pipeline: an explicit stage memory profile is required");
        }
        json overrides = json::object();
        for (size_t stage = 0; stage < portions.size(); ++stage) {
            // Truncate so the sum of reservations cannot exceed the host cap.
            const double share = std::floor(memory.gpu_fraction * portions[stage] * 10000.0) / 10000.0;
            overrides[std::to_string(stage)] = {
                {"gpu_memory_utilization", share},
                {"max_num_seqs", portions.size() == 3 ? 1 : 2},
            };
            // Do not set kv_cache_memory_bytes: vLLM explicitly warns that an
            // explicit KV-cache allocation bypasses gpu_memory_utilization.
        }
        LOG(INFO, "vLLM") << "gfx1151 Omni UMA budget "
                          << (memory.max_gpu_bytes >> 20) << " MiB (host available "
                          << (memory.available_ram >> 20) << " MiB, HIP device "
                          << (device_total >> 20) << " MiB, "
                          << portions.size() << " stages)" << std::endl;
        omni_args.push_back("--stage-overrides");
        omni_args.push_back(overrides.dump());
        if (!vllm_args.empty()) {
            static const std::set<std::string> reserved = {
                "--host", "--port", "--model", "--served-model-name",
                "--max-model-len", "--deploy-config", "--stage-overrides",
                "--gpu-memory-utilization", "--kv-cache-memory-bytes",
                "--omni", "--api-key"};
            const std::string error = validate_custom_args(vllm_args, reserved);
            if (!error.empty()) {
                throw std::invalid_argument("Invalid Omni launch arguments: " + error);
            }
            const auto extra = parse_custom_args(vllm_args);
            omni_args.insert(omni_args.end(), extra.begin(), extra.end());
        }
        std::vector<std::pair<std::string, std::string>> env_vars;
        configure_vllm_rocm_env("rocm", env_vars, rocm_shim_dir_);
        env_vars.push_back({"FLASH_ATTENTION_TRITON_AMD_ENABLE", "TRUE"});
        env_vars.push_back({"PYTHONNOUSERSITE", "1"});
        // gfx1151 MIOpen Find benchmarking can reject valid convolution solvers
        // when GPU event timings are non-positive. FAST avoids that search.
        if (std::getenv("MIOPEN_FIND_MODE") == nullptr) {
            env_vars.push_back({"MIOPEN_FIND_MODE", "FAST"});
        }
        ServerCommand command;
        command.program = path_to_utf8(omni_launcher);
        command.args = std::move(omni_args);
        command.env = std::move(env_vars);
        command.port = port_;
        command.ready_endpoint = "/v1/models";
        try {
            // Surface the actual Omni stage failure, not only the wrapper's
            // generic "process exited with code 1" message.
            start_server(std::make_unique<NativeProcess>(ProcessOutput{true, true}),
                         command, 1800);
        } catch (...) {
            cleanup_vllm_rocm_shim_dir(rocm_shim_dir_);
            max_model_len_ = 0;
            throw;
        }
        return;
    }

    std::string vllm_model_config_path =
        utils::get_resource_path("resources/vllm_model_config.json");
    json vllm_model_config =
        load_vllm_model_config(vllm_model_config_path, model_name, model_id);
    VLLMArgResolution resolved_vllm_args =
        resolve_vllm_args(model_name, model_id, vllm_model_config, vllm_args);

    port_ = choose_port();

    std::string executable = BackendUtils::get_backend_binary_path(*vllm::spec(), runtime_backend);

    std::vector<std::string> args;
    args.push_back("--model");
    args.push_back(model_target);
    args.push_back("--port");
    args.push_back(std::to_string(port_));
    args.push_back("--host");
    args.push_back("127.0.0.1");
    // Serve using the Lemonade model name so forwarded requests match
    args.push_back("--served-model-name");
    args.push_back(model_name);
    // Keep eager execution for consumer GPU inference; leave dtype selection to vLLM.
    // Discrete-HBM parts skip it: eager costs decode throughput for no stability gain.
    const std::string rocm_arch = SystemInfo::get_rocm_arch();
    const DeviceClassLaunchPolicy launch_policy = device_class_launch_policy(
        rocm_arch, resolved_vllm_args.has_memory_budget_arg,
        resolved_vllm_args.has_enforce_eager);
    if (launch_policy.enforce_eager) {
        args.push_back("--enforce-eager");
    }
    // Pass ctx_size through to vllm-server's --max-model-len. Trust the
    // user's value verbatim; the global default lives in defaults.json
    // (same as llamacpp). Larger values raise KV-cache memory and Triton
    // JIT compile time.
    args.push_back("--max-model-len");
    args.push_back(std::to_string(ctx_size));
    // Detect the actual quantization method from config.json rather than guessing
    // from the model name. Repos named "...-AWQ" sometimes use compressed-tensors,
    // GPTQ, etc. and forcing --quantization awq would fail the load.
    // For AWQ specifically we force the 'awq' kernel because vLLM's default
    // awq_marlin is very slow on consumer GPUs (2 tok/s -> 12 tok/s).
    std::string quant_method = detect_quant_method(
        registry_repo_id_from_checkpoint(model_id), active_snapshot, registry_source, cache_root);
    if (quant_method == "awq" && launch_policy.force_awq_kernel) {
        if (!resolved_vllm_args.has_quantization_arg) {
            LOG(DEBUG, "vLLM") << "Detected AWQ; forcing --quantization awq" << std::endl;
            args.push_back("--quantization");
            args.push_back("awq");
        } else {
            LOG(DEBUG, "vLLM") << "Detected AWQ; using resolved --quantization "
                               << resolved_vllm_args.quantization_arg << std::endl;
        }
        // vLLM's AWQ kernels only support float16. Many AWQ repos still declare
        // bfloat16 in config.json, which makes vLLM abort with "torch.bfloat16 is
        // not supported for quantization method awq". Force float16 so AWQ models
        // load, unless the user already pinned a --dtype themselves.
        bool effective_awq_quantization =
            !resolved_vllm_args.has_quantization_arg ||
            resolved_vllm_args.quantization_arg == "awq";
        if (effective_awq_quantization && !resolved_vllm_args.has_dtype_arg) {
            LOG(DEBUG, "vLLM") << "Forcing --dtype float16 for AWQ" << std::endl;
            args.push_back("--dtype");
            args.push_back("float16");
        }
    } else if (!quant_method.empty()) {
        LOG(DEBUG, "vLLM") << "Detected quantization '" << quant_method
                           << "'; letting vLLM auto-select kernel" << std::endl;
    }

    args.push_back("--enable-prefix-caching");

    // Avoid vLLM's default gpu_memory_utilization=0.92 on shared-memory systems.
    // Keep this overridable through vllm_args for users that want another limit.
    // Discrete-HBM GPUs get vLLM's native budgeting instead of a fixed cap.
    if (launch_policy.cap_kv_cache) {
        args.push_back("--kv-cache-memory-bytes");
        args.push_back(kKvCacheCapArg);

        // The cap above bounds what vLLM uses, but not what it demands be free before it
        // will start, so a co-tenant process can still reject a model that fits.
        uint64_t free_bytes = 0;
        uint64_t total_bytes = 0;
        if (SystemInfo::get_rocm_device_memory(rocm_arch, free_bytes, total_bytes)) {
            const double utilization =
                shared_memory_gpu_utilization(free_bytes, total_bytes);
            if (utilization > 0.0) {
                constexpr uint64_t mib = 1024 * 1024;
                std::ostringstream formatted;
                formatted << std::fixed << std::setprecision(2) << utilization;
                LOG(DEBUG, "vLLM") << "Scaling --gpu-memory-utilization to "
                                   << formatted.str() << "; " << rocm_arch << " has "
                                   << (free_bytes / mib) << " MiB of "
                                   << (total_bytes / mib) << " MiB free" << std::endl;
                args.push_back("--gpu-memory-utilization");
                args.push_back(formatted.str());
            }
        }
    }

    // Emitted as its own argv element, never through vllm_args: that tokenizer strips quotes
    // and would corrupt the JSON.
    if (!resolved_vllm_args.speculative_config.empty()) {
        LOG(DEBUG, "vLLM") << "Enabling speculative decoding: "
                           << resolved_vllm_args.speculative_config << std::endl;
        args.push_back("--speculative-config");
        args.push_back(resolved_vllm_args.speculative_config);
    }

    if (!resolved_vllm_args.args.empty()) {
        LOG(DEBUG, "vLLM") << "Adding model/user arguments from vLLM resolver" << std::endl;
        args.insert(args.end(), resolved_vllm_args.args.begin(), resolved_vllm_args.args.end());
    }

    LOG(INFO, "vLLM") << "Starting vllm-server on port " << get_backend_port() << "..." << std::endl;

    std::vector<std::pair<std::string, std::string>> env_vars;

    configure_vllm_rocm_env("rocm", env_vars, rocm_shim_dir_);

    // Enable ROCm flash attention (the launcher script handles LD_LIBRARY_PATH).
    env_vars.push_back({"FLASH_ATTENTION_TRITON_AMD_ENABLE", "TRUE"});
    // Prevent system/user Python packages from leaking into the bundled vLLM environment
    env_vars.push_back({"PYTHONNOUSERSITE", "1"});

    ServerCommand command;
    command.program = executable;
    command.args = std::move(args);
    command.env = std::move(env_vars);
    command.port = port_;

    bool inherit_output = (log_level_ == "info") || is_debug();
    try {
        // vLLM can take longer to start (loading model, compiling kernels)
        start_server(std::make_unique<NativeProcess>(ProcessOutput{inherit_output, true}), command,
                     HttpClient::get_default_timeout());
    } catch (const std::runtime_error& e) {
        cleanup_vllm_rocm_shim_dir(rocm_shim_dir_);
        max_model_len_ = 0;
        if (load_cancelled()) throw;
        std::string err = e.what();
        // A common cause on gfx1151 is a kernel without the CWSR fix, which makes
        // any GPU dispatch hang or fault. Point users to the docs in that case.
        if (needs_gfx1151_cwsr_fix()) {
            err += ". Your kernel may be missing the gfx1151 CWSR fix — "
                   "see https://lemonade-server.ai/gfx1151_linux.html";
        }
        if (host_c_toolchain_missing()) {
            err += ". vLLM needs the system C toolchain: install gcc "
                   "(e.g. 'sudo apt install gcc' or 'sudo dnf install gcc')";
        }
        throw std::runtime_error(err);
    }
}

void VLLMServer::unload() {
    stop_server();
    cleanup_vllm_rocm_shim_dir(rocm_shim_dir_);
    omni_runtime_ = false;
    omni_default_voice_.clear();
    omni_tts_task_type_.clear();
}

json VLLMServer::chat_completion(const json& request) {
    return forward_request("/v1/chat/completions", prepare_openai_request(request));
}

json VLLMServer::completion(const json& request) {
    return forward_request("/v1/completions", prepare_openai_request(request));
}

json VLLMServer::responses(const json& request) {
    return forward_request("/v1/responses", request);
}

void VLLMServer::audio_speech(const json& request, httplib::DataSink& sink) {
    if (!omni_runtime_) {
        throw std::runtime_error("Speech generation requires the vLLM Omni extension");
    }
    json payload = request;
    const std::string voice = payload.value("voice", "");
    if (omni_tts_task_type_ == "VoiceDesign") {
        payload["task_type"] = "VoiceDesign";
        if (!payload.contains("instructions")) {
            payload["instructions"] = voice.empty() || voice == "alloy"
                ? "A clear, natural speaking voice" : voice;
        }
        payload.erase("voice");
    } else if (voice.empty() || voice == "alloy") {
        if (!omni_default_voice_.empty()) {
            payload["voice"] = omni_default_voice_;
        } else {
            payload.erase("voice");
        }
    }
    forward_streaming_request("/v1/audio/speech", payload.dump(), sink, false);
}

void VLLMServer::forward_streaming_request(const std::string& endpoint,
                                           const std::string& request_body,
                                           httplib::DataSink& sink,
                                           bool sse,
                                           long timeout_seconds,
                                           TelemetryCallback telemetry_callback) {
    std::string body = request_body;
    const auto start = std::chrono::steady_clock::now();

    if (sse && (endpoint == "/v1/chat/completions" || endpoint == "/v1/completions")) {
        try {
            json request = prepare_openai_request(json::parse(request_body));
            json& stream_options = request["stream_options"];
            if (!stream_options.is_object()) {
                stream_options = json::object();
            }
            stream_options["include_usage"] = true;
            body = request.dump();
        } catch (...) {
            // Forward the original request if it cannot be parsed.
        }
    }

    StreamingProxy::TelemetryData telemetry;
    bool has_telemetry = false;

    WrappedServer::forward_streaming_request(
        endpoint, body, sink, sse, timeout_seconds,
        [&telemetry, &has_telemetry](const StreamingProxy::TelemetryData& reported) {
            has_telemetry = true;
            telemetry = reported;
        });

    if (has_telemetry) {
        if (sse && telemetry.output_tokens > 0 && telemetry.tokens_per_second <= 0.0) {
            const double elapsed_seconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            const double decode_seconds = elapsed_seconds - telemetry.time_to_first_token;
            const double tps_seconds = decode_seconds > 0.0 ? decode_seconds : elapsed_seconds;
            if (tps_seconds > 1e-6) {
                telemetry.tokens_per_second = telemetry.output_tokens / tps_seconds;
            }
        }

        if (telemetry_callback) {
            telemetry_callback(telemetry);
        }
    }
}

json VLLMServer::fit_openai_max_tokens_to_context(const json& request) {
    if (max_model_len_ <= 0) {
        return request;
    }

    bool has_max_completion_tokens = request.contains("max_completion_tokens") &&
        (request["max_completion_tokens"].is_number_integer() ||
         request["max_completion_tokens"].is_number_unsigned());
    bool has_max_tokens = request.contains("max_tokens") &&
        (request["max_tokens"].is_number_integer() ||
         request["max_tokens"].is_number_unsigned());
    if (!has_max_completion_tokens && !has_max_tokens) {
        return request;
    }

    int64_t requested_max_tokens = has_max_completion_tokens
        ? request["max_completion_tokens"].get<int64_t>()
        : request["max_tokens"].get<int64_t>();
    const int64_t preflight_threshold =
        std::min<int64_t>(VLLM_MAX_TOKENS_PREFLIGHT_THRESHOLD, max_model_len_);
    if (requested_max_tokens <= 0 ||
        requested_max_tokens <= preflight_threshold) {
        return request;
    }

    int64_t input_tokens = count_openai_prompt_tokens(request);
    if (input_tokens <= 0) {
        return request;
    }

    int64_t available_output_tokens = max_model_len_ - input_tokens;
    if (available_output_tokens <= 0) {
        return request;
    }

    if (requested_max_tokens <= available_output_tokens) {
        return request;
    }

    json modified_request = request;
    if (has_max_completion_tokens) {
        modified_request["max_completion_tokens"] = available_output_tokens;
    }
    if (has_max_tokens) {
        modified_request["max_tokens"] = available_output_tokens;
    }
    LOG(INFO, "vLLM") << "Reduced OpenAI max tokens from " << requested_max_tokens
                      << " to " << available_output_tokens
                      << " so input_tokens (" << input_tokens
                      << ") fits max_model_len (" << max_model_len_ << ")" << std::endl;
    return modified_request;
}

int64_t VLLMServer::count_openai_prompt_tokens(const json& request) {
    json tokenize_request;
    tokenize_request["model"] = model_name_;
    if (request.contains("messages")) {
        tokenize_request["messages"] = request["messages"];
        copy_if_present(tokenize_request, request, "add_generation_prompt");
        copy_if_present(tokenize_request, request, "continue_final_message");
        copy_if_present(tokenize_request, request, "add_special_tokens");
        copy_if_present(tokenize_request, request, "chat_template");
        copy_if_present(tokenize_request, request, "chat_template_kwargs");
        copy_if_present(tokenize_request, request, "media_io_kwargs");
        copy_if_present(tokenize_request, request, "mm_processor_kwargs");
        copy_if_present(tokenize_request, request, "tools");
        merge_chat_template_kwarg(tokenize_request, request, "documents");
        add_reasoning_effort_template_kwargs(tokenize_request, request);
    } else if (request.contains("prompt")) {
        tokenize_request["prompt"] = request["prompt"];
        copy_if_present(tokenize_request, request, "add_special_tokens");
    } else {
        return 0;
    }

    // This is a synchronous backend round trip on the request path. It only
    // runs for oversized max-token requests so vLLM receives a context-safe
    // limit before generation or streaming begins.
    auto response = forward_request("/tokenize", tokenize_request);
    if (response.contains("error")) {
        LOG(DEBUG, "vLLM") << "Skipping max token fit; /tokenize returned error: "
                           << response.dump() << std::endl;
        return 0;
    }

    if (response.contains("count") &&
        (response["count"].is_number_integer() || response["count"].is_number_unsigned())) {
        return response["count"].get<int64_t>();
    }
    if (response.contains("token_count") &&
        (response["token_count"].is_number_integer() || response["token_count"].is_number_unsigned())) {
        return response["token_count"].get<int64_t>();
    }
    if (response.contains("tokens") && response["tokens"].is_array()) {
        return static_cast<int64_t>(response["tokens"].size());
    }
    if (response.contains("token_ids") && response["token_ids"].is_array()) {
        return static_cast<int64_t>(response["token_ids"].size());
    }

    LOG(DEBUG, "vLLM") << "Skipping max token fit; unrecognized /tokenize response: "
                       << response.dump() << std::endl;
    return 0;
}

std::map<std::string, nlohmann::json> parse_vllm_metrics_text(const std::string& body) {
    std::map<std::string, nlohmann::json> telemetry_attrs;
    std::istringstream stream(body);
    std::string line;
    // vllm:kv_cache_usage_perc is a fraction from 0 to 1 despite its name.
    std::vector<std::pair<std::string, std::string>> keys = {
        {"vllm:kv_cache_usage_perc", "llm.vllm.gpu_cache_usage_factor"},
        {"vllm:num_requests_waiting", "llm.vllm.num_requests_waiting"},
        {"vllm:num_requests_running", "llm.vllm.num_requests_running"}
    };
    while (std::getline(stream, line)) {
        for (const auto& [prom_key, span_key] : keys) {
            // vllm:num_requests_waiting is also a prefix of vllm:num_requests_waiting_by_reason.
            if (line.rfind(prom_key, 0) == 0 &&
                (line.size() == prom_key.size() || line[prom_key.size()] == '{' ||
                 line[prom_key.size()] == ' ' || line[prom_key.size()] == '\t')) {
                size_t last_space = line.find_last_of(" \t");
                if (last_space != std::string::npos) {
                    try {
                        double val = std::stod(line.substr(last_space + 1));
                        telemetry_attrs[span_key] = val;
                    } catch (...) {}
                }
                break;
            }
        }
    }
    return telemetry_attrs;
}

std::map<std::string, nlohmann::json> VLLMServer::get_additional_telemetry() {
    if (get_backend_port() <= 0) {
        return {};
    }

    std::string url = "http://127.0.0.1:" + std::to_string(get_backend_port()) + "/metrics";
    try {
        auto response = utils::HttpClient::get(url, {}, 1,
                                               utils::HttpSecurityPolicy::TrustedLoopback);
        if (response.status_code == 200) {
            return parse_vllm_metrics_text(response.body);
        }
    } catch (const std::exception& e) {
        LOG(DEBUG, "vLLM") << "Failed to fetch metrics from vllm-server: " << e.what() << std::endl;
    } catch (...) {
        LOG(DEBUG, "vLLM") << "Failed to fetch metrics from vllm-server: unknown error" << std::endl;
    }
    return {};
}

std::string VLLMServer::get_additional_telemetry_url() const {
    if (get_backend_port() <= 0) {
        return "";
    }
    return "http://127.0.0.1:" + std::to_string(get_backend_port()) + "/metrics";
}

std::function<std::map<std::string, nlohmann::json>(const std::string&)> VLLMServer::get_additional_telemetry_parser() const {
    return [](const std::string& body) {
        return parse_vllm_metrics_text(body);
    };
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace vllm {

static bool has_omni_launcher(const std::string& normal_binary) {
    if (normal_binary.empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(utils::path_from_utf8(normal_binary).parent_path() / "vllm-omni-server", ec);
}

static bool vllm_build_matches(const fs::path& dir, const std::string& asset) {
    if (asset.rfind("vllm-omni", 0) != 0) return true;
    return has_omni_launcher(BackendUtils::find_executable_in_install_dir(
        utils::path_to_utf8(dir), "vllm-server"));
}

class VLLMOps : public BackendOps {
  public:
    InstallCheck check_install(const std::string& backend, bool binary_found) const override {
        if (backend == "omni-rocm" && binary_found) {
            auto binary = BackendUtils::find_external_backend_binary("vllm", backend);
            if (binary.empty()) {
                binary = BackendUtils::find_executable_in_install_dir(
                    BackendUtils::get_install_directory("vllm", backend), "vllm-server");
            }
            if (!has_omni_launcher(binary)) {
                return {false, "Installed vLLM Omni bundle is missing vllm-omni-server."};
            }
        }
        return {binary_found, ""};
    }

    std::optional<UnavailableState> classify_unavailable(
        const std::string& backend, const std::string& install_error,
        const std::string& install_command) const override {
        if (backend == "omni-rocm" &&
            install_error == "Installed vLLM Omni bundle is missing vllm-omni-server.") {
            return UnavailableState{"update_required", install_error, install_command, true};
        }
        return std::nullopt;
    }

    bool resolves_download_protocol(const std::string& protocol) const override {
        return protocol == models::download_protocols::hf_hub;
    }
};

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<VLLMServer>(ctx);
}


const BackendSpec* spec() {
    static const BackendSpec spec(descriptor.recipe, descriptor.binary,
                                  VLLMServer::get_install_params, true, vllm_build_matches);
    return &spec;
}
const BackendOps* ops() { return single_ops<VLLMOps>(); }
}  // namespace vllm
}  // namespace backends
}  // namespace lemon
