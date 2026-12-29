#pragma once

#include <lemon/auto_context_budget.h>
#include <lemon/backends/vllm/vllm_arg_resolver.h>
#include <lemon/cuda_device_selection.h>
#include <lemon/system_info.h>
#include <lemon/utils/custom_args.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace lemon {

enum class LlamacppGpuApi { None, Cuda, Rocm, Vulkan, Metal };

inline std::string llamacpp_multi_gpu_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

// Only host builds Lemonade manages. "system" is a user binary of unknown API,
// and the container backends (nathanw, halobox) get their own device exposure.
inline LlamacppGpuApi llamacpp_gpu_api(const std::string& backend) {
    const std::string lower = llamacpp_multi_gpu_lower(backend);
    if (lower == "cuda") return LlamacppGpuApi::Cuda;
    if (lower == "rocm" || lower == "rocm-stable" || lower == "rocm-nightly")
        return LlamacppGpuApi::Rocm;
    if (lower == "vulkan") return LlamacppGpuApi::Vulkan;
    if (lower == "metal") return LlamacppGpuApi::Metal;
    return LlamacppGpuApi::None;
}

inline const char* llamacpp_gpu_api_name(LlamacppGpuApi api) {
    switch (api) {
        case LlamacppGpuApi::Cuda: return "CUDA";
        case LlamacppGpuApi::Rocm: return "ROCm";
        case LlamacppGpuApi::Vulkan: return "Vulkan";
        case LlamacppGpuApi::Metal: return "Metal";
        case LlamacppGpuApi::None: break;
    }
    return "none";
}

// Returns the effective --fit mode (true: fits each
// device on its own; false: split proportional to free memory
inline std::optional<bool> llamacpp_layer_split_fit_mode(
        const std::string& custom_args,
        const char* split_env = std::getenv("LLAMA_ARG_SPLIT_MODE"),
        const char* tensor_env = std::getenv("LLAMA_ARG_TENSOR_SPLIT"),
        const char* fit_target_env = std::getenv("LLAMA_ARG_FIT_TARGET"),
        const char* rpc_env = std::getenv("LLAMA_ARG_RPC"),
        const char* fit_env = std::getenv("LLAMA_ARG_FIT"),
        const char* main_gpu_env = std::getenv("LLAMA_ARG_MAIN_GPU"),
        const char* gpu_layers_env = std::getenv("LLAMA_ARG_N_GPU_LAYERS")) {
    if (tensor_env || fit_target_env || rpc_env || main_gpu_env) return std::nullopt;
    std::string split_mode = split_env ? split_env : "layer";
    std::string fit_mode = fit_env ? fit_env : "on";
    std::string gpu_layers = gpu_layers_env ? gpu_layers_env : "auto";
    const auto args = utils::parse_custom_args(custom_args);
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto eq = args[i].find('=');
        const auto flag = args[i].substr(0, eq);
        auto value = [&]() -> std::string {
            if (eq != std::string::npos) return args[i].substr(eq + 1);
            return i + 1 < args.size() ? args[++i] : "";
        };
        if (flag == "-ts" || flag == "--tensor-split" ||
            flag == "-mg" || flag == "--main-gpu" ||
            flag == "-fitt" || flag == "--fit-target" || flag == "--rpc" ||
            flag == "-devd" || flag == "--device-draft" || flag == "--spec-draft-device" ||
            flag == "-otd" || flag == "--override-tensor-draft" ||
            flag == "--spec-draft-override-tensor" ||
            flag == "-ngld" || flag == "--gpu-layers-draft" ||
            flag == "--n-gpu-layers-draft" || flag == "--spec-draft-ngl") return std::nullopt;
        if (flag == "-sm" || flag == "--split-mode") split_mode = value();
        if (flag == "-fit" || flag == "--fit") fit_mode = value();
        if (flag == "-ngl" || flag == "--gpu-layers" || flag == "--n-gpu-layers")
            gpu_layers = value();
    }
    // Row/tensor split keep the KV cache on the main GPU: no aggregate budget.
    if (llamacpp_multi_gpu_lower(split_mode) != "layer") return std::nullopt;
    const std::string fit = llamacpp_multi_gpu_lower(fit_mode);
    // fit leaves a user-set layer count alone, so the default split applies.
    if (llamacpp_multi_gpu_lower(gpu_layers) != "auto" && gpu_layers != "-1") return false;
    if (fit == "on" || fit == "enabled" || fit == "true" || fit == "1" ||
        fit == "yes") return true;
    // Unknown values are treated like off: the stricter proportional model.
    return false;
}

struct LlamacppGpuInventory {
    std::vector<GPUInfo> nvidia;
    GPUInfo amd_igpu;
    std::vector<GPUInfo> amd_dgpus;
    // Windows HIP probe reports ordinals after inherited visibility filtering.
    bool hip_ordinals_are_visible = false;
    // Discrete GPUs a Vulkan build may also use whose memory Lemonade cannot
    // read (Intel Arc). They make an explicit Vulkan list ambiguous.
    std::size_t other_discrete = 0;
    // Whether a Vulkan driver (ICD) is installed per vendor. Without one,
    // ggml-vulkan does not see that vendor's GPUs.
    bool vulkan_nvidia = true;
    bool vulkan_amd = true;
};

struct LlamacppVulkanDrivers {
    bool nvidia = false;
    bool amd = false;
};

// Classifies Vulkan ICD manifests by file name (nvidia_icd.json, radeon_icd.*,
// amd_icd*). `override_files` is VK_DRIVER_FILES / VK_ICD_FILENAMES, which
// replace the search directories and suppress VK_ADD_DRIVER_FILES.
// Driver filters depend on the loader version; do not infer a split when set.
inline LlamacppVulkanDrivers llamacpp_vulkan_drivers(
        const std::vector<std::string>& manifest_dirs,
        const std::optional<std::string>& override_files,
        const std::optional<std::string>& add_files,
        const char* select_filter = nullptr, const char* disable_filter = nullptr) {
    LlamacppVulkanDrivers drivers;
    if (select_filter || disable_filter) return drivers;
    auto classify = [&](const std::string& path) {
        const auto slash = path.find_last_of("/\\");
        const std::string name = llamacpp_multi_gpu_lower(
            slash == std::string::npos ? path : path.substr(slash + 1));
        if (name.rfind("nvidia", 0) == 0) drivers.nvidia = true;
        if (name.rfind("radeon", 0) == 0 || name.rfind("amd", 0) == 0) drivers.amd = true;
    };
    auto classify_list = [&](const std::string& list) {
        std::size_t begin = 0;
        while (begin <= list.size()) {
            const auto end = list.find(':', begin);
            classify(list.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
            if (end == std::string::npos) break;
            begin = end + 1;
        }
    };
    if (override_files) {
        classify_list(*override_files);
    } else {
        for (const auto& dir : manifest_dirs) {
            std::error_code ec;
            for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
                 it.increment(ec)) {
                std::error_code file_ec;
                if (it->path().extension() == ".json" && it->is_regular_file(file_ec))
                    classify(it->path().filename().string());
            }
        }
        if (add_files) classify_list(*add_files);
    }
    return drivers;
}

// The device-selection environment the child llama-server will see.
struct LlamacppGpuEnv {
    std::optional<std::string> cuda_visible_devices;
    std::optional<std::string> cuda_device_order;
    std::optional<std::string> hip_visible_devices;
    std::optional<std::string> rocr_visible_devices;
    std::optional<std::string> gpu_device_ordinal;
    std::optional<std::string> ggml_vk_visible_devices;

    static LlamacppGpuEnv from_process() {
        auto get = [](const char* name) -> std::optional<std::string> {
            const char* value = std::getenv(name);
            return value ? std::optional<std::string>(value) : std::nullopt;
        };
        LlamacppGpuEnv env;
        env.cuda_visible_devices = get("CUDA_VISIBLE_DEVICES");
        env.cuda_device_order = get("CUDA_DEVICE_ORDER");
        env.hip_visible_devices = get("HIP_VISIBLE_DEVICES");
        env.rocr_visible_devices = get("ROCR_VISIBLE_DEVICES");
        env.gpu_device_ordinal = get("GPU_DEVICE_ORDINAL");
        env.ggml_vk_visible_devices = get("GGML_VK_VISIBLE_DEVICES");
        return env;
    }
};

struct LlamacppSplitMemory {
    LlamacppGpuApi api = LlamacppGpuApi::None;
    std::vector<double> device_free_gib;  // one entry per device llama.cpp uses
    bool fit = true;
    int64_t layer_count = 0;  // 0: no layer granularity (tensor parallel)

    std::size_t device_count() const { return device_free_gib.size(); }
    double total_free_gib() const {
        double total = 0.0;
        for (double free : device_free_gib) total += free;
        return total;
    }
    AutoContextGpuSplit budget_split() const {
        return AutoContextGpuSplit{device_free_gib, layer_count, fit};
    }
};

// Empty filter: every device is compatible with the installed build.
using LlamacppGpuFilter = std::function<bool(const GPUInfo&)>;

namespace llamacpp_multi_gpu_detail {

inline std::vector<std::string> csv(const std::string& value) {
    std::vector<std::string> result;
    for (std::size_t begin = 0; ; ) {
        const auto comma = value.find(',', begin);
        std::string token = value.substr(begin, comma == std::string::npos
                                                    ? comma : comma - begin);
        const auto first = token.find_first_not_of(" \t");
        const auto last = token.find_last_not_of(" \t");
        result.push_back(first == std::string::npos ? "" : token.substr(first, last - first + 1));
        if (comma == std::string::npos) return result;
        begin = comma + 1;
    }
}

inline std::optional<int> non_negative(const std::string& token) {
    if (token.empty() || token.size() > 6 ||
        token.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return std::stoi(token);
}

// "CUDA1" / "rocm0" / "Vulkan2" -> ordinal. llama.cpp matches device names
// case-insensitively.
inline std::optional<int> device_ordinal(const std::string& token, const std::string& prefix) {
    const std::string lower = llamacpp_multi_gpu_lower(token);
    const std::string lower_prefix = llamacpp_multi_gpu_lower(prefix);
    if (lower.size() <= lower_prefix.size() || lower.compare(0, lower_prefix.size(), lower_prefix) != 0)
        return std::nullopt;
    return non_negative(lower.substr(lower_prefix.size()));
}

struct Visible {
    std::vector<const GPUInfo*> devices;  // in runtime order when order_known
    std::vector<bool> discrete;
    bool order_known = false;
};

// Resolve an explicit --device list against what the runtime exposes. With a
// known order each ordinal maps to one GPU. Otherwise only a list naming every
// exposed device exactly once is unambiguous (the set is then known, the order
// is irrelevant for a sum).
inline std::optional<std::vector<const GPUInfo*>> resolve_device_list(
        const std::string& device, const std::string& prefix, const Visible& visible) {
    std::vector<int> ordinals;
    std::set<int> seen;
    for (const auto& token : csv(device)) {
        const auto ordinal = device_ordinal(token, prefix);
        if (!ordinal || !seen.insert(*ordinal).second) return std::nullopt;
        ordinals.push_back(*ordinal);
    }
    std::vector<const GPUInfo*> selected;
    if (visible.order_known) {
        for (int ordinal : ordinals) {
            if (ordinal >= static_cast<int>(visible.devices.size())) return std::nullopt;
            selected.push_back(visible.devices[ordinal]);
        }
        return selected;
    }
    if (ordinals.size() != visible.devices.size()) return std::nullopt;
    for (int ordinal : ordinals) {
        if (ordinal >= static_cast<int>(visible.devices.size())) return std::nullopt;
    }
    return visible.devices;
}

// llama.cpp's default: all discrete GPUs, integrated GPUs only without any.
inline std::vector<const GPUInfo*> default_devices(const Visible& visible) {
    std::vector<const GPUInfo*> discrete;
    std::vector<const GPUInfo*> integrated;
    for (std::size_t i = 0; i < visible.devices.size(); ++i)
        (visible.discrete[i] ? discrete : integrated).push_back(visible.devices[i]);
    return discrete.empty() ? integrated : discrete;
}

inline std::optional<Visible> cuda_visible(const LlamacppGpuInventory& inventory,
                                           const LlamacppGpuEnv& env) {
    std::vector<const GPUInfo*> gpus;
    for (const auto& gpu : inventory.nvidia) {
        if (gpu.available && !gpu.driver_missing) gpus.push_back(&gpu);
    }
    bool pci_order = env.cuda_device_order &&
        llamacpp_multi_gpu_lower(*env.cuda_device_order) == "pci_bus_id";
    if (pci_order) {
        std::vector<std::pair<std::string, const GPUInfo*>> ordered;
        std::set<std::string> seen;
        for (const auto* gpu : gpus) {
            // nvidia-smi uses an eight-digit domain, while other probes may use four.
            std::string id = llamacpp_multi_gpu_lower(gpu->pci_bus_id);
            const auto domain_end = id.find(':');
            if (domain_end == 4) id.insert(0, 4, '0');
            if (id.size() != 16 || id[8] != ':' || id[11] != ':' || id[14] != '.' ||
                id.substr(0, 8).find_first_not_of("0123456789abcdef") != std::string::npos ||
                id.substr(9, 2).find_first_not_of("0123456789abcdef") != std::string::npos ||
                id.substr(12, 2).find_first_not_of("0123456789abcdef") != std::string::npos ||
                id[15] < '0' || id[15] > '7' || !seen.insert(id).second) {
                pci_order = false;
                break;
            }
            ordered.emplace_back(id, gpu);
        }
        if (pci_order) {
            std::sort(ordered.begin(), ordered.end());
            for (std::size_t i = 0; i < ordered.size(); ++i) gpus[i] = ordered[i].second;
        }
    }

    Visible visible;
    if (!env.cuda_visible_devices) {
        visible.devices = gpus;
        visible.order_known = pci_order;
    } else {
        const auto tokens = csv(*env.cuda_visible_devices);
        bool any_numeric = false, any_uuid = false;
        std::vector<int> numeric;
        for (const auto& token : tokens) {
            const GPUInfo* match = nullptr;
            if (const auto index = non_negative(token)) {
                any_numeric = true;
                if (!pci_order) {
                    numeric.push_back(*index);
                    continue;
                }
                if (static_cast<std::size_t>(*index) < gpus.size()) match = gpus[*index];
            } else if (llamacpp_multi_gpu_lower(token).rfind("gpu-", 0) == 0 && token.size() > 4) {
                any_uuid = true;
                const std::string wanted = llamacpp_multi_gpu_lower(token);
                for (const auto* gpu : gpus) {
                    if (llamacpp_multi_gpu_lower(gpu->uuid).rfind(wanted, 0) != 0) continue;
                    if (match) return std::nullopt;  // ambiguous prefix
                    match = gpu;
                }
            }
            // CUDA stops exposing devices at the first invalid entry.
            if (!match) break;
            if (std::find(visible.devices.begin(), visible.devices.end(), match) !=
                visible.devices.end()) return std::nullopt;
            visible.devices.push_back(match);
        }
        if (!numeric.empty()) {
            // Unknown CUDA ordinal order: only "every GPU" is unambiguous.
            if (any_uuid) return std::nullopt;
            std::set<int> unique(numeric.begin(), numeric.end());
            std::set<int> all;
            for (std::size_t i = 0; i < gpus.size(); ++i) all.insert(static_cast<int>(i));
            if (unique.size() != numeric.size() || unique != all) return std::nullopt;
            visible.devices = gpus;
            visible.order_known = false;
        } else {
            visible.order_known = any_uuid || any_numeric;
        }
    }
    visible.discrete.assign(visible.devices.size(), true);
    return visible;
}

inline std::optional<Visible> rocm_visible(const LlamacppGpuInventory& inventory,
                                           const LlamacppGpuEnv& env) {
    std::vector<const GPUInfo*> gpus;
    std::vector<bool> discrete;
    if (inventory.amd_igpu.available) {
        gpus.push_back(&inventory.amd_igpu);
        discrete.push_back(false);
    }
    for (const auto& gpu : inventory.amd_dgpus) {
        if (!gpu.available) continue;
        gpus.push_back(&gpu);
        discrete.push_back(true);
    }
    // A GPU without hip_index is not an HSA agent when the probe ran for others.
    const bool probed = std::any_of(gpus.begin(), gpus.end(),
                                    [](const GPUInfo* gpu) { return gpu->hip_index >= 0; });
    std::vector<std::pair<const GPUInfo*, bool>> agents;
    for (std::size_t i = 0; i < gpus.size(); ++i) {
        if (!probed || gpus[i]->hip_index >= 0) agents.push_back({gpus[i], discrete[i]});
    }
    if (probed) {
        std::sort(agents.begin(), agents.end(), [](const auto& a, const auto& b) {
            return a.first->hip_index < b.first->hip_index;
        });
        for (std::size_t i = 1; i < agents.size(); ++i) {
            if (agents[i].first->hip_index == agents[i - 1].first->hip_index) return std::nullopt;
        }
    }

    // GPU_DEVICE_ORDINAL filters below the other masks and renumbers them;
    // stacked masks do as well. Neither has a defined mapping here.
    if (env.gpu_device_ordinal) return std::nullopt;
    const int masks = (env.hip_visible_devices ? 1 : 0) + (env.cuda_visible_devices ? 1 : 0) +
                      (env.rocr_visible_devices ? 1 : 0);
    if (masks > 1) return std::nullopt;

    Visible visible;
    if (inventory.hip_ordinals_are_visible && masks != 0) {
        if (!probed) return std::nullopt;
        for (std::size_t i = 0; i < agents.size(); ++i) {
            if (agents[i].first->hip_index != static_cast<int>(i)) return std::nullopt;
        }
    }
    if (masks == 0 || inventory.hip_ordinals_are_visible) {
        for (const auto& [gpu, is_discrete] : agents) {
            visible.devices.push_back(gpu);
            visible.discrete.push_back(is_discrete);
        }
        visible.order_known = probed;
        return visible;
    }

    const bool rocr = env.rocr_visible_devices.has_value();
    const std::string& mask = rocr ? *env.rocr_visible_devices
        : env.hip_visible_devices ? *env.hip_visible_devices : *env.cuda_visible_devices;
    for (const auto& token : csv(mask)) {
        const std::pair<const GPUInfo*, bool>* match = nullptr;
        if (const auto index = non_negative(token)) {
            if (!probed) return std::nullopt;
            for (const auto& agent : agents) {
                if (agent.first->hip_index == *index) match = &agent;
            }
        } else if (rocr && llamacpp_multi_gpu_lower(token).rfind("gpu-", 0) == 0) {
            for (const auto& agent : agents) {
                if (!agent.first->uuid.empty() &&
                    llamacpp_multi_gpu_lower(agent.first->uuid) == llamacpp_multi_gpu_lower(token)) {
                    if (match) return std::nullopt;
                    match = &agent;
                }
            }
        }
        if (!match) break;  // the runtime stops at the first invalid entry
        if (std::find(visible.devices.begin(), visible.devices.end(), match->first) !=
            visible.devices.end()) return std::nullopt;
        visible.devices.push_back(match->first);
        visible.discrete.push_back(match->second);
    }
    // Whether HIP renumbers in mask order is not relied upon.
    visible.order_known = false;
    return visible;
}

}  // namespace llamacpp_multi_gpu_detail

// `env` must describe the child's environment, including any mask the managed
// launcher adds. Every selected GPU must be discrete, report its own usage,
// and be supported by the installed build (`compatible`).
inline std::optional<LlamacppSplitMemory> select_llamacpp_split_memory(
        LlamacppGpuApi api, const LlamacppGpuInventory& inventory,
        const std::string& device, const LlamacppGpuEnv& env,
        const LlamacppGpuFilter& compatible = {}) {
    namespace d = llamacpp_multi_gpu_detail;
    std::string requested = device;
    if (llamacpp_multi_gpu_lower(requested) == "auto") requested.clear();
    if (llamacpp_multi_gpu_lower(requested) == "none") return std::nullopt;

    std::vector<const GPUInfo*> selected;
    switch (api) {
        case LlamacppGpuApi::Cuda: {
            if (has_cuda_uuid_selection(requested)) {
                // The launcher sets CUDA_VISIBLE_DEVICES to exactly these UUIDs.
                try {
                    const auto resolved = resolve_cuda_uuid_selection(requested, inventory.nvidia);
                    for (const auto pos : resolved.positions) selected.push_back(&inventory.nvidia[pos]);
                } catch (const std::invalid_argument&) {
                    return std::nullopt;
                }
                break;
            }
            const auto visible = d::cuda_visible(inventory, env);
            if (!visible) return std::nullopt;
            if (requested.empty()) {
                selected = d::default_devices(*visible);
            } else if (const auto list = d::resolve_device_list(requested, "CUDA", *visible)) {
                selected = *list;
            } else {
                return std::nullopt;
            }
            break;
        }
        case LlamacppGpuApi::Rocm: {
            const auto visible = d::rocm_visible(inventory, env);
            if (!visible) return std::nullopt;
            if (requested.empty()) {
                selected = d::default_devices(*visible);
            } else if (const auto list = d::resolve_device_list(requested, "ROCm", *visible)) {
                selected = *list;
            } else {
                return std::nullopt;
            }
            break;
        }
        case LlamacppGpuApi::Vulkan: {
            if (env.ggml_vk_visible_devices) return std::nullopt;  // raw Vulkan indices
            d::Visible visible;
            bool unknown_nvidia = false;
            for (const auto& gpu : inventory.nvidia) {
                if (!gpu.available || !inventory.vulkan_nvidia) continue;
                if (!gpu.driver_missing && gpu.vram_gb > 0.0) {
                    visible.devices.push_back(&gpu);
                } else {
                    unknown_nvidia = true;
                }
            }
            for (const auto& gpu : inventory.amd_dgpus) {
                if (gpu.available && inventory.vulkan_amd) visible.devices.push_back(&gpu);
            }
            visible.discrete.assign(visible.devices.size(), true);
            if (requested.empty()) {
                // Unlisted discrete GPUs (Intel) also take layers: their memory
                // is simply not counted, which only underestimates.
                selected = visible.devices;
            } else {
                // Vulkan ordinals are enumeration order, unknown here. A list is
                // unambiguous only if the runtime exposes exactly these GPUs.
                if (inventory.other_discrete > 0 || unknown_nvidia ||
                    inventory.amd_igpu.available) return std::nullopt;
                const auto list = d::resolve_device_list(requested, "Vulkan", visible);
                if (!list) return std::nullopt;
                selected = *list;
            }
            break;
        }
        case LlamacppGpuApi::Metal:  // one MTLDevice: nothing to split
        case LlamacppGpuApi::None:
            return std::nullopt;
    }

    if (selected.size() < 2) return std::nullopt;
    LlamacppSplitMemory result;
    result.api = api;
    std::set<const GPUInfo*> unique;
    for (const auto* gpu : selected) {
        if (!unique.insert(gpu).second || gpu == &inventory.amd_igpu || gpu->unified_memory ||
            gpu->driver_missing || (compatible && !compatible(*gpu)) ||
            !std::isfinite(gpu->vram_gb) || !std::isfinite(gpu->vram_used_gb) ||
            gpu->vram_gb <= 0.0 || gpu->vram_used_gb < 0.0) return std::nullopt;
        result.device_free_gib.push_back((std::max)(0.0, gpu->vram_gb - gpu->vram_used_gb));
    }
    return result;
}

// Number of tensor-parallel workers eligible for the default memory budget.
inline std::optional<int> vllm_parallel_world_size_from_args(const std::vector<std::string>& args) {
    int tensor = 1, pipeline = 1, data = 1;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto eq = args[i].find('=');
        const auto flag = backends::normalize_vllm_flag(args[i].substr(0, eq));
        // Explicit worker IDs can select devices other than the first visible GPUs.
        if (flag == "--device-ids") return std::nullopt;
        if (flag == "--gpu-memory-utilization" || flag == "--kv-cache-memory-bytes" ||
            flag == "--num-gpu-blocks-override" || flag == "--config")
            return std::nullopt;
        int* target = flag == "-tp" || flag == "--tensor-parallel-size" ? &tensor
            : flag == "-pp" || flag == "--pipeline-parallel-size" ? &pipeline
            : flag == "-dp" || flag == "--data-parallel-size" ? &data : nullptr;
        if (!target) continue;
        const std::string value = eq != std::string::npos ? args[i].substr(eq + 1)
            : (i + 1 < args.size() ? args[++i] : "");
        const auto parsed = llamacpp_multi_gpu_detail::non_negative(value);
        if (!parsed || *parsed < 1) return std::nullopt;
        *target = *parsed;
    }
    // Pipeline stages may own unequal layer counts. Data replicas each own a full model.
    if (pipeline != 1 || data != 1) return std::nullopt;
    return tensor;
}

inline std::optional<int> vllm_parallel_world_size(const std::string& custom_args) {
    return vllm_parallel_world_size_from_args(utils::parse_custom_args(custom_args));
}

// vLLM (ROCm) runs its tensor-parallel workers on the first `world_size` HIP devices
// and shards weights and KV evenly, so the smallest GPU bounds every shard.
inline std::optional<LlamacppSplitMemory> select_vllm_split_memory(
        const LlamacppGpuInventory& inventory, int world_size, const LlamacppGpuEnv& env,
        const LlamacppGpuFilter& compatible = {}) {
    if (world_size < 2) return std::nullopt;
    const auto visible = llamacpp_multi_gpu_detail::rocm_visible(inventory, env);
    const auto count = static_cast<std::size_t>(world_size);
    if (!visible || visible->devices.size() < count ||
        (!visible->order_known && visible->devices.size() != count)) return std::nullopt;
    double tightest = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < count; ++i) {
        const GPUInfo* gpu = visible->devices[i];
        if (!visible->discrete[i] || gpu->unified_memory || (compatible && !compatible(*gpu)) ||
            !std::isfinite(gpu->vram_gb) || !std::isfinite(gpu->vram_used_gb) ||
            gpu->vram_gb <= 0.0 || gpu->vram_used_gb < 0.0) return std::nullopt;
        constexpr double default_utilization = 0.92;
        const double free_gib = (std::max)(0.0, gpu->vram_gb - gpu->vram_used_gb);
        tightest = (std::min)({tightest, free_gib, gpu->vram_gb * default_utilization});
    }
    LlamacppSplitMemory result;
    result.api = LlamacppGpuApi::Rocm;
    result.device_free_gib.assign(count, tightest);
    result.fit = false;
    return result;
}

}  // namespace lemon
