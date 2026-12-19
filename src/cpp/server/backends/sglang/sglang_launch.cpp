#include "lemon/backends/sglang/sglang_launch.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <utility>

#include "lemon/backends/backend_utils.h"
#include "lemon/backends/sglang/sglang_profile.h"
#include "lemon/utils/custom_args.h"
#include "lemon/utils/path_utils.h"

namespace fs = std::filesystem;

namespace lemon {
namespace backends {
namespace sglang {

namespace {

const char* const kVisibilityVars[] = {
    "ROCR_VISIBLE_DEVICES", "HIP_VISIBLE_DEVICES", "CUDA_VISIBLE_DEVICES", "GPU_DEVICE_ORDINAL",
};

// Long options of sglang.launch_server that Lemonade sets itself or that would
// leave one local GPU, the loopback bind or the local snapshot.
const char* const kManagedFlags[] = {
    "admin-api-key", "api-key", "base-gpu-id", "config", "context-length",
    "data-parallel-size", "device", "dist-init-addr", "dp-size", "gpu-id-step",
    "host", "model", "model-path", "nccl-init-addr", "nnodes", "node-rank",
    "pipeline-parallel-size", "port", "pp-size", "served-model-name",
    "tensor-parallel-size", "tokenizer-path", "tp-size", "trust-remote-code",
};

struct RefusedFamily {
    const char* prefix;
    const char* reason;
};

const RefusedFamily kRefusedFamilies[] = {
    {"disaggregation-", "Disaggregated serving is not supported by the SGLang backend in Lemonade"},
    {"remote-instance-weight-loader-",
     "The SGLang backend in Lemonade loads weights from the local snapshot only"},
};

bool is_supported_target(const std::string& family) {
    const auto& targets = supported_targets();
    return std::find(targets.begin(), targets.end(), family) != targets.end();
}

std::string supported_targets_text() {
    std::string text;
    for (const auto& target : supported_targets()) {
        text += (text.empty() ? "" : ", ") + target;
    }
    return text;
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

// Matches abbreviations as parse_user_args does. SGLang keeps the last value
// of a repeated flag.
bool names_flag(const std::string& arg, const std::string& flag) {
    if (!starts_with(arg, "--") || arg.size() == 2) return false;
    return starts_with(flag, arg.substr(0, arg.find('=')));
}

std::optional<std::string> user_value(const std::vector<std::string>& args,
                                      const std::string& flag) {
    std::optional<std::string> value;
    for (size_t i = 0; i < args.size(); ++i) {
        if (!names_flag(args[i], flag)) continue;
        const size_t equals = args[i].find('=');
        if (equals != std::string::npos) {
            value = args[i].substr(equals + 1);
        } else {
            value = i + 1 < args.size() ? args[i + 1] : std::string();
        }
    }
    return value;
}

bool user_sets(const std::vector<std::string>& args, const std::string& flag) {
    return std::any_of(args.begin(), args.end(),
                       [&](const std::string& arg) { return names_flag(arg, flag); });
}

void add_mtp_defaults(const LaunchInputs& inputs, const std::vector<std::string>& user_args,
                      std::vector<std::string>& args) {
    if (user_value(user_args, "--speculative-algorithm")) return;
    const std::pair<const char*, const char*> defaults[] = {
        {"--speculative-algorithm", "NEXTN"},
        {"--speculative-num-steps", "2"},
        {"--speculative-eagle-topk", "1"},
        {"--speculative-num-draft-tokens", "3"},
    };
    for (const auto& [flag, value] : defaults) {
        if (!user_value(user_args, flag)) {
            args.push_back(flag);
            args.push_back(value);
        }
    }
    // SGLang sizes ReplaySSM's rings even when speculative decoding is off, so
    // the flag comes only with MTP, and it verifies only a linear draft chain.
    const auto topk = user_value(user_args, "--speculative-eagle-topk");
    if (!user_sets(user_args, "--enable-linear-replayssm-spec") && (!topk || *topk == "1") &&
        has_linear_attention(utils::path_from_utf8(inputs.model_path))) {
        args.push_back("--enable-linear-replayssm-spec");
    }
}

}  // namespace

bool has_linear_attention(const fs::path& model_dir) {
    std::ifstream in(model_dir / "config.json");
    if (!in) return false;
    const nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
    if (!config.is_object()) return false;
    const auto declares = [](const nlohmann::json& section) {
        const auto types = section.find("layer_types");
        return types != section.end() && types->is_array() &&
               std::find(types->begin(), types->end(), "linear_attention") != types->end();
    };
    const auto text = config.find("text_config");
    return declares(config) || (text != config.end() && text->is_object() && declares(*text));
}

std::vector<AmdGpu> amd_gpus_from_system_info(const nlohmann::json& system_info) {
    std::vector<AmdGpu> gpus;
    if (!system_info.contains("devices") || !system_info["devices"].is_object()) {
        return gpus;
    }
    const auto& devices = system_info["devices"];
    if (!devices.contains("amd_gpu") || !devices["amd_gpu"].is_array()) {
        return gpus;
    }
    for (const auto& gpu : devices["amd_gpu"]) {
        if (!gpu.is_object() || !gpu.value("available", false)) {
            continue;
        }
        AmdGpu entry;
        entry.hip_index = gpu.value("hip_index", -1);
        entry.family = gpu.value("family", "");
        entry.uuid = gpu.value("uuid", "");
        entry.pci_bus_id = gpu.value("pci_bus_id", "");
        gpus.push_back(entry);
    }
    return gpus;
}

std::vector<std::string> inherited_gpu_visibility() {
    std::vector<std::string> names;
    for (const char* name : kVisibilityVars) {
        const char* value = std::getenv(name);
        if (value != nullptr && value[0] != '\0') {
            names.push_back(name);
        }
    }
    return names;
}

DeviceChoice choose_device(const std::string& requested,
                           const std::vector<AmdGpu>& gpus,
                           const std::vector<std::string>& inherited_visibility) {
    const bool automatic = requested.empty() || requested == "auto";
    if (requested.find_first_of(",; ") != std::string::npos) {
        throw std::invalid_argument(
            "SGLang runs on one GPU; set sglang_device to a single GPU such as ROCm0");
    }

    std::vector<std::pair<int, std::string>> hip_gpus;
    std::vector<std::pair<int, std::vector<std::string>>> gpu_ids;
    const AmdGpu* first_supported = nullptr;
    for (const auto& gpu : gpus) {
        if (gpu.hip_index >= 0) {
            hip_gpus.emplace_back(gpu.hip_index, gpu.uuid);
            gpu_ids.push_back({gpu.hip_index, {gpu.uuid, gpu.pci_bus_id}});
        }
        if (is_supported_target(gpu.family) &&
            (first_supported == nullptr ||
             (gpu.hip_index >= 0 &&
              (first_supported->hip_index < 0 || gpu.hip_index < first_supported->hip_index)))) {
            first_supported = &gpu;
        }
    }

    if (first_supported == nullptr) {
        throw std::invalid_argument("SGLang ROCm needs an available AMD GPU of type " +
                                    supported_targets_text());
    }

    if (!inherited_visibility.empty()) {
        if (!automatic) {
            throw std::invalid_argument(
                inherited_visibility.front() +
                " is set in Lemonade's environment, so GPU numbers from system-info do not "
                "apply. Leave sglang_device empty to use the visible GPU, or unset " +
                inherited_visibility.front() + " to choose one");
        }
        return {first_supported->family, "", {}};
    }

    std::string selection;
    if (automatic) {
        if (first_supported->hip_index < 0 && gpus.size() > 1) {
            throw std::invalid_argument(
                "Cannot select a GPU for SGLang: this host has several AMD GPUs and their HIP "
                "device order is unknown. Set HIP_VISIBLE_DEVICES for Lemonade");
        }
        selection = "rocm" + std::to_string(std::max(first_supported->hip_index, 0));
    } else {
        selection = BackendUtils::canonical_gpu_selection(requested, "rocm", gpu_ids);
    }

    const int index = BackendUtils::parse_gpu_device_index(selection, "rocm");
    selection = "rocm" + std::to_string(index);
    const AmdGpu* chosen = nullptr;
    for (const auto& gpu : gpus) {
        if (gpu.hip_index == index || (gpu.hip_index < 0 && gpus.size() == 1 && index == 0)) {
            chosen = &gpu;
            break;
        }
    }
    if (chosen == nullptr) {
        throw std::invalid_argument("Selected GPU " + requested + " is not available");
    }
    if (!is_supported_target(chosen->family)) {
        throw std::invalid_argument(
            "Selected GPU " + requested + " is " +
            (chosen->family.empty() ? std::string("an unknown AMD GPU") : chosen->family) +
            "; SGLang ROCm supports " + supported_targets_text());
    }

    DeviceChoice choice;
    choice.target = chosen->family;
    choice.selection = selection;
    // With only HIP device 0, a second ROCr filter based on a reported
    // UUID can hide the sole iGPU. Keep explicit and multi-GPU routing intact.
    if (automatic && gpus.size() == 1 && chosen->hip_index == 0) {
        return choice;
    }
    choice.env = BackendUtils::rocm_device_env_for_selection(
        selection, hip_gpus, static_cast<int>(gpus.size()));
    return choice;
}

std::vector<std::string> parse_user_args(const std::string& user_args) {
    std::vector<std::string> tokens = utils::parse_custom_args(user_args);
    for (const auto& token : tokens) {
        if (!starts_with(token, "--") || token.size() == 2) {
            continue;
        }
        const std::string name = token.substr(2, token.find('=') - 2);
        if (name.empty()) {
            continue;
        }
        // argparse accepts any unambiguous prefix of a flag, so a name that is
        // a prefix of a refused flag counts as that flag.
        for (const auto& family : kRefusedFamilies) {
            if (starts_with(name, family.prefix) || starts_with(family.prefix, name)) {
                throw std::invalid_argument(std::string(family.reason) + ": --" + name);
            }
        }
        for (const char* managed : kManagedFlags) {
            if (starts_with(managed, name)) {
                throw std::invalid_argument("sglang_args cannot set --" + std::string(managed) +
                                            "; Lemonade manages it (got " + token + ")");
            }
        }
    }
    return tokens;
}

EnvVars runtime_env(const std::string& target, const fs::path& env_dir, const EnvVars& device_env) {
    EnvVars env = device_env;
    env.emplace_back("PYTHONNOUSERSITE", "1");
    env.emplace_back("HF_HUB_OFFLINE", "1");
    env.emplace_back("TRANSFORMERS_OFFLINE", "1");
    // With generation on, every /health poll during readiness runs a decode step.
    env.emplace_back("SGLANG_ENABLE_HEALTH_ENDPOINT_GENERATION", "0");
    if (target == "gfx1151") {
        env.emplace_back("SGLANG_USE_AITER", "0");
        // aiter resolves its build target from GPU_ARCHS; the shipped
        // module_aiter_core was built for exactly this one.
        env.emplace_back("GPU_ARCHS", target);
    }

    // `import aiter` runs rocminfo from PATH, falling back to ROCM_PATH and
    // /opt/rocm, and the ROCm wheels resolve libraries through RUNPATH, which
    // LD_LIBRARY_PATH overrides. Pin all of them to the environment's SDK.
#ifdef _WIN32
    constexpr const char* kPathSeparator = ";";
#else
    constexpr const char* kPathSeparator = ":";
#endif
    std::string path = utils::path_to_utf8(python_env::env_python(env_dir).parent_path());
    if (const char* inherited = std::getenv("PATH"); inherited && *inherited) {
        path += std::string(kPathSeparator) + inherited;
    }
    env.emplace_back("PATH", path);
    env.emplace_back("LD_LIBRARY_PATH", "");
    if (const auto core = python_env::rocm_sdk_core_root(env_dir)) {
        env.emplace_back("ROCM_PATH", utils::path_to_utf8(*core));
        env.emplace_back("ROCM_HOME", utils::path_to_utf8(*core));
        if (target == "gfx1151") {
            const auto site = core->parent_path();
            for (const auto& sdk : {*core, site / "_rocm_sdk_device_gfx1151",
                                    site / "_rocm_sdk_libraries"}) {
                for (const auto& dir : {sdk / "amdgcn/bitcode", sdk / "lib/llvm/amdgcn/bitcode",
                                        sdk / "lib/amdgcn/bitcode"}) {
                    std::error_code ec;
                    if (fs::is_regular_file(dir / "ocml.bc", ec) &&
                        fs::is_regular_file(dir / "ockl.bc", ec) &&
                        fs::is_regular_file(dir / "oclc_isa_version_1151.bc", ec)) {
                        env.emplace_back("HIP_DEVICE_LIB_PATH", utils::path_to_utf8(dir));
                        return env;
                    }
                }
            }
        }
    }
    return env;
}

LaunchPlan build_launch_plan(const LaunchInputs& inputs, const EnvVars& device_env) {
    std::vector<std::string> user_args = parse_user_args(inputs.user_args);

    LaunchPlan plan;
    plan.program = utils::path_to_utf8(python_env::env_python(inputs.env_dir));
    plan.working_dir = inputs.env_dir;
    plan.args = {
        // Isolated mode keeps the working directory and user site out of sys.path.
        "-I", "-u", "-m", "sglang.launch_server",
        "--model-path", inputs.model_path,
        "--served-model-name", inputs.served_model_name,
        "--host", "127.0.0.1",
        "--port", std::to_string(inputs.port),
        "--tp-size", "1",
        "--base-gpu-id", "0",
    };
    if (inputs.ctx_size > 0) {
        plan.args.push_back("--context-length");
        plan.args.push_back(std::to_string(inputs.ctx_size));
    }
    if (!user_sets(user_args, "--attention-backend") && inputs.target == "gfx1151") {
        // SGLang defaults to AITER attention on ROCm, whose kernels are CDNA
        // only; upstream's gfx1151 image passes triton for the same reason.
        plan.args.push_back("--attention-backend");
        plan.args.push_back("triton");
    }
    // This backend serves text. Avoid loading a checkpoint's custom vision processor.
    if (!user_sets(user_args, "--enable-multimodal") && !user_sets(user_args, "--disable-multimodal")) {
        plan.args.push_back("--disable-multimodal");
    }
    if (!user_sets(user_args, "--mem-fraction-static") && inputs.target == "gfx1151") {
        // SGLang's own fraction (0.86 here) leaves too little of the shared memory
        // for activations and graph capture: even a 0.8B model runs out of memory.
        plan.args.push_back("--mem-fraction-static");
        plan.args.push_back("0.70");
    }
    if (inputs.mtp) add_mtp_defaults(inputs, user_args, plan.args);
    plan.args.insert(plan.args.end(), user_args.begin(), user_args.end());

    plan.env = runtime_env(inputs.target, inputs.env_dir, device_env);
    return plan;
}

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
