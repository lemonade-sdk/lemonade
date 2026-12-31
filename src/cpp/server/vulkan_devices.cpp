#include "lemon/vulkan_devices.h"

#include "lemon/utils/aixlog.hpp"

#include <atomic>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

namespace lemon {

#if defined(_WIN32) || defined(__linux__)

namespace {

#ifdef _WIN32
#define LEMON_VKAPI __stdcall
#else
#define LEMON_VKAPI
#endif

// Minimal Vulkan ABI surface, so the build needs no Vulkan SDK. Names and layout
// follow vulkan_core.h.
using VkResult = int32_t;
using VkInstance = void*;
using VkPhysicalDevice = void*;

constexpr uint32_t kApiVersion11 = (1u << 22) | (1u << 12);
constexpr int32_t kTypeApplicationInfo = 0;
constexpr int32_t kTypeInstanceCreateInfo = 1;
constexpr int32_t kTypeMemoryProperties2 = 1000059006;
constexpr int32_t kTypeMemoryBudgetProperties = 1000237000;
constexpr uint32_t kDeviceTypeIntegrated = 1;
constexpr uint32_t kDeviceTypeDiscrete = 2;
constexpr uint32_t kHeapDeviceLocal = 1;
constexpr uint32_t kMaxHeaps = 16;

struct VkApplicationInfo {
    int32_t sType;
    const void* pNext;
    const char* pApplicationName;
    uint32_t applicationVersion;
    const char* pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    int32_t sType;
    const void* pNext;
    uint32_t flags;
    const VkApplicationInfo* pApplicationInfo;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    // pipelineCacheUUID, limits and sparseProperties, 548 bytes in the real struct.
    alignas(8) unsigned char unused[1024];
};

struct VkMemoryHeap {
    uint64_t size;
    uint32_t flags;
};

struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    uint32_t memoryTypes[32][2];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[kMaxHeaps];
};
static_assert(sizeof(VkPhysicalDeviceMemoryProperties) == 520, "must match vulkan_core.h");

struct VkPhysicalDeviceMemoryProperties2 {
    int32_t sType;
    void* pNext;
    VkPhysicalDeviceMemoryProperties memoryProperties;
};

struct VkPhysicalDeviceMemoryBudgetPropertiesEXT {
    int32_t sType;
    void* pNext;
    uint64_t heapBudget[kMaxHeaps];
    uint64_t heapUsage[kMaxHeaps];
};

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

using VoidFunction = void(LEMON_VKAPI*)();
using GetInstanceProcAddr = VoidFunction(LEMON_VKAPI*)(VkInstance, const char*);
using EnumerateInstanceVersion = VkResult(LEMON_VKAPI*)(uint32_t*);
using CreateInstance = VkResult(LEMON_VKAPI*)(const VkInstanceCreateInfo*, const void*, VkInstance*);
using DestroyInstance = void(LEMON_VKAPI*)(VkInstance, const void*);
using EnumeratePhysicalDevices = VkResult(LEMON_VKAPI*)(VkInstance, uint32_t*, VkPhysicalDevice*);
using GetProperties = void(LEMON_VKAPI*)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
using GetMemoryProperties2 = void(LEMON_VKAPI*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2*);
using EnumerateDeviceExtensions = VkResult(LEMON_VKAPI*)(VkPhysicalDevice, const char*, uint32_t*,
                                                        VkExtensionProperties*);

// The loader stays loaded; vkDestroyInstance already unloads the drivers.
GetInstanceProcAddr load_vulkan() {
    static const GetInstanceProcAddr entry = [] {
#ifdef _WIN32
        const HMODULE library = LoadLibraryExA("vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return library ? reinterpret_cast<GetInstanceProcAddr>(reinterpret_cast<void*>(
                             GetProcAddress(library, "vkGetInstanceProcAddr")))
                       : nullptr;
#else
        void* library = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        return library ? reinterpret_cast<GetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr"))
                       : nullptr;
#endif
    }();
    return entry;
}

}  // namespace

std::vector<VulkanDevice> query_vulkan_devices() {
    const GetInstanceProcAddr get_proc = load_vulkan();
    if (!get_proc) return {};

    const auto instance_version = reinterpret_cast<EnumerateInstanceVersion>(
        get_proc(nullptr, "vkEnumerateInstanceVersion"));
    const auto create_instance =
        reinterpret_cast<CreateInstance>(get_proc(nullptr, "vkCreateInstance"));
    // ggml-vulkan needs 1.2 as well. The loader's device order can depend on the
    // requested version, so request the same one ggml-vulkan does.
    uint32_t api_version = 0;
    if (!instance_version || !create_instance || instance_version(&api_version) != 0 ||
        api_version < kApiVersion11) return {};

    const VkApplicationInfo app{kTypeApplicationInfo, nullptr, "lemonade", 1, nullptr, 0, api_version};
    const VkInstanceCreateInfo info{kTypeInstanceCreateInfo, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VkInstance instance = nullptr;
    if (create_instance(&info, nullptr, &instance) != 0 || !instance) return {};

    const auto destroy = reinterpret_cast<DestroyInstance>(get_proc(instance, "vkDestroyInstance"));
    const auto enumerate = reinterpret_cast<EnumeratePhysicalDevices>(
        get_proc(instance, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<GetProperties>(
        get_proc(instance, "vkGetPhysicalDeviceProperties"));
    const auto memory = reinterpret_cast<GetMemoryProperties2>(
        get_proc(instance, "vkGetPhysicalDeviceMemoryProperties2"));
    const auto extensions = reinterpret_cast<EnumerateDeviceExtensions>(
        get_proc(instance, "vkEnumerateDeviceExtensionProperties"));

    std::vector<VulkanDevice> devices;
    uint32_t count = 0;
    std::vector<VkPhysicalDevice> handles;
    if (enumerate && properties && memory && extensions &&
        enumerate(instance, &count, nullptr) >= 0 && count > 0) {
        handles.resize(count);
        if (enumerate(instance, &count, handles.data()) < 0) count = 0;
        handles.resize(count);
    }

    for (const VkPhysicalDevice handle : handles) {
        VkPhysicalDeviceProperties props{};
        properties(handle, &props);
        VulkanDevice device;
        device.vendor_id = props.vendorID;
        device.discrete = props.deviceType == kDeviceTypeDiscrete;
        device.integrated = props.deviceType == kDeviceTypeIntegrated;
        props.deviceName[sizeof(props.deviceName) - 1] = '\0';
        device.name = props.deviceName;

        uint32_t extension_count = 0;
        std::vector<VkExtensionProperties> available;
        if (extensions(handle, nullptr, &extension_count, nullptr) >= 0 && extension_count > 0) {
            available.resize(extension_count);
            if (extensions(handle, nullptr, &extension_count, available.data()) < 0) extension_count = 0;
            available.resize(extension_count);
        }
        const bool has_budget = std::any_of(available.begin(), available.end(), [](const auto& ext) {
            return std::strncmp(ext.extensionName, "VK_EXT_memory_budget", sizeof(ext.extensionName)) == 0;
        });

        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = kTypeMemoryBudgetProperties;
        VkPhysicalDeviceMemoryProperties2 heaps{};
        heaps.sType = kTypeMemoryProperties2;
        heaps.pNext = has_budget ? &budget : nullptr;
        memory(handle, &heaps);

        constexpr double kGib = 1024.0 * 1024.0 * 1024.0;
        double free_bytes = 0.0;
        const uint32_t heap_count = (std::min)(heaps.memoryProperties.memoryHeapCount, kMaxHeaps);
        for (uint32_t i = 0; i < heap_count; ++i) {
            const VkMemoryHeap& heap = heaps.memoryProperties.memoryHeaps[i];
            if (!(heap.flags & kHeapDeviceLocal)) continue;
            device.vram_gb += static_cast<double>(heap.size) / kGib;
            // Drivers can report a budget above the heap size.
            const uint64_t usable = (std::min)(budget.heapBudget[i], heap.size);
            if (usable > budget.heapUsage[i])
                free_bytes += static_cast<double>(usable - budget.heapUsage[i]);
        }
        if (has_budget) device.vram_free_gb = free_bytes / kGib;
        devices.push_back(std::move(device));
    }

    if (destroy) destroy(instance, nullptr);
    return devices;
}

#else

std::vector<VulkanDevice> query_vulkan_devices() { return {}; }

#endif

std::vector<VulkanDevice> query_intel_dgpu_host_vulkan_devices() {
    const json info = SystemInfoCache::get_system_info_with_cache();
    const json devices = info.value("devices", json::object());
    const json intel = devices.value("intel_gpu", json::array());
    if (!intel.is_array() || intel.empty()) return {};

    auto found = query_vulkan_devices();
    if (std::none_of(found.begin(), found.end(), vulkan_devices_detail::is_intel_dgpu)) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true)) {
            LOG(WARNING, "SystemInfo")
                << "An Intel dGPU is installed, but no Vulkan driver lists it, so Vulkan backends "
                   "run on another GPU or the CPU. Install the Intel Vulkan driver"
#ifdef __linux__
                   " (mesa-vulkan-drivers on Ubuntu) and give this account access to "
                   "/dev/dri/renderD* (render group)"
#endif
                   ", then restart Lemonade." << std::endl;
        }
    }
    return found;
}

}  // namespace lemon
