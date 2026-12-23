#pragma once

#include <lemon/system_info.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace lemon {

struct VulkanDevice {
    uint32_t vendor_id = 0;
    bool discrete = false;
    bool integrated = false;
    std::string name;
    double vram_gb = 0.0;        // sum of the device-local heaps
    double vram_free_gb = -1.0;  // -1 when the driver reports no budget
};

// Devices in the order the Vulkan loader returns them, which is the numbering
// GGML_VK_VISIBLE_DEVICES uses. Empty without a loader or driver.
std::vector<VulkanDevice> query_vulkan_devices();

// query_vulkan_devices() on a host with an Intel dGPU, empty on any other host,
// so that only those hosts load their Vulkan drivers into the server.
std::vector<VulkanDevice> query_intel_dgpu_host_vulkan_devices();

namespace vulkan_devices_detail {

inline constexpr uint32_t kIntelVendorId = 0x8086;

// Mesa's Vulkan-on-D3D12 driver lists each GPU a second time next to its own driver.
inline bool is_d3d12_duplicate(const VulkanDevice& device) {
    return device.name.rfind("Microsoft Direct3D12", 0) == 0;
}

inline bool is_intel_dgpu(const VulkanDevice& device) {
    return device.discrete && device.vendor_id == kIntelVendorId && !is_d3d12_duplicate(device);
}

// Positions in `devices` of the ones ggml lists, in ggml's order. `visible_env` is
// the inherited GGML_VK_VISIBLE_DEVICES, which renumbers the devices.
inline std::vector<std::size_t> visible_devices(const std::vector<VulkanDevice>& devices,
                                                const char* visible_env) {
    std::vector<std::size_t> visible;
    if (visible_env) {
        std::string list = visible_env;
        std::replace(list.begin(), list.end(), ',', ' ');
        std::istringstream stream(list);
        for (std::size_t index; stream >> index;) {
            if (index >= devices.size()) return {};
            visible.push_back(index);
        }
    } else {
        for (std::size_t i = 0; i < devices.size(); ++i) {
            if ((devices[i].discrete || devices[i].integrated) &&
                !is_d3d12_duplicate(devices[i])) visible.push_back(i);
        }
    }
    return visible;
}

}  // namespace vulkan_devices_detail

// Intel dGPUs with their ggml ordinal ("Vulkan<index>") and memory.
inline std::vector<GPUInfo> intel_dgpus_from_vulkan(const std::vector<VulkanDevice>& devices,
                                                    const char* visible_env = nullptr) {
    const auto visible = vulkan_devices_detail::visible_devices(devices, visible_env);
    std::vector<GPUInfo> gpus;
    for (std::size_t ordinal = 0; ordinal < visible.size(); ++ordinal) {
        const VulkanDevice& device = devices[visible[ordinal]];
        if (!vulkan_devices_detail::is_intel_dgpu(device)) continue;
        GPUInfo gpu;
        gpu.name = device.name;
        gpu.available = true;
        gpu.index = static_cast<int>(ordinal);
        gpu.vram_gb = device.vram_gb;
        if (device.vram_free_gb >= 0.0)
            gpu.vram_used_gb = (std::max)(0.0, device.vram_gb - device.vram_free_gb);
        gpus.push_back(gpu);
    }
    return gpus;
}

inline bool vulkan_shows_other_dgpu(const std::vector<VulkanDevice>& devices,
                                    const char* visible_env = nullptr) {
    const auto visible = vulkan_devices_detail::visible_devices(devices, visible_env);
    return std::any_of(visible.begin(), visible.end(), [&](std::size_t i) {
        return devices[i].discrete && !vulkan_devices_detail::is_intel_dgpu(devices[i]);
    });
}

// GGML_VK_VISIBLE_DEVICES that hides the integrated GPUs next to an Intel dGPU, or
// "" when there is nothing to hide. An iGPU reports system RAM as its memory, so
// engines that pick the largest GPU would otherwise prefer it over the dGPU.
inline std::string vulkan_mask_without_igpus(const std::vector<VulkanDevice>& devices) {
    using namespace vulkan_devices_detail;
    if (std::none_of(devices.begin(), devices.end(), is_intel_dgpu) ||
        std::none_of(devices.begin(), devices.end(),
                     [](const VulkanDevice& device) { return device.integrated; })) return "";
    std::string mask;
    for (std::size_t i = 0; i < devices.size(); ++i) {
        if (!devices[i].discrete || is_d3d12_duplicate(devices[i])) continue;
        if (!mask.empty()) mask += ",";
        mask += std::to_string(i);
    }
    return mask;
}

}  // namespace lemon
