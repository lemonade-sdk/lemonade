#pragma once

#include <algorithm>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace lemon {
namespace backends {

// vLLM accepts underscores in long option names. Leave values and short flags alone.
inline std::string normalize_vllm_flag(std::string flag) {
    if (flag.rfind("--", 0) == 0) {
        const auto dot = flag.find('.');
        std::replace(flag.begin() + 2,
                     dot == std::string::npos ? flag.end() : flag.begin() + dot, '_', '-');
    }
    if (flag == "--device-memory-utilization") return "--gpu-memory-utilization";
    return flag;
}

struct VLLMArgResolution {
    std::vector<std::string> args;
    bool has_memory_budget_arg = false;
    // True when the user/family already supplied --dtype, so backend code
    // should not force its own (e.g. the AWQ float16 default).
    bool has_dtype_arg = false;
    // True when the user asked for eager. The resolver has already removed the flag from
    // `args` — load() re-emits it from the launch policy.
    bool has_enforce_eager = false;
    bool has_quantization_arg = false;
    std::string quantization_arg;
    // Structured rather than a passthrough flag: the `vllm_args` tokenizer strips quotes
    // and would corrupt inline JSON. The backend re-serializes it.
    std::string speculative_config;
};

VLLMArgResolution resolve_vllm_args(const std::string& model_name,
                                    const std::string& checkpoint,
                                    const nlohmann::json& config,
                                    const std::string& user_vllm_args);

// Applies the vllm_speculative_config option to the bundled speculative_config:
// "" keeps it, "off" removes it, and a JSON object is merged in as an RFC 7386
// merge patch (a null field removes that field). The resulting method must be the
// bundled one or "ngram"; anything else throws. Returns "" when speculation is off.
std::string apply_speculative_override(const std::string& speculative_config,
                                       const std::string& override_json);

// Discrete-HBM datacenter GPUs (AMD Instinct, gfx9xx) get vLLM's native memory budgeting
// and graph capture; APUs and consumer GPUs keep the conservative launch defaults. This
// predicate is the seam a future memory planner replaces.
bool is_discrete_hbm_arch(const std::string& arch);

struct DeviceClassLaunchPolicy {
    bool enforce_eager;     // push --enforce-eager (disables CUDA-graph capture)
    bool force_awq_kernel;  // force the 'awq' kernel (+ float16) for AWQ models
    bool cap_kv_cache;      // push the fixed --kv-cache-memory-bytes cap
};

DeviceClassLaunchPolicy device_class_launch_policy(const std::string& arch,
                                                   bool has_memory_budget_arg,
                                                   bool has_enforce_eager = false);

constexpr uint64_t kKvCacheCapBytes = 4ULL << 30;
constexpr const char* kKvCacheCapArg = "4G";

// The --gpu-memory-utilization for a device holding `free_bytes` of `total_bytes`, or a
// negative value to leave vLLM's own default in place. Both must describe the one device
// vLLM will run on; the definition explains why.
double shared_memory_gpu_utilization(uint64_t free_bytes, uint64_t total_bytes);

} // namespace backends
} // namespace lemon
