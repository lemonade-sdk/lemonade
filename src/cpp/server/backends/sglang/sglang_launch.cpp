#include "lemon/backends/sglang/sglang_launch.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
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

// SGLang's own fraction (0.86 on gfx1151) leaves too little of the shared
// memory for activations and graph capture.
constexpr const char* kMemFractionStatic = "0.70";
constexpr int64_t kDefaultRequests = 4;
// Linear-attention states SGLang keeps for running requests and cached
// prefixes. A running request takes up to five.
constexpr int64_t kMinStateSlots = 64;
constexpr int64_t kStateSlotsPerRequest = 5;
// Measured with Qwen4-35B-A3B-W4A16 and MTP: loading takes up to 3 GiB more
// than the files on disk, graphs and activations up to 4 GiB.
constexpr double kLoadedWeightsExtraGib = 3.0;
constexpr double kRuntimeReserveGib = 5.0;
constexpr int64_t kFallbackContext = 4096;
constexpr double kBytesPerGib = 1024.0 * 1024.0 * 1024.0;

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

std::optional<int64_t> user_count(const std::vector<std::string>& args, const std::string& flag) {
    // SGLang also reads token counts such as 64k, 1.5M or 128Ki.
    static const std::map<std::string, double> kUnits = {
        {"", 1.0}, {"k", 1e3}, {"M", 1e6}, {"G", 1e9}, {"T", 1e12},
        {"Ki", 1024.0}, {"Mi", 1048576.0}, {"Gi", 1073741824.0}, {"Ti", 1099511627776.0},
    };
    const std::string value = user_value(args, flag).value_or("");
    char* end = nullptr;
    const double number = std::strtod(value.c_str(), &end);
    const auto unit = kUnits.find(end);
    if (end == value.c_str() || unit == kUnits.end()) return std::nullopt;
    const double count = number * unit->second;
    if (!(count >= 0.0 && count < 1e12)) return std::nullopt;
    return std::llround(count);
}

int64_t running_requests(const std::vector<std::string>& user_args) {
    return std::max<int64_t>(
        user_count(user_args, "--max-running-requests").value_or(kDefaultRequests), 1);
}

int64_t state_slots(const std::vector<std::string>& user_args) {
    return user_count(user_args, "--max-mamba-cache-size")
        .value_or(std::max(kMinStateSlots, kStateSlotsPerRequest * running_requests(user_args)));
}

// SGLang fills --mem-fraction-static with its KV and state caches, however short
// the context, so a 0.8B model takes 80 GiB. Size both for the context instead.
void add_cache_limits(const LaunchInputs& inputs, const std::vector<std::string>& user_args,
                      std::vector<std::string>& args) {
    const fs::path model_dir = utils::path_from_utf8(inputs.model_path);
    if (!user_sets(user_args, "--max-total-tokens")) {
        const int64_t window = context_window(model_dir);
        int64_t tokens = inputs.ctx_size > 0 ? inputs.ctx_size : window;
        if (inputs.ctx_size > 0 && !inputs.ctx_size_auto) {
            // Room for every request at its full context, up to one whole window.
            tokens *= running_requests(user_args);
            if (window > 0) tokens = std::min(tokens, std::max(inputs.ctx_size, window));
        }
        if (tokens > 0) {
            args.push_back("--max-total-tokens");
            args.push_back(std::to_string(tokens));
        }
    }
    if (has_linear_attention(model_dir) && !user_sets(user_args, "--max-mamba-cache-size") &&
        !user_sets(user_args, "--mamba-full-memory-ratio")) {
        args.push_back("--max-mamba-cache-size");
        args.push_back(std::to_string(state_slots(user_args)));
    }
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

struct CacheLayout {
    double kv_bytes_per_token = 0.0;
    double state_bytes_per_slot = 0.0;
};

// What SGLang's caches take for standard attention and Gated DeltaNet layers,
// or nullopt for a layout this does not know.
std::optional<CacheLayout> cache_layout(const fs::path& model_dir, bool mtp) {
    std::ifstream in(model_dir / "config.json");
    if (!in) return std::nullopt;
    const nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
    if (!config.is_object()) return std::nullopt;
    const auto text = config.find("text_config");
    const nlohmann::json& section = text != config.end() && text->is_object() ? *text : config;
    const auto number = [&](const char* key) -> double {
        const auto value = section.find(key);
        return value != section.end() && value->is_number() ? value->get<double>() : 0.0;
    };
    if (section.contains("kv_lora_rank")) return std::nullopt;

    double attention_layers = number("num_hidden_layers");
    double linear_layers = 0.0;
    if (const auto types = section.find("layer_types");
        types != section.end() && types->is_array() && !types->empty()) {
        linear_layers = static_cast<double>(
            std::count(types->begin(), types->end(), "linear_attention"));
        attention_layers = static_cast<double>(types->size()) - linear_layers;
    }
    if (mtp) attention_layers += std::max(number("mtp_num_hidden_layers"), 1.0);

    const double heads = number("num_attention_heads");
    const double kv_heads = section.contains("num_key_value_heads") ? number("num_key_value_heads")
                                                                    : heads;
    const double head_dim = number("head_dim") > 0.0 ? number("head_dim")
        : heads > 0.0 ? number("hidden_size") / heads : 0.0;

    CacheLayout layout;
    constexpr double kKeyAndValueBf16 = 2.0 * 2.0;
    // Qwen4 also keeps a sparse-attention index, 3 % of its keys and values.
    constexpr double kIndexMargin = 1.05;
    layout.kv_bytes_per_token =
        attention_layers * kv_heads * head_dim * kKeyAndValueBf16 * kIndexMargin;
    layout.state_bytes_per_slot = linear_layers * number("linear_num_value_heads") *
        number("linear_value_head_dim") * number("linear_key_head_dim") * sizeof(float);
    if (layout.kv_bytes_per_token <= 0.0 ||
        (linear_layers > 0.0 && layout.state_bytes_per_slot <= 0.0)) {
        return std::nullopt;
    }
    return layout;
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

int64_t context_window(const fs::path& model_dir) {
    std::ifstream in(model_dir / "config.json");
    if (!in) return 0;
    const nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
    if (!config.is_object()) return 0;
    const auto text = config.find("text_config");
    const nlohmann::json& section = text != config.end() && text->is_object() ? *text : config;
    // Same reading as SGLang's get_context_length: a RoPE factor stretches the
    // window unless the config already states the stretched one.
    double factor = 1.0;
    for (const char* key : {"rope_scaling", "rope_parameters"}) {
        const auto rope = section.find(key);
        if (rope == section.end() || !rope->is_object()) continue;
        const auto value = rope->find("factor");
        const auto type = rope->find("rope_type");
        if (value != rope->end() && value->is_number() &&
            !rope->contains("original_max_position_embeddings") &&
            (type == rope->end() || *type != "llama3")) {
            factor = value->get<double>();
        }
        break;
    }
    for (const char* key : {"max_sequence_length", "seq_length", "max_seq_len", "model_max_length",
                            "max_position_embeddings"}) {
        const auto value = section.find(key);
        if (value != section.end() && value->is_number_integer() && value->get<int64_t>() > 0) {
            return static_cast<int64_t>(factor * static_cast<double>(value->get<int64_t>()));
        }
    }
    return 0;
}

int64_t auto_context_size(const AutoContextInputs& inputs) {
    const int64_t window = context_window(inputs.model_dir);
    if (window <= 0) return 0;
    const std::vector<std::string> user_args = utils::parse_custom_args(inputs.user_args);
    if (user_sets(user_args, "--max-total-tokens")) {
        return std::min(window, user_count(user_args, "--max-total-tokens").value_or(window));
    }
    const auto layout = cache_layout(inputs.model_dir, inputs.mtp);
    if (!layout || inputs.weights_gib <= 0.0 || inputs.gpu_free_gib <= 0.0 ||
        user_sets(user_args, "--mamba-full-memory-ratio")) {
        return window;
    }

    double budget_gib = inputs.gpu_free_gib - kRuntimeReserveGib;
    if (inputs.ram_free_gib > 0.0) {
        // On an iGPU, SGLang takes its fraction of the free RAM.
        const std::string fraction =
            user_value(user_args, "--mem-fraction-static").value_or(kMemFractionStatic);
        budget_gib = std::min(budget_gib,
                              std::strtod(fraction.c_str(), nullptr) * inputs.ram_free_gib);
    }
    budget_gib -= inputs.weights_gib + kLoadedWeightsExtraGib;
    const double cache_bytes = budget_gib * kBytesPerGib -
        layout->state_bytes_per_slot * static_cast<double>(state_slots(user_args) + 1);
    const double tokens = cache_bytes / layout->kv_bytes_per_token;
    if (tokens >= static_cast<double>(window)) return window;
    return std::min(window, std::max(static_cast<int64_t>(tokens), kFallbackContext));
}

std::optional<fs::path> fallback_chat_template(const fs::path& model_dir) {
    std::error_code ec;
    if (fs::exists(model_dir / "chat_template.jinja", ec) ||
        fs::exists(model_dir / "chat_template.json", ec)) {
        return std::nullopt;
    }
    std::ifstream in(model_dir / "tokenizer_config.json");
    if (in) {
        const nlohmann::json config = nlohmann::json::parse(in, nullptr, false);
        const nlohmann::json configured =
            config.is_object() ? config.value("chat_template", nlohmann::json()) : nlohmann::json();
        if (!configured.is_null() && configured != "") return std::nullopt;
    }
    const fs::path compat = model_dir / "tokenizer-compat" / "chat_template.jinja";
    if (fs::is_regular_file(compat, ec)) return compat;
    return std::nullopt;
}

DeviceChoice choose_device(const std::string& requested,
                           const std::vector<BackendUtils::RocmGpu>& gpus,
                           const std::vector<std::string>& inherited_visibility) {
    if (requested.find_first_of(",; ") != std::string::npos) {
        throw std::invalid_argument(
            "SGLang runs on one GPU; set sglang_device to a single GPU such as ROCm0");
    }

    if (!requested.empty() && requested != "auto") {
        const auto chosen = BackendUtils::select_rocm_gpu(requested, gpus);
        if (!is_supported_target(chosen.gpu.family)) {
            throw std::invalid_argument(
                "Selected GPU " + requested + " is " +
                (chosen.gpu.family.empty() ? std::string("an unknown AMD GPU") : chosen.gpu.family) +
                "; SGLang ROCm supports " + supported_targets_text());
        }
        return {chosen.gpu.family, chosen.selection, chosen.env};
    }

    const BackendUtils::RocmGpu* first_supported = nullptr;
    for (const auto& gpu : gpus) {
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
        return {first_supported->family, "", {}};
    }
    if (first_supported->hip_index < 0 && gpus.size() > 1) {
        throw std::invalid_argument(
            "Cannot select a GPU for SGLang: this host has several AMD GPUs and their HIP "
            "device order is unknown. Set HIP_VISIBLE_DEVICES for Lemonade");
    }
    auto chosen = BackendUtils::select_rocm_gpu(
        "rocm" + std::to_string(std::max(first_supported->hip_index, 0)), gpus);
    // With only HIP device 0, a second ROCr filter based on a reported
    // UUID can hide the sole iGPU. Keep explicit and multi-GPU routing intact.
    if (gpus.size() == 1 && chosen.gpu.hip_index == 0) {
        chosen.env.clear();
    }
    return {chosen.gpu.family, chosen.selection, chosen.env};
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
    if (inputs.ctx_size > 0 && !inputs.ctx_size_auto) {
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
    if (!user_sets(user_args, "--chat-template")) {
        if (const auto chat_template = fallback_chat_template(utils::path_from_utf8(inputs.model_path))) {
            plan.args.push_back("--chat-template");
            plan.args.push_back(utils::path_to_utf8(*chat_template));
            // Qwen4's template opens a reasoning block in every answer, which
            // stays in the content unless a parser splits it off. SGLang tells
            // the matching parsers from the template.
            plan.keep_special_tokens = true;
            for (const char* parser : {"--reasoning-parser", "--tool-call-parser"}) {
                if (!user_sets(user_args, parser)) {
                    plan.args.push_back(parser);
                    plan.args.push_back("auto");
                }
            }
        }
    }
    if (!user_sets(user_args, "--mem-fraction-static") && inputs.target == "gfx1151") {
        plan.args.push_back("--mem-fraction-static");
        plan.args.push_back(kMemFractionStatic);
    }
    add_cache_limits(inputs, user_args, plan.args);
    if (inputs.mtp) add_mtp_defaults(inputs, user_args, plan.args);
    plan.args.insert(plan.args.end(), user_args.begin(), user_args.end());

    plan.env = runtime_env(inputs.target, inputs.env_dir, device_env);
    return plan;
}

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
