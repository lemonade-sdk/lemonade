#include "lemon/backends/llamacpp/llamacpp_server.h"
#include "lemon/backends/llamacpp/llamacpp.h"
#include "lemon/backends/llamacpp/llamacpp_gguf.h"
#include "lemon/backends/llamacpp/llamacpp_request.h"
#include "lemon/chat_context.h"
#include "lemon/parallel_requests.h"
#include "lemon/reasoning_efforts.h"
#include "lemon/backends/llamacpp/llamacpp_rulehead.h"
#include "lemon/backends/llamacpp/llamacpp_systemone.h"
#include "llamacpp_system_utils.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/systemone_classify.h"
#include "lemon/classification_labels.h"
#include "lemon/gguf_capabilities.h"
#include "lemon/gguf_reader.h"
#include "lemon/gguf_shard_utils.h"
#include "lemon/model_manager.h"
#include "lemon/models/model_errors.h"
#include "lemon/models/registry_types.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <system_error>
#include <utility>
#include "lemon/auto_tune.h"
#include "lemon/backend_manager.h"
#include "lemon/cuda_device_selection.h"
#include "lemon/runtime_config.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/recipe_arg_resolver.h"
#include "lemon/utils/process_manager.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/path_utils.h"
#include "lemon/error_types.h"
#include "lemon/system_info.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <lemon/utils/aixlog.hpp>
#include <mutex>
#include <set>
#include <tuple>
#ifdef __APPLE__
#include <pwd.h>
#include <unistd.h>
#endif

#ifdef _WIN32
    #include "../../system_info_utils.h"
    #include "../../utils/wmi_helper.h"
    #include <windows.h>
#elif defined(__APPLE__)
    #include <mach-o/dyld.h>
    #include <limits.h>
#else
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace lemon::utils;

namespace lemon {
namespace backends {

static constexpr size_t MAX_CACHED_LABEL_BLOCKS = 256;

// Helper to push reserved flags and their aliases
static void push_reserved(std::set<std::string>& reserved,
                    const std::string& key,
                    const std::vector<std::string>& aliases) {
    reserved.insert(key);
    reserved.insert(aliases.begin(), aliases.end());
}

// Helper to add a flag-only argument (e.g., --jinja, --embeddings)
static void push_arg(std::vector<std::string>& args,
                    std::set<std::string>& reserved,
                    const std::string& key,
                    const std::vector<std::string>& aliases = {}) {
    args.push_back(key);
    push_reserved(reserved, key, aliases);
}

// Helper to add a flag-value pair (e.g., --port 13305, -m model.gguf)
static void push_arg(std::vector<std::string>& args,
                    std::set<std::string>& reserved,
                    const std::string& key,
                    const std::string& value,
                    const std::vector<std::string>& aliases = {}) {
    args.push_back(key);
    args.push_back(value);
    push_reserved(reserved, key, aliases);
}

static std::string resolve_llamacpp_backend(const std::string& backend) {
    if (backend == "rocm") {
        // Map "rocm" to the appropriate channel based on config
        std::string channel = "stable";  // default to stable for now
        if (auto* cfg = RuntimeConfig::global()) {
            channel = cfg->rocm_channel();
        }
        return "rocm-" + channel;
    }
    return backend;
}

static bool is_llamacpp_rocm_backend(const std::string& backend) {
    return backend == "rocm-stable" || backend == "rocm-nightly";
}

#ifdef _WIN32
static std::string resolve_windows_rocm_pci_pin(
        const std::string& selection, const fs::path& backend_dir,
        const std::vector<std::pair<std::string, std::string>>& env_vars) {
    system_info_detail::validate_windows_rocm_pci_selector(selection);
    const auto windows_pci_ids = wmi::present_amd_pci_bus_ids();
    if (!windows_pci_ids) {
        throw std::runtime_error("Cannot verify the selected AMD GPU in the Windows PCI inventory; "
                                 "use a llama.cpp ROCm device name instead");
    }
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        throw std::runtime_error("Cannot locate the HIP probe for the selected ROCm device");
    }
    const fs::path probe = fs::path(path).parent_path() / L"lemonade-hip-probe.exe";
    const auto directory = path_to_utf8(backend_dir);
    // Append a dot to drive roots so the final separator cannot escape the closing quote.
    const auto probe_directory = path_to_utf8(
        backend_dir.has_filename() ? backend_dir : backend_dir / ".");
    std::string output;
    const int rc = ProcessManager::run_process_with_output(
        path_to_utf8(probe), {"--backend-dir", probe_directory},
        [&output](const std::string& line) { output += line + "\n"; return true; },
        directory, 30, /*capture_stderr=*/false, env_vars);
    if (rc != 0) {
        throw std::runtime_error("The HIP probe could not enumerate devices for this llama.cpp "
                                 "ROCm runtime (exit " + std::to_string(rc) + ")");
    }
    return system_info_detail::llamacpp_rocm_device_for_pci(
        system_info_detail::parse_hip_probe_output(output), *windows_pci_ids, selection);
}
#endif

static bool is_llamacpp_cuda_backend(const std::string& backend) {
    return backend == "cuda";
}

// The container backends are Vulkan (nathanw) and ROCm (halobox) builds of llama.cpp.
static std::string device_api(const std::string& backend) {
    if (backend == "nathanw") return "vulkan";
    if (backend == "halobox") return "rocm";
    return backend;
}

static bool is_dflash_draft_checkpoint(std::string checkpoint) {
    std::transform(checkpoint.begin(), checkpoint.end(), checkpoint.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    size_t separator = checkpoint.find_last_of("/:\\");
    std::string filename = separator == std::string::npos
                               ? checkpoint
                               : checkpoint.substr(separator + 1);
    return filename.rfind("dflash-", 0) == 0 || filename == "dflash.gguf";
}

static std::string resolve_llamacpp_runtime_args(const ModelInfo& model_info,
                                                 const std::string& backend,
                                                 const std::string& custom_args,
                                                 bool merge_args) {
    if (!merge_args) return custom_args;

    std::vector<RuntimeArgDefault> defaults;

    const std::string draft_checkpoint = model_info.checkpoint("draft");
    const bool has_dflash_label =
        std::find(model_info.labels.begin(), model_info.labels.end(), "dflash") !=
        model_info.labels.end();
    const bool is_dflash_draft =
        !draft_checkpoint.empty() && is_dflash_draft_checkpoint(draft_checkpoint);
    const bool uses_mtp =
        std::find(model_info.labels.begin(), model_info.labels.end(), "mtp") !=
        model_info.labels.end();

    if (is_dflash_draft && has_dflash_label) {
        defaults.push_back({"--spec-type draft-dflash", "--spec-type"});
    } else if (uses_mtp) {
        defaults.push_back({"--spec-type draft-mtp", "--spec-type"});
    }


    // llama-server's 512-token ubatch costs the Strix Halo forks a fifth or more
    // of their prefill; nathanw's author measures, and recommends, 2048.
    if (backend == "nathanw" || backend == "halobox") {
        defaults.push_back({"-b 2048", "-b", {"--batch-size"}});
        defaults.push_back({"-ub 2048", "-ub", {"--ubatch-size"}});
    }

    return append_runtime_arg_defaults(custom_args, defaults);
}

static std::string trim_version_prefix(const std::string& version) {
    if (!version.empty() && version[0] == 'v') {
        return version.substr(1);
    }
    return version;
}

static std::string trim_to_major_minor(const std::string& version) {
    // Trim to MAJOR.MINOR format (e.g., "7.12.0" -> "7.12")
    std::string trimmed = trim_version_prefix(version);
    size_t second_dot = trimmed.find('.', trimmed.find('.') + 1);
    if (second_dot != std::string::npos) {
        return trimmed.substr(0, second_dot);
    }
    return trimmed;
}

static std::string get_therock_version() {
    auto config = JsonUtils::load_from_file(utils::get_resource_path("resources/backend_versions.json"));
    if (!config.contains("therock") || !config["therock"].is_object() ||
        !config["therock"].contains("version") || !config["therock"]["version"].is_string()) {
        throw std::runtime_error("backend_versions.json is missing 'therock.version'");
    }
    return trim_to_major_minor(config["therock"]["version"].get<std::string>());
}

InstallParams LlamaCppServer::get_install_params(const std::string& backend, const std::string& version) {
    InstallParams params;

    const std::string resolved_backend = resolve_llamacpp_backend(backend);

    if (resolved_backend == "system") {
        return params; // Return empty params for system backend
    }

    if (resolved_backend == "rocm-stable") {
        params.repo = "lemonade-sdk/llama.cpp";
        std::string therock_ver = get_therock_version();
#ifdef _WIN32
        params.filename = "llama-" + version + "-bin-win-rocm-" + therock_ver + "-x64.zip";
#elif defined(__linux__)
        params.filename = "llama-" + version + "-bin-ubuntu-rocm-" + therock_ver + "-x64.tar.gz";
#else
        throw std::runtime_error("ROCm stable llamacpp is currently supported on Windows and Linux only");
#endif
    } else if (resolved_backend == "rocm-nightly") {
        params.repo = "lemonade-sdk/llamacpp-rocm";
        std::string target_arch =
            SystemInfo::rocm_asset_family(SystemInfo::get_rocm_arch());
        if (target_arch.empty()) {
            throw std::runtime_error(
                SystemInfo::get_unsupported_backend_error("llamacpp", "rocm-nightly")
            );
        }
#ifdef _WIN32
        params.filename = "llama-" + version + "-windows-rocm-" + target_arch + "-x64.zip";
#elif defined(__linux__)
        params.filename = "llama-" + version + "-ubuntu-rocm-" + target_arch + "-x64.zip";
#else
        throw std::runtime_error("ROCm nightly llamacpp only supported on Windows and Linux");
#endif
    } else if (resolved_backend == "cuda") {
        params.repo = "lemonade-sdk/llama.cpp";
        std::string target_arch = SystemInfo::get_llamacpp_cuda_arch(version);
        if (target_arch.empty()) {
            throw std::runtime_error(
                SystemInfo::get_unsupported_backend_error("llamacpp", "cuda")
            );
        }
        // Single-SM hosts keep the smaller architecture-specific archive.
        // Mixed supported SMs use the universal sm_all build when available.
#ifdef _WIN32
        params.filename = "llama-" + version + "-windows-cuda-" + target_arch + "-x64.7z";
#elif defined(__linux__)
#if defined(__aarch64__)
        params.filename = "llama-" + version + "-ubuntu-cuda-" + target_arch + "-arm64.tar.xz";
#else
        params.filename = "llama-" + version + "-ubuntu-cuda-" + target_arch + "-x64.tar.xz";
#endif
#else
        throw std::runtime_error("CUDA llamacpp is currently supported on Windows and Linux only");
#endif
    } else if (resolved_backend == "metal") {
        params.repo = "ggml-org/llama.cpp";
#ifdef __APPLE__
        params.filename = "llama-" + version + "-bin-macos-arm64.tar.gz";
#else
        throw std::runtime_error("Metal llamacpp only supported on macOS");
#endif
    } else if (resolved_backend == "cpu") {
        params.repo = "ggml-org/llama.cpp";
#ifdef _WIN32
        params.filename = "llama-" + version + "-bin-win-cpu-x64.zip";
#elif defined(__linux__)
#if defined(__aarch64__)
        params.filename = "llama-" + version + "-bin-ubuntu-arm64.tar.gz";
#else
        params.filename = "llama-" + version + "-bin-ubuntu-x64.tar.gz";
#endif
#else
        throw std::runtime_error("CPU llamacpp not supported on this platform");
#endif
    } else {  // vulkan
        params.repo = "ggml-org/llama.cpp";
#ifdef _WIN32
        params.filename = "llama-" + version + "-bin-win-vulkan-x64.zip";
#elif defined(__linux__)
#if defined(__aarch64__)
        params.filename = "llama-" + version + "-bin-ubuntu-vulkan-arm64.tar.gz";
#else
        params.filename = "llama-" + version + "-bin-ubuntu-vulkan-x64.tar.gz";
#endif
#else
        throw std::runtime_error("Vulkan llamacpp only supported on Windows and Linux");
#endif
    }

    return params;
}

LlamaCppServer::LlamaCppServer(const std::string& log_level, ModelManager* model_manager, BackendManager* backend_manager)
    : WrappedServer("llama-server", log_level, model_manager, backend_manager) {
}

void LlamaCppServer::load(const std::string& model_name,
                         const ModelInfo& model_info,
                         const RecipeOptions& options,
                         bool do_not_upgrade) {
    chat_context_capacity_ = 0;
    LOG(INFO, "LlamaCpp") << "Loading model: " << model_name << std::endl;

    LOG(DEBUG, "LlamaCpp") << "Per-model settings: " << options.to_log_string() << std::endl;

    int ctx_size = options.get_option("ctx_size");
    const int parallel_requests = parallel::requested(options.get_option(parallel::kOption));

    std::string llamacpp_device = options.get_option("llamacpp_device");
    // "auto" is kept by the option layers so it can override an inherited device;
    // llama-server has no such device name, so it means "pass no --device".
    if (llamacpp_device == "auto") {
        llamacpp_device.clear();
    }
    std::string llamacpp_backend_option = options.get_option("llamacpp_backend");
    std::string llamacpp_backend = resolve_llamacpp_backend(llamacpp_backend_option);
    std::string llamacpp_args = options.get_option("llamacpp_args");

    RuntimeConfig::validate_backend_choice("llamacpp", llamacpp_backend_option);

    LOG(INFO, "LlamaCpp") << "Using LlamaCpp Backend: " << llamacpp_backend << std::endl;

    bool use_gpu = (llamacpp_backend != "cpu");

    // Update device type based on the actual backend selected.
    device_type_ = use_gpu ? DEVICE_GPU : DEVICE_CPU;

    const ContainerPolicy* container = llamacpp::descriptor.container_for(llamacpp_backend);
    if (container && model_info.extra<bool>("hf_load", false)) {
        throw std::runtime_error(
            "Model '" + model_name + "' has llama-server download its own weights, which llamacpp:" +
            llamacpp_backend + " cannot do from its container's private network. "
            "Load it on a llamacpp backend that runs on the host.");
    }

#ifdef __linux__
    const std::string effective_device = llamacpp_device.empty()
        ? utils::get_environment_variable_utf8("LLAMA_ARG_DEVICE") : llamacpp_device;
    if (!container && llamacpp_backend == "rocm-stable" && effective_device != "none") {
        const auto visible_archs = SystemInfo::get_rocr_visible_archs();
        if (visible_archs.size() > 1) {
            const auto family = SystemInfo::rocm_asset_family(visible_archs.front());
            if (std::any_of(visible_archs.begin() + 1, visible_archs.end(), [&family](const auto& arch) {
                    return SystemInfo::rocm_asset_family(arch) != family;
                })) {
                throw ConfigurationException(
                    "llama.cpp ROCm stable cannot use one runtime across the GPU architectures in "
                    "ROCR_VISIBLE_DEVICES. Restrict ROCR_VISIBLE_DEVICES to GPUs from one ROCm "
                    "asset family before selecting a llama.cpp device.");
            }
        }
    }
#endif

    // Install llama-server if needed (use per-model backend)
    backend_manager_->install_backend(llamacpp::spec()->recipe, llamacpp_backend);

    // The Router sized an auto context before this install. The split depends on
    // the installed build (for CUDA, its SM set) and on current free memory, so
    // resolve it again from a fresh baseline whenever a split is known.
    if (llamacpp_gpu_api(llamacpp_backend) != LlamacppGpuApi::None && ctx_size_is_auto()) {
        RecipeOptions auto_options = options;
        auto_options.set_option("ctx_size", -1);
        const auto fresh = resolve_auto_ctx_size_detailed(auto_options, model_info);
        // A deferred first CUDA load must pass the minimum even if no split materialized.
        const bool refresh = fresh.split.has_value() || ctx_size == -1;
        const int64_t target = refresh
            ? parallel::per_request_auto_context(fresh.value(), parallel_requests)
            : fresh.value();
        if (refresh && target > 0 && target != ctx_size) {
            ctx_size = static_cast<int>((std::min)(target,
                static_cast<int64_t>((std::numeric_limits<int>::max)())));
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                recipe_options_.set_option("ctx_size", ctx_size);
            }
            LOG(INFO, "LlamaCpp") << "Auto-tune ctx_size re-resolved to " << ctx_size
                                 << " after backend installation" << std::endl;
        }
    }

    // Use pre-resolved GGUF path. Skipped for hf_load models because llama-server
    // sources the weights itself via -hf; those models may not have local files.
    std::string gguf_path = model_info.resolved_path();
    if (gguf_path.empty() && !model_info.extra<bool>("hf_load", false)) {
        throw std::runtime_error("GGUF file not found for checkpoint: " + model_info.checkpoint());
    }

    if (!gguf_path.empty()) {
        LOG(DEBUG, "LlamaCpp") << "Using GGUF: " << gguf_path << std::endl;
    }

    // Get mmproj path for vision models and drafter path for mtp or other drafting strategies
    std::string mmproj_path = model_info.resolved_path("mmproj");
    std::string draft_path = model_info.resolved_path("draft");
    std::string lora_path = model_info.resolved_path("lora");

    port_ = choose_port();

    std::string executable =
        container ? "" : BackendUtils::get_backend_binary_path(*llamacpp::spec(), llamacpp_backend);

    bool supports_embeddings = (model_info.type == ModelType::EMBEDDING);
    bool supports_reranking = (model_info.type == ModelType::RERANKING);
    decision_model_ = has_label(model_info.labels, "systemone");
    decision_type_ = model_info.gguf.decision_type;
    decision_max_head_tokens_ = model_info.gguf.decision_max_head_tokens;
    if (decision_model_ && model_info.gguf.architecture.empty()) {
        LOG(WARNING, "LlamaCpp") << "Could not read the GGUF header of decision model '"
                                 << model_info.model_name << "', so if it is an encoder it "
                                 << "keeps llama-server's default batch sizes" << std::endl;
    }
    rule_head_.reset();
    {
        std::lock_guard<std::mutex> lock(rule_head_counts_mutex_);
        rule_head_counts_.reset();
        rule_head_label_tokens_.clear();
    }
    if (is_rule_head_router_model(model_info)) {
        const std::string rule_head_path = model_info.resolved_path("rulehead");
        if (rule_head_path.empty()) {
            throw std::runtime_error(llamacpp::missing_rule_head_message(
                model_name, model_info.checkpoint("rulehead")));
        }
        std::ifstream in(path_from_utf8(rule_head_path), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
        if (!in.good() && !in.eof()) {
            throw std::runtime_error("Could not read the rule head file " + rule_head_path);
        }
        rule_head_ = std::make_shared<const llamacpp::RuleHead>(
            llamacpp::parse_rule_head(bytes, model_info.gguf.embedding_length));
        LOG(INFO, "LlamaCpp") << "Prompt-router encoder: lemond applies its rule head ("
                              << rule_head_->proj << "x" << rule_head_->hidden
                              << ") to llama-server's token vectors" << std::endl;
    }

    encoder_max_input_tokens_ = 0;
    const bool encoder_decision_model = is_encoder_decision_model(model_info);
    if (encoder_decision_model) {
        const int capped = llamacpp::encoder_decision_ctx_size(ctx_size, model_info.max_context_window);
        if (capped != ctx_size) {
            LOG(INFO, "LlamaCpp") << "Encoder decision model: using its trained context of " << capped
                                  << " tokens instead of " << ctx_size << std::endl;
            ctx_size = capped;
        }
    }
    if (rule_head_) {
        const int window = llamacpp::rule_head_ctx_size(ctx_size);
        if (window != ctx_size) {
            LOG(INFO, "LlamaCpp") << "Prompt-router encoder: ctx_size " << ctx_size
                                  << " means its default window of " << window << " tokens"
                                  << std::endl;
            ctx_size = window;
        }
    }

    // For embedding models, use a larger context size to support longer individual
    // strings. Embedding requests can include multiple strings in a batch, and each
    // string needs to fit within the context window.
    if (supports_embeddings && ctx_size < EMBEDDING_CTX_SIZE) {
        ctx_size = EMBEDDING_CTX_SIZE;
    }

    // Build command arguments while tracking reserved flags
    std::vector<std::string> args;
    std::set<std::string> reserved_flags;

    // hf_load delegates model+mmproj resolution to llama-server's -hf flag. This
    // is required for models like Qwen2.5-Omni where the manual -m + --mmproj
    // path rejects audio content parts in /v1/chat/completions — the -hf path
    // drives the dual-clip (vision+audio) context correctly.
    if (model_info.extra<bool>("hf_load", false)) {
        push_arg(args, reserved_flags, "-hf", model_info.checkpoint(),
                 std::vector<std::string>{"--hf-repo", "-mr", "--hf-file", "-mf"});
    } else {
        push_arg(args, reserved_flags, "-m", gguf_path, std::vector<std::string>{"--model"});
    }
    push_arg(args, reserved_flags, "--ctx-size",
             std::to_string(parallel::total_llama_context(ctx_size, parallel_requests)),
             std::vector<std::string>{"-c"});
    if (parallel_requests >= 1) {
        // An explicit count is applied even when it is one, so a custom -np in
        // llamacpp_args cannot silently replace it and the slot check below can
        // verify what actually started. Zero keeps llama-server's own default.
        push_arg(args, reserved_flags, "--parallel", std::to_string(parallel_requests),
                 std::vector<std::string>{"-np"});
    } else {
        const json merge_args_value = options.get_option("merge_args");
        const bool merge_args =
            merge_args_value.is_boolean() ? merge_args_value.get<bool>() : true;
        if (merge_args && !custom_args_has_flag(parse_custom_args(llamacpp_args), "--parallel") &&
            !custom_args_has_flag(parse_custom_args(llamacpp_args), "-np")) {
            // Keep the generated default out of editable llamacpp_args.
            push_arg(args, reserved_flags, "--parallel", "1", std::vector<std::string>{"-np"});
        }
    }
    if (parallel_requests > 1) {
        if (model_info.type != ModelType::LLM || supports_embeddings || supports_reranking ||
            decision_model_ || encoder_decision_model) {
            throw std::invalid_argument(std::string(parallel::kOption) +
                                        " is only available for chat models");
        }
        // A separate KV cache per slot gives every request the whole ctx_size.
        // In a unified buffer, requests that together outgrow it all fail.
        push_arg(args, reserved_flags, "--no-kv-unified",
                 std::vector<std::string>{"-no-kvu", "--kv-unified", "-kvu"});
        push_reserved(reserved_flags, "--slots", std::vector<std::string>{"--no-slots"});
    }

    bool resolve_rocm_pci = false;
#ifdef _WIN32
    resolve_rocm_pci = !container && is_llamacpp_rocm_backend(llamacpp_backend) &&
                      llamacpp_device.find(':') != std::string::npos;
#endif
    std::optional<CudaUuidSelection> cuda_uuid_selection;
    if (is_llamacpp_cuda_backend(llamacpp_backend) && has_cuda_uuid_selection(llamacpp_device)) {
        const auto gpus = create_system_info()->get_nvidia_gpu_devices();
        cuda_uuid_selection = resolve_cuda_uuid_selection(llamacpp_device, gpus);

        // A failed/offline upgrade can leave an older single-SM archive installed.
        // Never start that binary on an explicitly selected incompatible GPU.
        const auto installed_arch = BackendUtils::get_installed_llamacpp_cuda_asset_arch();
        if (!installed_arch.empty()) {
            const auto compatible = SystemInfo::get_cuda_device_indices_for_arch(installed_arch);
            for (const auto pos : cuda_uuid_selection->positions) {
                const auto& gpu = gpus[pos];
                const int index = gpu.index >= 0 ? gpu.index : static_cast<int>(pos);
                if (std::find(compatible.begin(), compatible.end(), index) == compatible.end()) {
                    throw std::invalid_argument("Selected GPU " + gpu.uuid +
                        " is incompatible with the installed llama.cpp CUDA asset " + installed_arch);
                }
            }
        }
        push_arg(args, reserved_flags, "--device", cuda_uuid_selection->llama_devices);
    } else if (!llamacpp_device.empty() && !resolve_rocm_pci) {
        BackendUtils::validate_device_backend_match(device_api(llamacpp_backend), llamacpp_device);
        push_arg(args, reserved_flags, "--device", llamacpp_device);
    }
    push_reserved(reserved_flags, "--device", std::vector<std::string>{"-dev"});

    push_arg(args, reserved_flags, "--port", std::to_string(port_));
    if (container) {
        push_arg(args, reserved_flags, "--host", "0.0.0.0");
    }
    push_arg(args, reserved_flags, "--jinja", std::vector<std::string>{"--no-jinja"});
    push_arg(args, reserved_flags, "--metrics");

    // To detect silent CPU fallback, raise llama-server verbosity in debug so the
    // device-selection lines ("llama_prepare_model_devices: using device ...",
    // "offloaded N/N layers to GPU") are emitted. At the default threshold they are suppressed.
    if (is_debug()) {
        args.push_back("-lv");
        args.push_back("4");
    }

    LOG(DEBUG, "LlamaCpp") << "Using backend: " << llamacpp_backend << "\n"
            << "[LlamaCpp] Use GPU: " << (use_gpu ? "true" : "false") << std::endl;

    // --no-mmproj is the one projector flag users may pass: it loads a vision
    // model text-only so the projector's memory is not spent.
    const bool disable_mmproj =
        custom_args_has_flag(parse_custom_args(llamacpp_args), "--no-mmproj");

    // Add mmproj file if present (for vision models). Skip when hf_load is set —
    // llama-server resolves the mmproj companion itself from the HF repo.
    if (disable_mmproj) {
        if (!mmproj_path.empty()) {
            LOG(INFO, "LlamaCpp") << "--no-mmproj requested, loading without the vision projector" << std::endl;
        }
    } else if (!mmproj_path.empty() && !model_info.extra<bool>("hf_load", false)) {
        push_arg(args, reserved_flags, "--mmproj", mmproj_path);
        if (!use_gpu) {
            LOG(DEBUG, "LlamaCpp") << "Skipping mmproj argument since GPU mode is not enabled" << std::endl;
            push_arg(args, reserved_flags, "--no-mmproj-offload");
        }
    }
    push_reserved(reserved_flags, "--mmproj", std::vector<std::string>{"-mm", "-mmu", "--mmproj-url", "--mmproj-auto", "--no-mmproj-auto"});

    const bool has_dflash_label =
        std::find(model_info.labels.begin(), model_info.labels.end(), "dflash") != model_info.labels.end();
    const bool is_dflash_draft =
        !draft_path.empty() && is_dflash_draft_checkpoint(model_info.checkpoint("draft"));
    const bool use_draft_checkpoint =
        !draft_path.empty() && (!is_dflash_draft || has_dflash_label);

    if (use_draft_checkpoint) {
        push_arg(args, reserved_flags, "--model-draft", draft_path);
    }
    push_reserved(reserved_flags, "--model-draft", std::vector<std::string>{"-md", "--spec-draft-model"});

    // Not reserved: llama-server stacks repeated --lora flags, so llamacpp_args
    // can still add adapters on top of the registered one.
    if (!lora_path.empty()) {
        args.push_back("--lora");
        args.push_back(lora_path);
    }

    // Add embeddings support if the model supports it
    if (supports_embeddings || rule_head_) {
        LOG(INFO, "LlamaCpp") << "Model supports embeddings, adding --embeddings flag" << std::endl;
        push_arg(args, reserved_flags, "--embeddings");
    }
    push_reserved(reserved_flags, "--embeddings", std::vector<std::string>{"--embedding"});
    if (rule_head_) {
        push_arg(args, reserved_flags, "--pooling", "none");
    }

    // Add reranking support if the model supports it
    if (supports_reranking) {
        LOG(INFO, "LlamaCpp") << "Model supports reranking, adding --reranking flag" << std::endl;
        push_arg(args, reserved_flags, "--reranking");
    }
    push_reserved(reserved_flags, "--reranking", std::vector<std::string>{"--rerank"});

    // An encoder decision model reads its whole input in one physical batch, so
    // the default -ub 512 rejects any state longer than about 500 tokens.
    // llama-server switches these models to embedding mode on its own, so no
    // --embeddings flag is added.
    if (encoder_decision_model || rule_head_) {
        const llamacpp::SingleBatchPlan batch =
            llamacpp::plan_single_batch(ctx_size, parse_custom_args(llamacpp_args));
        if (batch.add_batch_size) {
            push_arg(args, reserved_flags, "-b", std::to_string(batch.batch_size),
                     std::vector<std::string>{"--batch-size"});
        }
        if (batch.add_ubatch_size) {
            push_arg(args, reserved_flags, "-ub", std::to_string(batch.batch_size),
                     std::vector<std::string>{"--ubatch-size"});
        }
        if (batch.max_input_tokens < ctx_size) {
            LOG(INFO, "LlamaCpp") << "Encoder decision model reads up to "
                                  << batch.max_input_tokens << " tokens per input (context "
                                  << ctx_size << "); raise it with -b and -ub in llamacpp_args"
                                  << std::endl;
        } else {
            LOG(INFO, "LlamaCpp") << "Encoder decision model, batch sizes cover the context ("
                                  << ctx_size << " tokens)" << std::endl;
        }
        encoder_max_input_tokens_ = batch.max_input_tokens;
    }

    // Validate and append custom arguments
    if (!llamacpp_args.empty()) {
        std::string validation_error = validate_custom_args(llamacpp_args, reserved_flags);
        if (!validation_error.empty()) {
            throw std::invalid_argument(
                "Invalid custom llama-server arguments:\n" + validation_error
            );
        }

        LOG(DEBUG, "LlamaCpp") << "Adding custom arguments: " << llamacpp_args << std::endl;
        std::vector<std::string> custom_args_vec = parse_custom_args(llamacpp_args);
        args.insert(args.end(), custom_args_vec.begin(), custom_args_vec.end());
    }

    if (container) {
        LOG(INFO, "LlamaCpp") << "Starting llama-server..." << std::endl;
        ServerCommand command;
        command.program = llamacpp::descriptor.binary;
        command.args = std::move(args);
        for (const std::string& path : {gguf_path, mmproj_path,
                                        use_draft_checkpoint ? draft_path : std::string(),
                                        lora_path}) {
            if (!path.empty()) {
                const auto files = gguf_files(path);
                command.model_files.insert(command.model_files.end(), files.begin(), files.end());
            }
        }
        command.port = port_;

        const bool inherit_output = (log_level_ == "info") || is_debug();
        start_server(std::make_unique<ContainerProcess>(
                         ProcessOutput{inherit_output, true}, llamacpp::descriptor.recipe,
                         llamacpp_backend, model_name, *container,
                         BackendUtils::get_backend_image(llamacpp::descriptor.recipe,
                                                         llamacpp_backend)),
                     command);
        if (!supports_embeddings && !supports_reranking && !decision_model_) {
            chat_context_capacity_ = chat_context::llama_capacity(read_context_metadata("/props"));
            report_parallel_requests(parallel_requests, ctx_size);
        }
        if (model_info.type == ModelType::LLM) {
            set_reasoning_effort_levels(reasoning::from_llamacpp_props(read_reasoning_metadata("/props")));
        }
        LOG(DEBUG, "LlamaCpp") << "Model loaded on port " << get_backend_port() << std::endl;
        return;
    }

    // For ROCm on Linux, set LD_LIBRARY_PATH to include the ROCm library directory
    std::vector<std::pair<std::string, std::string>> env_vars;
    if (cuda_uuid_selection) {
        env_vars.emplace_back("CUDA_VISIBLE_DEVICES", cuda_uuid_selection->visible_devices);
        LOG(INFO, "LlamaCpp") << "Selecting " << llamacpp_device
            << " via CUDA_VISIBLE_DEVICES=" << cuda_uuid_selection->visible_devices
            << " --device " << cuda_uuid_selection->llama_devices << std::endl;
    }
#ifndef _WIN32
    if (is_llamacpp_rocm_backend(llamacpp_backend)) {
        // Get the directory containing the executable (where ROCm .so files are)
        fs::path exe_dir = fs::path(executable).parent_path();
        std::string lib_path = exe_dir.string();

        if (llamacpp_backend == "rocm-stable") {
            std::string rocm_arch = SystemInfo::get_rocm_arch();
            if (!rocm_arch.empty()) {
                std::string therock_dirs = BackendUtils::join_runtime_dirs(
                    BackendUtils::get_therock_lib_paths(rocm_arch));
                if (!therock_dirs.empty()) {
                    lib_path = therock_dirs + ":" + lib_path;
                }
            }
        }

        // Preserve existing LD_LIBRARY_PATH if it exists
        const char* existing_ld_path = std::getenv("LD_LIBRARY_PATH");
        if (existing_ld_path && strlen(existing_ld_path) > 0) {
            lib_path = lib_path + ":" + std::string(existing_ld_path);
        }

        env_vars.push_back({"LD_LIBRARY_PATH", lib_path});
        LOG(DEBUG, "LlamaCpp") << "Setting LD_LIBRARY_PATH=" << lib_path << std::endl;
    } else if (is_llamacpp_cuda_backend(llamacpp_backend)) {
        // The llama.cpp-builds Linux tarballs ship the bundled CUDA runtime
        // (libcudart.so, libcublas.so, etc.) alongside llama-server, so add the
        // executable's directory to LD_LIBRARY_PATH like we do for ROCm.
        fs::path exe_dir = fs::path(executable).parent_path();
        std::string lib_path = exe_dir.string();

        const char* existing_ld_path = std::getenv("LD_LIBRARY_PATH");
        if (existing_ld_path && strlen(existing_ld_path) > 0) {
            lib_path = lib_path + ":" + std::string(existing_ld_path);
        }

        env_vars.push_back({"LD_LIBRARY_PATH", lib_path});
        LOG(DEBUG, "LlamaCpp") << "Setting LD_LIBRARY_PATH=" << lib_path << std::endl;
    }
#else
    // For ROCm on Windows with gfx1151, set OCL_SET_SVMSIZE
    // This is a patch to enable loading larger models
    if (is_llamacpp_rocm_backend(llamacpp_backend)) {
        std::string new_path;

        if (llamacpp_backend == "rocm-stable") {
            std::string rocm_arch = SystemInfo::get_rocm_arch();
            if (!rocm_arch.empty()) {
                // Prepend ALL TheRock runtime dirs (not just _rocm_sdk_core/bin) so
                // HIP + BLAS DLLs resolve; _rocm_sdk_core/bin alone → STATUS_DLL_NOT_FOUND.
                std::string therock_dirs = BackendUtils::join_runtime_dirs(
                    BackendUtils::get_therock_lib_paths(rocm_arch));
                if (!therock_dirs.empty()) {
                    new_path = therock_dirs;
                }
            }
        }

        if (!new_path.empty()) {
            const char* existing_path = std::getenv("PATH");
            if (existing_path && strlen(existing_path) > 0) {
                new_path += ";" + std::string(existing_path);
            }
            env_vars.push_back({"PATH", new_path});
        }

        // Windows DLL search order checks System32 BEFORE PATH, so a stale
        // System32 amdhip64_7.dll shadows the TheRock runtime on PATH. Copying
        // to the exe directory overrides both.
        if (llamacpp_backend == "rocm-stable") {
            std::string rocm_arch = SystemInfo::get_rocm_arch();
            if (!rocm_arch.empty()) {
                BackendUtils::stage_therock_hip_runtime(
                    rocm_arch, fs::path(executable).parent_path());
            }
        }

        std::string arch = lemon::SystemInfo::get_rocm_arch();
        if ((arch == "gfx1151") || (arch == "gfx1152")){
            env_vars.push_back({"OCL_SET_SVM_SIZE", "262144"});
            LOG(DEBUG, "LlamaCpp") << "Setting OCL_SET_SVM_SIZE=262144 for gfx1151/gfx1152 (enables loading larger models)" << std::endl;
        }
    } else if (is_llamacpp_cuda_backend(llamacpp_backend)) {
        // CUDA Windows builds bundle cudart64_*.dll, cublas64_*.dll, etc. next to
        // llama-server.exe. Prepend the executable directory to PATH so the loader
        // resolves them before any system-wide CUDA install.
        fs::path exe_dir = fs::absolute(fs::path(executable)).parent_path();
        std::string new_path = path_to_utf8(exe_dir);

        const char* existing_path = std::getenv("PATH");
        if (existing_path && strlen(existing_path) > 0) {
            new_path += ";" + std::string(existing_path);
        }
        env_vars.push_back({"PATH", new_path});
        LOG(DEBUG, "LlamaCpp") << "Prepending CUDA exe dir to PATH: " << path_to_utf8(exe_dir) << std::endl;
    }
#endif

    if (is_llamacpp_cuda_backend(llamacpp_backend)) {
        std::string existing_llama_device = utils::get_environment_variable_utf8("LLAMA_ARG_DEVICE");
        const bool has_llama_device_override = !existing_llama_device.empty();

        bool skip_visible_devices = false;
        if (!llamacpp_device.empty()) {
            LOG(INFO, "LlamaCpp")
                << "Using explicit llama.cpp CUDA device selection: " << llamacpp_device
                << std::endl;
            skip_visible_devices = true;
        } else if (has_llama_device_override) {
            LOG(INFO, "LlamaCpp")
                << "Respecting existing LLAMA_ARG_DEVICE=" << existing_llama_device
                << std::endl;
            skip_visible_devices = true;
        }
        // Use the archive that was actually installed, not the desired target:
        // an offline/failed upgrade may have kept a working older single-SM binary.
        const auto installed_arch = BackendUtils::get_installed_llamacpp_cuda_asset_arch();
        BackendUtils::apply_cuda_env_vars(env_vars, "LlamaCpp", skip_visible_devices,
                                          installed_arch);
    }

#ifdef __APPLE__
    // Forward GGML_METAL_NO_RESIDENCY to llama-server if set in the parent
    // environment. Metal residency sets crash on paravirtualized GPUs (e.g.
    // GitHub Actions macOS runners with MTLGPUFamilyApple5).
    const char* no_residency = std::getenv("GGML_METAL_NO_RESIDENCY");
    if (no_residency) {
        env_vars.push_back({"GGML_METAL_NO_RESIDENCY", no_residency});
        LOG(DEBUG, "LlamaCpp") << "Forwarding GGML_METAL_NO_RESIDENCY=" << no_residency << std::endl;
    }

    // Ensure HOME is set in the child. llama.cpp b8884+ (libllama-common's
    // fs_get_cache_directory / hf_cache::migrate_old_cache_to_hf_cache)
    // calls getenv("HOME") during CLI arg parsing and passes the result
    // straight into std::string without a NULL check, segfaulting when
    // HOME is unset. LaunchDaemons installed at /Library/LaunchDaemons/
    // get a minimal env from launchd and do not inherit HOME, so llama-server
    // crashes before the model ever loads. Terminal/sudo spawns preserve
    // HOME and do not hit this.
    //
    // Upstream fix in flight: https://github.com/ggml-org/llama.cpp/pull/22263
    // Once that PR merges and lemonade's pinned llama.cpp version (in
    // src/cpp/resources/backend_versions.json) includes it, this HOME
    // fallback can be deleted.
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        struct passwd* pw = getpwuid(getuid());
        std::string fallback_home = (pw && pw->pw_dir) ? pw->pw_dir : "/var/root";
        env_vars.push_back({"HOME", fallback_home});
        LOG(DEBUG, "LlamaCpp") << "Parent HOME unset; setting child HOME=" << fallback_home << std::endl;
    }
#endif

    // Start process (inherit output if debug logging enabled, filter health check spam)
    // Keep llama-server output visible at info log level.
    std::string process_executable = executable;
    std::string working_dir;
#ifdef _WIN32
    // Avoid inheriting a protected launcher cwd while keeping Linux/macOS behavior unchanged.
    fs::path executable_path = fs::absolute(fs::path(executable));
    if (resolve_rocm_pci) {
        try {
            const auto runtime_device = resolve_windows_rocm_pci_pin(
                llamacpp_device, executable_path.parent_path(), env_vars);
            LOG(INFO, "LlamaCpp") << "Resolved ROCm PCI device " << llamacpp_device
                                 << " to " << runtime_device << std::endl;
            push_arg(args, reserved_flags, "--device", runtime_device);
        } catch (const std::exception& e) {
            throw ConfigurationException(std::string("Windows ROCm PCI resolution failed: ") + e.what());
        }
    }
    process_executable = path_to_utf8(executable_path);
    working_dir = path_to_utf8(executable_path.parent_path());
#endif

    ServerCommand command;
    command.program = process_executable;
    command.args = std::move(args);
    command.env = std::move(env_vars);
    command.port = port_;

    LOG(INFO, "LlamaCpp") << "Starting llama-server..." << std::endl;
    bool inherit_llama_output = (log_level_ == "info") || is_debug();
    start_server(
        std::make_unique<NativeProcess>(ProcessOutput{inherit_llama_output, true}, working_dir),
        command);
    if (!supports_embeddings && !supports_reranking && !decision_model_) {
        chat_context_capacity_ = chat_context::llama_capacity(read_context_metadata("/props"));
        report_parallel_requests(parallel_requests, ctx_size);
    }
    if (model_info.type == ModelType::LLM) {
        set_reasoning_effort_levels(reasoning::from_llamacpp_props(read_reasoning_metadata("/props")));
    }
}

void LlamaCppServer::report_parallel_requests(int requests, int ctx_size) {
    const json slots = read_context_metadata("/slots");
    if (requests >= 1) {
        const std::string problem = parallel::llama_slots_problem(slots, requests, ctx_size);
        if (!problem.empty()) {
            stop_server();
            const std::string message =
                "llama.cpp did not start " + std::to_string(requests) + " parallel requests of " +
                std::to_string(ctx_size) + " tokens each: " + problem +
                ". Check the llama.cpp backend version, llamacpp_args and memory.";
            // A wrong slot count repeats on every attempt, so it must not evict
            // other models. Slots that are too small may be short of memory.
            if (!slots.is_array() || slots.size() != static_cast<std::size_t>(requests)) {
                throw ConfigurationException(message);
            }
            throw std::runtime_error(message);
        }
    }
    parallel_report_ =
        parallel::llama_report(slots, get_launch_command(), chat_context_capacity_).to_json();
}

json LlamaCppServer::normalize_response_model(json response, const json& request) const {
    if (response.is_object() && response.contains("model")) {
        response["model"] = request.value("model", get_model_name());
    }
    return response;
}

json LlamaCppServer::chat_completion(const json& request) {
    return normalize_response_model(
        forward_request("/v1/chat/completions",
                        llamacpp::sanitize_tool_schema_limits(
                            JsonUtils::with_legacy_max_tokens_alias(request))),
        request);
}

json LlamaCppServer::completion(const json& request) {
    return normalize_response_model(
        forward_request("/v1/completions",
                        JsonUtils::with_legacy_max_tokens_alias(request)),
        request);
}

json LlamaCppServer::embeddings(const json& request) {
    return forward_request("/v1/embeddings", request);
}

json LlamaCppServer::reranking(const json& request) {
    return forward_request("/v1/rerank", request);
}

json LlamaCppServer::unsupported_decision_request(const std::string& operation) const {
    return ErrorResponse::from_exception(UnsupportedOperationException(
        operation, "llama.cpp model '" + get_model_name() +
                       "', which is not a SystemOne decision model"));
}

json LlamaCppServer::classify(const json& request) {
    if (rule_head_) {
        return classify_with_rule_head(request);
    }
    if (!decision_model_) {
        return unsupported_decision_request("Classification");
    }
    const json text = request.contains("text") ? request["text"] : request.value("input", json());
    if (!text.is_string()) {
        return systemone::invalid_decision_request("Missing 'input' (or 'text') string in classify request");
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

json LlamaCppServer::classify_with_rule_head(const json& request) {
    const json text = request.contains("text") ? request["text"] : request.value("input", json());
    if (!text.is_string()) {
        return systemone::invalid_decision_request("Missing 'input' (or 'text') string in classify request");
    }
    if (!request.contains("labels") || !request["labels"].is_array() || request["labels"].empty()) {
        return systemone::invalid_decision_request(
            "this model scores a label list supplied per request; include a non-empty "
            "\"labels\" array in the request body");
    }
    std::vector<std::string> labels;
    for (const auto& label : request["labels"]) {
        if (!label.is_string()) {
            return systemone::invalid_decision_request("\"labels\" must be an array of strings");
        }
        labels.push_back(label.get<std::string>());
    }
    if (const std::string reason = validate_label_list(labels); !reason.empty()) {
        return systemone::invalid_decision_request(reason);
    }
    const int top_k = request.contains("top_k") && request["top_k"].is_number_integer()
                          ? request["top_k"].get<int>()
                          : 0;

    if (encoder_max_input_tokens_ <= 0) {
        return ErrorResponse::create("the prompt-router encoder has no token window",
                                     ErrorType::BACKEND_ERROR);
    }
    const size_t window = static_cast<size_t>(encoder_max_input_tokens_);

    // Carries llama-server's own error response out of the tokenizer callback.
    struct TokenizeFailure {
        json response;
    };
    auto tokens_of = [this](const std::string& content, bool add_special) {
        json body = {{"content", content}, {"add_special", add_special}};
        if (!add_special) body["with_pieces"] = true;
        json response = tokenize(body);
        if (response.contains("error")) throw TokenizeFailure{std::move(response)};
        return response.value("tokens", json());
    };

    try {
        RuleHeadCounts counts;
        {
            std::lock_guard<std::mutex> lock(rule_head_counts_mutex_);
            if (!rule_head_counts_) {
                RuleHeadCounts fresh;
                fresh.specials = tokens_of("", true).size();
                fresh.elision = tokens_of("\n...\n", false).size();
                const json with_special = tokens_of("a", true);
                const json plain = tokens_of("a", false);
                try {
                    fresh.lead = llamacpp::special_token_lead(with_special, plain);
                    fresh.one_call = with_special.size() == plain.size() + fresh.specials;
                } catch (const std::runtime_error&) {
                    fresh.one_call = false;
                }
                rule_head_counts_ = fresh;
            }
            counts = *rule_head_counts_;
        }

        // One add_special call gives the ids for /embedding and the pieces for the
        // spans, so the last prompt that the fit tokenizes is not tokenized again.
        const std::string label_block = llamacpp::build_router_input(labels, "").text;
        std::string last_content;
        json last_with_special;
        auto pieces_of = [&](const std::string& content) -> json {
            const bool is_label_block = content == label_block;
            if (is_label_block) {
                std::lock_guard<std::mutex> lock(rule_head_counts_mutex_);
                const auto cached = rule_head_label_tokens_.find(content);
                if (cached != rule_head_label_tokens_.end()) return cached->second;
            }
            json plain;
            if (counts.one_call) {
                json response = tokenize(
                    json{{"content", content}, {"add_special", true}, {"with_pieces", true}});
                if (response.contains("error")) throw TokenizeFailure{std::move(response)};
                json with_special = response.value("tokens", json());
                plain = llamacpp::strip_special_tokens(with_special, counts.lead, counts.specials);
                last_content = content;
                last_with_special = std::move(with_special);
            } else {
                plain = tokens_of(content, false);
            }
            if (is_label_block && plain.is_array() && plain.size() <= window) {
                std::lock_guard<std::mutex> lock(rule_head_counts_mutex_);
                if (rule_head_label_tokens_.size() >= MAX_CACHED_LABEL_BLOCKS) {
                    rule_head_label_tokens_.clear();
                }
                rule_head_label_tokens_.emplace(content, plain);
            }
            return plain;
        };

        const llamacpp::RouterFit fit = llamacpp::fit_router_input(
            labels, text.get<std::string>(), window, counts.specials, counts.elision, pieces_of);
        bool truncated = fit.truncated;

        llamacpp::RouterTokens tokens = llamacpp::router_tokens(
            last_content == fit.input.text ? last_with_special : tokens_of(fit.input.text, true),
            fit.tokens, fit.input.text.size());
        if (tokens.ids.size() > window) {
            tokens.ids.resize(window);
            tokens.spans.resize(window);
            truncated = true;
        }
        const llamacpp::RouterTokenGroups groups =
            llamacpp::group_router_tokens(fit.input, tokens.spans, labels);

        json embedded = forward_request("/embedding", json{{"content", tokens.ids}});
        if (embedded.is_object() && embedded.contains("error")) {
            return encoder_max_input_tokens_ > 0
                       ? llamacpp::map_encoder_overflow_error(std::move(embedded),
                                                              encoder_max_input_tokens_)
                       : embedded;
        }
        if (!embedded.is_array() || embedded.empty() || !embedded[0].is_object() ||
            !embedded[0].contains("embedding")) {
            throw std::runtime_error("llama-server /embedding returned no token vectors");
        }
        const std::vector<double> probabilities = llamacpp::score_router_labels(
            *rule_head_, embedded[0]["embedding"], tokens.ids.size(), groups);
        return llamacpp::router_classify_response(labels, probabilities, top_k, truncated);
    } catch (const TokenizeFailure& failure) {
        return failure.response;
    } catch (const std::invalid_argument& e) {
        return systemone::invalid_decision_request(e.what());
    } catch (const std::exception& e) {
        return ErrorResponse::create(e.what(), ErrorType::BACKEND_ERROR);
    }
}

std::optional<json> LlamaCppServer::laya_cut_error(const nlohmann::ordered_json& body) {
    if (decision_type_ != "laya" || decision_max_head_tokens_ <= 0) {
        return std::nullopt;
    }
    const std::string uncounted =
        "could not count the tokens of the question, so lemond cannot check that the model "
        "reads it whole";
    auto count_tokens = [this, &uncounted](const std::string& content) {
        const json counted = tokenize(json{{"content", content}});
        if (!counted.contains("tokens") || !counted["tokens"].is_array()) {
            throw std::runtime_error(uncounted);
        }
        return counted["tokens"].size();
    };
    const std::vector<llamacpp::LayaQuestionText> questions = llamacpp::laya_question_texts(body);
    for (const auto& question : questions) {
        std::vector<size_t> option_bytes;
        for (const auto& option : question.options) option_bytes.push_back(1 + option.size());
        // A byte-level BPE never has more tokens than bytes, so a short question
        // needs no /tokenize round trip.
        if (llamacpp::laya_cut(question, option_bytes, question.question.size(),
                               decision_max_head_tokens_).empty()) {
            continue;
        }
        std::vector<size_t> option_tokens;
        size_t question_tokens = 0;
        try {
            for (const auto& option : question.options) {
                option_tokens.push_back(count_tokens(" " + option));
            }
            question_tokens = count_tokens(question.question);
        } catch (const std::exception& e) {
            const std::string reason = e.what();
            return ErrorResponse::create(reason == uncounted ? reason : uncounted + ": " + reason,
                                         ErrorType::BACKEND_ERROR);
        }
        const std::string cut = llamacpp::laya_cut(question, option_tokens, question_tokens,
                                                   decision_max_head_tokens_);
        if (!cut.empty()) {
            return systemone::invalid_decision_request(
                questions.size() > 1 ? "question '" + question.id + "': " + cut : cut);
        }
    }
    return std::nullopt;
}

nlohmann::ordered_json LlamaCppServer::decide(const nlohmann::ordered_json& body) {
    // ort-server refuses a label it would cut; laya cuts options and the question
    // silently, so refuse them here.
    if (const auto error = laya_cut_error(body)) {
        return nlohmann::ordered_json(*error);
    }
    nlohmann::ordered_json response = forward_systemone(body);
    if (!response.contains("error")) {
        llamacpp::mark_answers_truncated(response, decision_type_, body);
    }
    return response;
}

nlohmann::ordered_json LlamaCppServer::systemone(const nlohmann::ordered_json& request) {
    if (!decision_model_) {
        return unsupported_decision_request("SystemOne");
    }
    // As normalize_response_model, without re-sorting the answer.
    nlohmann::ordered_json response = decide(request);
    if (response.is_object() && response.contains("model")) {
        response["model"] = request.value("model", get_model_name());
    }
    return response;
}

nlohmann::ordered_json LlamaCppServer::forward_systemone(const nlohmann::ordered_json& body) {
    nlohmann::ordered_json response = forward_ordered_request("/v1/systemone", body);
    if (encoder_max_input_tokens_ > 0 && response.contains("error")) {
        response = llamacpp::map_encoder_overflow_error(json(response), encoder_max_input_tokens_);
    }
    return response;
}

json LlamaCppServer::get_slots() {
    return forward_get_request("/slots");
}

json LlamaCppServer::slots_action(int slot_id, const std::string& action, const json& request_body) {
    return forward_request("/slots/" + std::to_string(slot_id) + "?action=" + action, request_body, 0);
}

json LlamaCppServer::tokenize(const json& request_body) {
    return forward_request("/tokenize", request_body, 0);
}

json LlamaCppServer::responses(const json& request) {
    return normalize_response_model(
        forward_request("/v1/responses",
                        llamacpp::sanitize_tool_schema_limits(request)),
        request);
}

void LlamaCppServer::forward_streaming_request(const std::string& endpoint,
                                               const std::string& request_body,
                                               httplib::DataSink& sink,
                                               bool sse,
                                               long timeout_seconds,
                                               TelemetryCallback telemetry_callback) {
    std::string body = request_body;
    if (endpoint == "/v1/chat/completions" || endpoint == "/v1/responses") {
        json request = json::parse(request_body, nullptr, false);
        if (!request.is_discarded()) {
            if (endpoint == "/v1/chat/completions") {
                JsonUtils::add_legacy_max_tokens_alias(request);
            }
            body = llamacpp::sanitize_tool_schema_limits(std::move(request)).dump();
        }
    }

    WrappedServer::forward_streaming_request(
        endpoint, body, sink, sse, timeout_seconds, telemetry_callback);
}

} // namespace backends
} // namespace lemon

namespace lemon {
namespace backends {
namespace llamacpp {

std::unique_ptr<WrappedServer> create(const BackendContext& ctx) {
    return make_server<LlamaCppServer>(ctx);
}

namespace {
std::string system_llamacpp_version() {
    std::string output;
    #ifdef _WIN32
    std::string command = "llama-server --version 2>NUL";
    int rc = lemon::utils::ProcessManager::run_command(command, output);
    #else
    FILE* pipe = popen("llama-server --version 2>/dev/null", "r");
    if (!pipe) {
        return "unknown";
    }

    char buffer[256];
    if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output = buffer;
    }

    pclose(pipe);
    #endif

    // Parse version from output like "version: 3432 (e2b2a632)" or "llama.cpp version b3432"
    if (!output.empty()) {
        // Try to find a version number
        std::regex version_regex(R"(version:\s*(\d+)|version\s+b?(\d+))");
        std::smatch match;
        if (std::regex_search(output, match, version_regex)) {
            for (size_t i = 1; i < match.size(); ++i) {
                if (match[i].matched) {
                    return "b" + match[i].str();
                }
            }
        }
        return "detected";
    }

    return "unknown";
}


bool is_ggml_hip_plugin_available() {
#ifdef __linux__
    // Allow distros/packagers that install outside the FHS paths below
    // (e.g. NixOS, custom prefixes) to point directly at libggml-hip.so.
    if (detail::ggml_hip_env_override_available()) {
        return true;
    }

    // A self-built llama.cpp resolved from PATH ships libggml-hip.so next to
    // the binary (build tree) or in a sibling lib/ directory (installed tree).
    // find_executable_in_path() returns the bare name on POSIX, so walk PATH
    // here to recover the directory the binary actually lives in.
    if (const char* path_env = std::getenv("PATH"); path_env && *path_env) {
        if (detail::ggml_hip_plugin_near_llama_server(path_env)) {
            return true;
        }
    }

    // On Linux x86_64, check common system library paths for the HIP plugin
    std::vector<std::string> possible_paths = {
        // Debian/Ubuntu multiarch path (most common)
        "/usr/lib/x86_64-linux-gnu/ggml/backends0/libggml-hip.so",
        // Arch package paths
        "/usr/lib/libggml-hip.so",
        "/usr/lib/ggml/libggml-hip.so",
        "/usr/lib64/ggml/libggml-hip.so",
        // Standard Linux paths
        "/usr/lib/ggml/backends0/libggml-hip.so",
        "/usr/lib64/ggml/backends0/libggml-hip.so"
    };

    for (const auto& path : possible_paths) {
        if (fs::exists(path)) {
            return true;
        }
    }
#endif

    return false;
}

// llamacpp model-management behavior: GGUF metadata + capability labels.
class LlamaCppOps : public BackendOps {
public:
    void add_implied_checkpoints(ModelInfo& info) const override {
        const std::string main = info.checkpoint();
        if (!has_label(info.labels, "zero-shot") || has_label(info.labels, "systemone") ||
            !info.checkpoint("rulehead").empty() || main.empty()) {
            return;
        }
        info.checkpoints["rulehead"] =
            llamacpp::implied_rule_head_checkpoint(main, is_local_origin(info.source));
    }

    void download_model(const ModelInfo& info, bool do_not_upgrade, DownloadProgressCallback progress,
                        const BackendOpsContext& ctx) const override {
        if (const std::string mixed = llamacpp::mixed_rule_head_source_error(
                info.model_name, info.checkpoint(), info.checkpoint("rulehead"),
                is_local_origin(info.source));
            !mixed.empty()) {
            throw std::runtime_error(mixed);
        }
        try {
            BackendOps::download_model(info, do_not_upgrade, std::move(progress), ctx);
        } catch (const MissingCheckpointError& e) {
            if (e.checkpoint_type != "rulehead") throw;
            throw std::runtime_error(
                llamacpp::missing_rule_head_message(info.model_name, info.checkpoint("rulehead")));
        }
    }

    void resolve_runtime_options(const ModelInfo& info, RecipeOptions& options) const override {
        const json merge_args_value = options.get_option("merge_args");
        const bool merge_args =
            merge_args_value.is_boolean() ? merge_args_value.get<bool>() : true;
        const json custom_args_value = options.get_option("llamacpp_args");
        std::string custom_args =
            custom_args_value.is_string() ? custom_args_value.get<std::string>() : "";
        // Covers loads and the settings the app shows, so a saved legacy pin
        // neither blocks an explicit count nor stays on display.
        const json parallel_value = options.get_option(parallel::kOption);
        if (parallel_value.is_number_integer() && parallel_value.get<std::int64_t>() >= 1) {
            custom_args = parallel::drop_legacy_parallel_pin(custom_args);
        }
        const json backend_value = options.get_option("llamacpp_backend");
        const std::string backend =
            backend_value.is_string() ? backend_value.get<std::string>() : "";
        options.set_option(
            "llamacpp_args",
            resolve_llamacpp_runtime_args(info, backend, custom_args, merge_args));
    }

    void populate_metadata(ModelInfo& info, const BackendOpsContext&) const override {
        const std::string gguf_path = info.resolved_path();
        if (gguf_path.size() < 5) {
            return;
        }
        std::string ext = gguf_path.substr(gguf_path.size() - 5);
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".gguf") {
            return;
        }
        std::error_code ec;
        if (!std::filesystem::exists(lemon::utils::path_from_utf8(gguf_path), ec)) {
            return;
        }
        GgufMetadata meta;
        if (!read_gguf_metadata(meta, gguf_path)) {
            return;
        }
        info.max_context_window = meta.context_length;
        info.gguf = std::move(meta);
        // GGUF vision/tool metadata are LLM capabilities. Don't apply them to
        // embedding/reranking models, or labels like tool-calling would
        // reclassify the model away from its endpoint type.
        if (info.type == ModelType::LLM) {
            apply_gguf_capability_labels(info.labels, info.gguf.caps);
        }
    }

    std::string resolve_checkpoint_path(const ModelInfo& info,
                                        const CheckpointResolveContext& ctx) const override {
        // The main checkpoint is a GGUF file (with sharding/variant resolution);
        // auxiliary checkpoints (mmproj, …) use the shared default.
        if (ctx.type == "main") {
            return resolve_gguf_path(ctx.model_cache_path, ctx.variant);
        }
        return BackendOps::resolve_checkpoint_path(info, ctx);
    }

    std::string find_imported_checkpoint(const std::string& import_dir) const override {
        // The primary artifact is the (non-mmproj) GGUF file.
        return resolve_gguf_path(import_dir, "");
    }

    std::string validate_registration_checkpoint(const std::string& checkpoint) const override {
        if (llamacpp::checkpoint_is_local(checkpoint, false)) return "";
        // lemond resolves a relative path against its own working folder, which is
        // not the client's, and a remote client's is on another machine.
        if (checkpoint.rfind("./", 0) == 0 || checkpoint.rfind("../", 0) == 0 ||
            checkpoint.rfind(".\\", 0) == 0 || checkpoint.rfind("..\\", 0) == 0) {
            return "'" + checkpoint + "' is a relative path. lemond reads a GGUF on disk "
                   "from its own machine and working folder, not the client's, so name "
                   "the file by its absolute path.";
        }
        // A GGUF checkpoint must name its quant via CHECKPOINT:VARIANT.
        std::string lower = checkpoint;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (lower.find("gguf") != std::string::npos &&
            checkpoint.find(':') == std::string::npos) {
            return "You are required to provide a 'variant' in the checkpoint field when "
                   "registering a GGUF model. The variant is provided as CHECKPOINT:VARIANT. "
                   "For example: Qwen/Qwen2.5-Coder-3B-Instruct-GGUF:Q4_0 or "
                   "Qwen/Qwen2.5-Coder-3B-Instruct-GGUF:qwen2.5-coder-3b-instruct-q4_0.gguf";
        }
        return "";
    }

    std::string validate_load(const ModelInfo& info) const override {
        if (is_dflash_draft_checkpoint(info.checkpoint("draft")) &&
            !has_label(info.labels, "dflash")) {
            return "model '" + info.model_name + "' has a DFlash draft checkpoint but no "
                   "'dflash' label. Add the label or remove the draft checkpoint.";
        }
        if (is_rule_head_router_model(info) &&
            (info.type != ModelType::CLASSIFICATION || has_label(info.labels, "systemone"))) {
            return "model '" + info.model_name + "' has a 'rulehead' checkpoint, which lemond "
                   "applies only to a prompt-router encoder labelled 'classification' and "
                   "'zero-shot', not 'systemone'";
        }
        if (is_rule_head_router_model(info)) {
            if (info.extra<bool>("hf_load", false)) {
                return "model '" + info.model_name + "' has a 'rulehead' checkpoint and "
                       "'hf_load', but lemond reads the encoder's width from the GGUF header "
                       "to apply the head, and with 'hf_load' it has no GGUF of its own. "
                       "Remove 'hf_load'.";
            }
            const std::string mixed = llamacpp::mixed_rule_head_source_error(
                info.model_name, info.checkpoint(), info.checkpoint("rulehead"),
                is_local_origin(info.source));
            if (!mixed.empty()) return mixed;
            // Else the folder reaches llama-server as -m, and the missing GGUF
            // header surfaces only as an unknown encoder width.
            if (llamacpp::checkpoint_is_local(info.checkpoint(), is_local_origin(info.source))) {
                const std::string folder = llamacpp::local_directory_checkpoint_error(
                    info.model_name,
                    info.resolved_path().empty() ? info.checkpoint() : info.resolved_path());
                if (!folder.empty()) return folder;
            }
        }
        if (has_label(info.labels, "zero-shot") && !has_label(info.labels, "systemone") &&
            !is_rule_head_router_model(info)) {
            return llamacpp::missing_rule_head_message(info.model_name, llamacpp::RULE_HEAD_FILE);
        }
        if (!has_label(info.labels, "systemone")) return "";
        return llamacpp::decision_model_load_refusal(info.model_name,
                                                     info.extra<bool>("hf_load", false),
                                                     info.gguf.architecture,
                                                     info.gguf.decision_type);
    }

    std::string validate_checkpoint_file(const std::string& resolved_path) const override {
        // A .gguf file in the cache must start with the GGUF magic, else it's a
        // truncated/corrupt download and the model is not really present.
        std::error_code ec;
        std::filesystem::path p = lemon::utils::path_from_utf8(resolved_path);
        if (std::filesystem::is_directory(p, ec)) {
            return "";
        }
        std::string ext = resolved_path.size() >= 5 ? resolved_path.substr(resolved_path.size() - 5) : "";
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".gguf") {
            return "";
        }
        std::ifstream in(p, std::ios::binary);
        char magic[4] = {};
        in.read(magic, sizeof(magic));
        bool ok = in.gcount() == static_cast<std::streamsize>(sizeof(magic)) &&
                  magic[0] == 'G' && magic[1] == 'G' && magic[2] == 'U' && magic[3] == 'F';
        return ok ? "" : "Invalid GGUF cache file";
    }

    std::string resolve_version(const std::string& backend,
                                const std::string& file_version) const override {
        // The PATH-installed "system" llama-server has no version.txt; query it.
        if (backend == "system") {
            return system_llamacpp_version();
        }
        return file_version;
    }

    InstallCheck check_install(const std::string& backend, bool binary_found) const override {
        // The system llama-server also needs the ggml HIP plugin for ROCm GPU
        // acceleration when an AMD GPU (KFD) is present.
        if (binary_found && backend == "system") {
#ifdef __linux__
            if (std::filesystem::exists("/sys/class/kfd") && !is_ggml_hip_plugin_available()) {
                return {false, "HIP plugin libggml-hip.so not installed"};
            }
#endif
        }
        return {binary_found, ""};
    }
};
}  // namespace

const BackendSpec* spec() { return make_spec<LlamaCppServer>(descriptor); }
const BackendOps* ops() { return single_ops<LlamaCppOps>(); }
}  // namespace llamacpp
}  // namespace backends
}  // namespace lemon
