#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/backend_utils.h"
#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace sglang {

using EnvVars = python_env::EnvVars;

struct DeviceChoice {
    std::string target;     // GPU family the server runs on
    std::string selection;  // rocmN, or empty when inheriting process visibility
    EnvVars env;
};

// One supported GPU for `requested` (empty or "auto" selects automatically).
// Automatic selection keeps the GPUs `inherited_visibility` (variables set for
// Lemonade) leaves visible. Throws std::invalid_argument when there is none.
DeviceChoice choose_device(const std::string& requested,
                           const std::vector<BackendUtils::RocmGpu>& gpus,
                           const std::vector<std::string>& inherited_visibility);

// Throws std::invalid_argument for a flag Lemonade manages. argparse accepts
// any unambiguous prefix of a long option, so prefixes are rejected too.
std::vector<std::string> parse_user_args(const std::string& user_args);

struct LaunchInputs {
    std::filesystem::path env_dir;
    std::string model_path;
    std::string served_model_name;
    int port = 0;
    // The longest request; 0 leaves it to SGLang.
    int64_t ctx_size = 0;
    bool ctx_size_auto = false;
    std::string target;
    std::string user_args;
    // The model drafts with its own MTP head unless user_args choose an algorithm.
    bool mtp = false;
};

// Whether the checkpoint's config.json interleaves linear-attention layers
// (Gated DeltaNet in Qwen3.5 and Qwen4) with full attention.
bool has_linear_attention(const std::filesystem::path& model_dir);

// The context length SGLang derives from the checkpoint's config.json, or 0.
int64_t context_window(const std::filesystem::path& model_dir);

struct AutoContextInputs {
    std::filesystem::path model_dir;
    std::string user_args;
    bool mtp = false;
    double weights_gib = 0.0;
    // 0 or less: unknown.
    double gpu_free_gib = 0.0;
    double ram_free_gib = 0.0;
};

// The context whose KV cache fits beside the weights, at most the model's
// window, or 0 when the checkpoint states no window. Without the memory or the
// layout to tell, it is the window, and SGLang serves what it can hold.
int64_t auto_context_size(const AutoContextInputs& inputs);

// The Jinja chat template a checkpoint ships outside the files transformers
// reads, when those carry none: Qwen4 keeps it in tokenizer-compat/.
std::optional<std::filesystem::path> fallback_chat_template(
    const std::filesystem::path& model_dir);

struct LaunchPlan {
    std::string program;
    std::vector<std::string> args;
    EnvVars env;
    std::filesystem::path working_dir;
    // Chat answers must keep special tokens: the reasoning parser looks for an
    // end marker that the tokenizer declares special.
    bool keep_special_tokens = false;
};

// Environment of every SGLang Python process in `env_dir`: the GPU selection,
// the settings Lemonade fixes for `target`, and the environment's own ROCm
// tools and libraries ahead of any system ROCm.
EnvVars runtime_env(const std::string& target, const std::filesystem::path& env_dir,
                    const EnvVars& device_env);

LaunchPlan build_launch_plan(const LaunchInputs& inputs, const EnvVars& device_env);

}  // namespace sglang
}  // namespace backends
}  // namespace lemon
