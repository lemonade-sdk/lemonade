#pragma once

#include <lemon/cuda_device_selection.h>
#include <lemon/system_info.h>

#include <algorithm>
#include <cctype>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace lemon {

enum class GpuMemoryVendor { Any, Amd, Nvidia, Metal, Intel };

struct GpuMemoryPool {
    double total_gb = 0.0;
    double used_gb = -1.0;
    std::string label;
    GpuMemoryVendor vendor = GpuMemoryVendor::Any;
    bool unified = false;
    double physical_total_gb = 0.0;
    // Unified AMD only: the carve-out part of total_gb, and per-part usage.
    double dedicated_gb = 0.0;
    double dedicated_used_gb = -1.0;
    double shared_used_gb = -1.0;
};

struct GpuTargetIndices {
    bool targets_vendor = false;
    bool valid = true;
    std::vector<int> indices;
};

inline std::string gpu_memory_ascii_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

inline GpuTargetIndices gpu_indices_for_target(const std::string& device,
                                                const std::string& prefix) {
    GpuTargetIndices result;
    const std::string lower_device = gpu_memory_ascii_lower(device);
    const std::string lower_prefix = gpu_memory_ascii_lower(prefix);
    if (lower_device.rfind(lower_prefix, 0) != 0) return result;

    result.targets_vendor = true;
    if (lower_device == lower_prefix) return result;

    std::istringstream stream(lower_device);
    std::string token;
    while (std::getline(stream, token, ',')) {
        if (token.rfind(lower_prefix, 0) != 0 || token.size() == lower_prefix.size()) {
            result.valid = false;
            result.indices.clear();
            return result;
        }
        try {
            size_t consumed = 0;
            int index = std::stoi(token.substr(lower_prefix.size()), &consumed);
            if (consumed != token.size() - lower_prefix.size() || index < 0) {
                result.valid = false;
                result.indices.clear();
                return result;
            }
            result.indices.push_back(index);
        } catch (...) {
            result.valid = false;
            result.indices.clear();
            return result;
        }
    }
    return result;
}

inline GpuMemoryVendor gpu_memory_vendor_for_target(const std::string& backend,
                                                     const std::string& device) {
    const std::string lower_backend = gpu_memory_ascii_lower(backend);
    const std::string lower_device = gpu_memory_ascii_lower(device);
    if (lower_backend == "cuda" || lower_device.rfind("cuda", 0) == 0)
        return GpuMemoryVendor::Nvidia;
    if (lower_backend.rfind("rocm", 0) == 0 || lower_device.rfind("rocm", 0) == 0)
        return GpuMemoryVendor::Amd;
    if (lower_backend == "metal" || lower_device.rfind("metal", 0) == 0)
        return GpuMemoryVendor::Metal;
    return GpuMemoryVendor::Any;
}

inline bool gpu_memory_target_is_vulkan(const std::string& backend, const std::string& device) {
    const std::string lower_backend = gpu_memory_ascii_lower(backend);
    return lower_backend == "vulkan" ||
        (lower_backend == "system" && gpu_memory_ascii_lower(device).rfind("vulkan", 0) == 0);
}

inline bool gpu_memory_spans_amd_heaps(const std::string& backend,
                                       const std::string& device,
                                       const std::vector<GPUInfo>& nvidia_gpus) {
    const std::string lower_backend = gpu_memory_ascii_lower(backend);
#ifdef _WIN32
    const std::string lower_device = gpu_memory_ascii_lower(device);
    // On Windows, HIP allocates from dedicated and shared memory like Vulkan
    // (WDDM manages both); on Linux, ROCm sees only the KFD pool. HIP lists
    // only AMD GPUs, so an NVIDIA GPU cannot take a ROCm load.
    if (lower_backend.rfind("rocm", 0) == 0 ||
        (lower_backend == "system" && lower_device.rfind("rocm", 0) == 0)) {
        return true;
    }
#endif
    if (lower_backend != "nathanw" && !gpu_memory_target_is_vulkan(backend, device)) return false;
    // llama.cpp prefers a discrete GPU, and GPUInfo has no Vulkan ordinal to match.
    for (const auto& gpu : nvidia_gpus) {
        if (gpu.available) return false;
    }
    return true;
}

inline GpuMemoryPool select_gpu_memory_pool(GpuMemoryVendor vendor,
                                             const GPUInfo& amd_igpu,
                                             const std::vector<GPUInfo>& amd_dgpus,
                                             const std::vector<GPUInfo>& nvidia_gpus,
                                             const GPUInfo& apple,
                                             const std::string& device = "",
                                             const std::optional<std::string>& cuda_visible_devices =
                                                 std::nullopt,
                                             const std::vector<GPUInfo>& intel_dgpus = {},
                                             bool other_vulkan_dgpu = true) {
    auto pool_for = [](const GPUInfo& gpu, const std::string& label,
                       GpuMemoryVendor vendor, bool unified = false) {
        double used_gb = gpu.vram_used_gb;
        if (unified) {
            used_gb = gpu.vram_used_gb >= 0.0 && gpu.virtual_used_gb >= 0.0
                ? gpu.vram_used_gb + gpu.virtual_used_gb
                : -1.0;
        }
        const double total_gb = gpu.vram_gb + (unified ? gpu.virtual_gb : 0.0);
        // AMD VRAM + GTT is a GPU allocation limit, not total physical RAM.
        GpuMemoryPool pool{total_gb, used_gb, label, vendor, unified, 0.0};
        if (unified) {
            pool.dedicated_gb = gpu.vram_gb;
            pool.dedicated_used_gb = gpu.vram_used_gb;
            pool.shared_used_gb = gpu.virtual_used_gb;
        }
        return pool;
    };
    auto most_constrained = [](const std::vector<GpuMemoryPool>& pools) {
        GpuMemoryPool result;
        for (const auto& pool : pools) {
            if (pool.total_gb <= 0) continue;
            const double available = pool.used_gb < 0.0
                ? 0.0
                : pool.total_gb - pool.used_gb;
            const double result_available = result.used_gb < 0.0
                ? 0.0
                : result.total_gb - result.used_gb;
            if (result.total_gb <= 0 || available < result_available)
                result = pool;
        }
        return result;
    };
    auto select_amd = [&]() -> GpuMemoryPool {
        // A UMA carve-out can be zero; the iGPU's pool is carve-out plus GTT.
        const bool igpu_has_memory =
            amd_igpu.available && amd_igpu.vram_gb + amd_igpu.virtual_gb > 0;
        std::vector<const GPUInfo*> devices;
        if (igpu_has_memory) devices.push_back(&amd_igpu);
        for (const auto& gpu : amd_dgpus)
            if (gpu.available && gpu.vram_gb > 0) devices.push_back(&gpu);
        auto target = gpu_indices_for_target(device, "ROCm");
        if (target.targets_vendor && !target.valid) return {};
        if (!target.indices.empty()) {
#ifdef _WIN32
            const bool probed = std::any_of(devices.begin(), devices.end(),
                                            [](const GPUInfo* gpu) { return gpu->hip_index >= 0; });
#else
            const bool probed = false;
#endif
            std::vector<GpuMemoryPool> pools;
            for (int index : target.indices) {
                const GPUInfo* match = nullptr;
                if (probed) {
                    for (const GPUInfo* gpu : devices) {
                        if (gpu->hip_index != index) continue;
                        if (match) return {};
                        match = gpu;
                    }
                } else if (index < static_cast<int>(devices.size())) {
                    match = devices[index];
                }
                if (!match) continue;
                pools.push_back(pool_for(*match, "AMD ROCm" + std::to_string(index),
                                         GpuMemoryVendor::Amd,
                                         match == &amd_igpu));
            }
            return most_constrained(pools);
        }
        for (const auto& gpu : amd_dgpus) {
            if (gpu.available && gpu.vram_gb > 0)
                return pool_for(gpu, "AMD dGPU", GpuMemoryVendor::Amd);
        }
        if (igpu_has_memory) {
            return pool_for(amd_igpu, "AMD iGPU", GpuMemoryVendor::Amd, true);
        }
        return {};
    };
    auto select_nvidia = [&](bool apply_visibility) -> GpuMemoryPool {
        // Stable UUID selections pin the physical GPU, not its position in the
        // inherited CUDA visibility mask. Use the same selection as the launcher.
        if (has_cuda_uuid_selection(device)) {
            try {
                const auto selected = resolve_cuda_uuid_selection(device, nvidia_gpus);
                std::vector<GpuMemoryPool> pools;
                for (std::size_t i = 0; i < selected.positions.size(); ++i) {
                    const auto& gpu = nvidia_gpus[selected.positions[i]];
                    if (gpu.vram_gb <= 0.0) return {};
                    pools.push_back(pool_for(gpu, "NVIDIA CUDA" + std::to_string(i),
                                             GpuMemoryVendor::Nvidia));
                }
                return most_constrained(pools);
            } catch (const std::invalid_argument&) {
                return {};  // Do not silently size against a different GPU.
            }
        }
        auto target = gpu_indices_for_target(device, "CUDA");
        if (target.targets_vendor && !target.valid) return {};
        std::vector<const GPUInfo*> visible_gpus;
        if (!apply_visibility || !cuda_visible_devices.has_value()) {
            for (const auto& gpu : nvidia_gpus) {
                if (gpu.available && gpu.vram_gb > 0) visible_gpus.push_back(&gpu);
            }
        } else {
            std::istringstream stream(*cuda_visible_devices);
            std::string token;
            while (std::getline(stream, token, ',')) {
                const GPUInfo* match = nullptr;
                try {
                    size_t consumed = 0;
                    int physical_index = std::stoi(token, &consumed);
                    if (consumed == token.size() && physical_index >= 0) {
                        for (const auto& gpu : nvidia_gpus) {
                            if (gpu.available && gpu.vram_gb > 0 &&
                                gpu.index == physical_index) {
                                match = &gpu;
                                break;
                            }
                        }
                    }
                } catch (...) {
                }
                if (!match && token.rfind("GPU-", 0) == 0) {
                    for (const auto& gpu : nvidia_gpus) {
                        if (gpu.available && gpu.vram_gb > 0 &&
                            gpu.uuid.rfind(token, 0) == 0) {
                            if (match) {
                                match = nullptr;  // Ambiguous UUID prefix.
                                break;
                            }
                            match = &gpu;
                        }
                    }
                }
                // CUDA stops exposing devices at the first invalid entry (for example,
                // CUDA_VISIBLE_DEVICES=2,-1,3 exposes only physical GPU 2).
                if (!match) break;
                visible_gpus.push_back(match);
            }
        }

        if (!target.indices.empty()) {
            std::vector<GpuMemoryPool> pools;
            for (int index : target.indices) {
                if (index >= static_cast<int>(visible_gpus.size())) continue;
                pools.push_back(pool_for(*visible_gpus[index],
                                         "NVIDIA CUDA" + std::to_string(index),
                                         GpuMemoryVendor::Nvidia));
            }
            return most_constrained(pools);
        }
        if (!visible_gpus.empty())
            return pool_for(*visible_gpus.front(), "NVIDIA", GpuMemoryVendor::Nvidia);
        return {};
    };
    auto select_metal = [&]() -> GpuMemoryPool {
        if (apple.available && apple.vram_gb > 0)
            return {apple.vram_gb, apple.vram_used_gb, "Metal",
                    GpuMemoryVendor::Metal, apple.unified_memory,
                    apple.unified_memory ? apple.virtual_gb : 0.0};
        return {};
    };

    auto select_intel = [&]() -> GpuMemoryPool {
        const auto target = gpu_indices_for_target(device, "Vulkan");
        if (target.targets_vendor && !target.valid) return {};
        for (int index : target.indices) {
            if (std::none_of(intel_dgpus.begin(), intel_dgpus.end(),
                             [&](const GPUInfo& gpu) { return gpu.index == index; })) return {};
        }
        // llama.cpp splits layers over the selected GPUs, so together they hold at
        // least what the roomiest one does.
        const GPUInfo* roomiest = nullptr;
        const auto free_gb = [](const GPUInfo& gpu) {
            return gpu.vram_used_gb < 0.0 ? 0.0 : gpu.vram_gb - gpu.vram_used_gb;
        };
        for (const auto& gpu : intel_dgpus) {
            if (!gpu.available || gpu.vram_gb <= 0.0) continue;
            if (!target.indices.empty() &&
                std::find(target.indices.begin(), target.indices.end(), gpu.index) ==
                    target.indices.end()) continue;
            if (!roomiest || free_gb(gpu) > free_gb(*roomiest)) roomiest = &gpu;
        }
        return roomiest ? pool_for(*roomiest, "Intel dGPU", GpuMemoryVendor::Intel) : GpuMemoryPool{};
    };

    if (vendor == GpuMemoryVendor::Amd) return select_amd();
    if (vendor == GpuMemoryVendor::Nvidia) return select_nvidia(true);
    if (vendor == GpuMemoryVendor::Metal) return select_metal();

    if (has_cuda_uuid_selection(device)) {
        // A full NVIDIA UUID is unambiguous even if the backend is still auto.
        // ROCr UUIDs also start with GPU-, so only opt in for a known NVIDIA ID.
        const auto first = cuda_uuid_ascii_lower(device.substr(0, device.find(',')));
        for (const auto& gpu : nvidia_gpus) {
            if (!gpu.uuid.empty() && cuda_uuid_ascii_lower(gpu.uuid) == first) {
                return select_nvidia(true);
            }
        }
    }
    // An Intel dGPU stands in for integrated or host memory, and for another dGPU only
    // when Vulkan does not show that one or the device selection names the Intel dGPU.
    const auto has_vram = [](const GPUInfo& gpu) { return gpu.available && gpu.vram_gb > 0; };
    if (!other_vulkan_dgpu || !gpu_indices_for_target(device, "Vulkan").indices.empty() ||
        (std::none_of(amd_dgpus.begin(), amd_dgpus.end(), has_vram) &&
         std::none_of(nvidia_gpus.begin(), nvidia_gpus.end(), has_vram))) {
        const auto intel = select_intel();
        if (intel.total_gb > 0) return intel;
    }
    auto pool = select_amd();
    if (pool.total_gb > 0) return pool;
    pool = select_nvidia(false);
    if (pool.total_gb > 0) return pool;
    return select_metal();
}

} // namespace lemon
