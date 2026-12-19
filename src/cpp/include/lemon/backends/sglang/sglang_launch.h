#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "lemon/backends/python_env.h"

namespace lemon {
namespace backends {
namespace sglang {

using EnvVars = python_env::EnvVars;

struct AmdGpu {
    int hip_index = -1;
    std::string family;
    std::string uuid;
    std::string pci_bus_id;
};

// Available AMD GPUs from a /system-info payload.
std::vector<AmdGpu> amd_gpus_from_system_info(const nlohmann::json& system_info);

// Visibility variables set in lemond's own environment. A child inherits them,
// and they renumber the GPUs system-info reports.
std::vector<std::string> inherited_gpu_visibility();

struct DeviceChoice {
    std::string target;     // GPU family the server runs on
    std::string selection;  // rocmN, or empty when inheriting process visibility
    EnvVars env;
};

// One supported GPU for `requested` (empty or "auto" selects automatically).
// Throws std::invalid_argument with the reason when there is none.
DeviceChoice choose_device(const std::string& requested,
                           const std::vector<AmdGpu>& gpus,
                           const std::vector<std::string>& inherited_visibility);

// Throws std::invalid_argument for a flag Lemonade manages. argparse accepts
// any unambiguous prefix of a long option, so prefixes are rejected too.
std::vector<std::string> parse_user_args(const std::string& user_args);

struct LaunchInputs {
    std::filesystem::path env_dir;
    std::string model_path;
    std::string served_model_name;
    int port = 0;
    int ctx_size = 0;
    std::string target;
    std::string user_args;
    // The model drafts with its own MTP head unless user_args choose an algorithm.
    bool mtp = false;
};

// Whether the checkpoint's config.json interleaves linear-attention layers
// (Gated DeltaNet in Qwen3.5 and Qwen4) with full attention.
bool has_linear_attention(const std::filesystem::path& model_dir);

struct LaunchPlan {
    std::string program;
    std::vector<std::string> args;
    EnvVars env;
    std::filesystem::path working_dir;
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
