#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <lemon/system_metrics_platform.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

namespace lemon {

struct NvidiaNvmlDevice {
    int index = -1;
    std::string uuid;
    std::string pci_bus_id;
    std::string name;
    std::string compute_cap;
    std::string driver_version;
    double gpu_percent = -1.0;
    double vram_total_gb = -1.0;
    double vram_used_gb = -1.0;
};

namespace nvidia_metrics_detail {

// Keep the minimal NVML ABI local so telemetry does not add a build-time
// CUDA/NVML dependency.
using nvmlReturn_t = int;
using nvmlDevice_t = struct nvmlDevice_st*;
constexpr nvmlReturn_t NVML_SUCCESS = 0;
constexpr unsigned int NVML_DEVICE_NAME_BUFFER_SIZE = 96;
constexpr unsigned int NVML_DEVICE_UUID_BUFFER_SIZE = 96;
constexpr unsigned int NVML_DRIVER_VERSION_BUFFER_SIZE = 96;

struct nvmlUtilization_t {
    unsigned int gpu;
    unsigned int memory;
};

// ABI of nvmlDeviceGetPciInfo_v3.
struct nvmlPciInfo_t {
    char busIdLegacy[16];
    unsigned int domain;
    unsigned int bus;
    unsigned int device;
    unsigned int pciDeviceId;
    unsigned int pciSubSystemId;
    char busId[32];
};

struct nvmlMemory_t {
    unsigned long long total;
    unsigned long long free;
    unsigned long long used;
};

class NvmlLibrary {
public:
    NvmlLibrary() {
        load();
    }

    ~NvmlLibrary() {
        close_library();
    }

    NvmlLibrary(const NvmlLibrary&) = delete;
    NvmlLibrary& operator=(const NvmlLibrary&) = delete;

    std::vector<NvidiaNvmlDevice> query_devices(
        bool include_utilization = true, bool* runtime_ok = nullptr) const {
        std::vector<NvidiaNvmlDevice> devices;
        if (runtime_ok) {
            *runtime_ok = false;
        }
        if (!ready_ || init_() != NVML_SUCCESS) {
            return devices;
        }

        // Each query owns one balanced NVML init reference. The shared object
        // only caches dlopen/dlsym state, so process shutdown never has to race
        // a process-lifetime nvmlShutdown against an in-flight request.
        struct ShutdownGuard {
            ShutdownFn shutdown;
            ~ShutdownGuard() {
                if (shutdown) {
                    shutdown();
                }
            }
        } shutdown_guard{shutdown_};

        unsigned int count = 0;
        if (get_count_(&count) != NVML_SUCCESS) {
            return devices;
        }
        if (runtime_ok) {
            *runtime_ok = true;
        }

        char driver_buffer[NVML_DRIVER_VERSION_BUFFER_SIZE] = {};
        std::string driver_version;
        if (get_driver_ &&
            get_driver_(driver_buffer, sizeof(driver_buffer)) == NVML_SUCCESS) {
            driver_version = driver_buffer;
        }

        devices.reserve(count);
        for (unsigned int index = 0; index < count; ++index) {
            nvmlDevice_t device = nullptr;
            if (get_handle_(index, &device) != NVML_SUCCESS || !device) {
                continue;
            }

            char name_buffer[NVML_DEVICE_NAME_BUFFER_SIZE] = {};
            if (get_name_(device, name_buffer, sizeof(name_buffer)) != NVML_SUCCESS ||
                name_buffer[0] == '\0') {
                continue;
            }

            NvidiaNvmlDevice info;
            info.index = static_cast<int>(index);
            info.name = name_buffer;
            info.driver_version = driver_version;

            if (get_uuid_) {
                char uuid_buffer[NVML_DEVICE_UUID_BUFFER_SIZE] = {};
                if (get_uuid_(device, uuid_buffer, sizeof(uuid_buffer)) == NVML_SUCCESS) {
                    info.uuid = uuid_buffer;
                }
            }

            if (!include_utilization && get_pci_info_) {
                nvmlPciInfo_t pci{};
                if (get_pci_info_(device, &pci) == NVML_SUCCESS) {
                    info.pci_bus_id = std::string(pci.busId,
                        std::find(std::begin(pci.busId), std::end(pci.busId), '\0'));
                }
            }

            if (get_compute_cap_) {
                int major = 0;
                int minor = 0;
                if (get_compute_cap_(device, &major, &minor) == NVML_SUCCESS) {
                    info.compute_cap = std::to_string(major) + "." + std::to_string(minor);
                }
            }

            if (include_utilization && get_utilization_) {
                nvmlUtilization_t utilization{};
                if (get_utilization_(device, &utilization) == NVML_SUCCESS) {
                    info.gpu_percent = static_cast<double>(utilization.gpu);
                }
            }

            if (get_memory_) {
                nvmlMemory_t memory{};
                if (get_memory_(device, &memory) == NVML_SUCCESS) {
                    info.vram_total_gb =
                        static_cast<double>(memory.total) / BYTES_PER_GIB;
                    info.vram_used_gb =
                        static_cast<double>(memory.used) / BYTES_PER_GIB;
                }
            }

            devices.push_back(info);
        }

        return devices;
    }

    bool ready() const {
        return ready_;
    }

private:
    using InitFn = nvmlReturn_t (*)();
    using ShutdownFn = nvmlReturn_t (*)();
    using GetCountFn = nvmlReturn_t (*)(unsigned int*);
    using GetHandleFn = nvmlReturn_t (*)(unsigned int, nvmlDevice_t*);
    using GetNameFn = nvmlReturn_t (*)(nvmlDevice_t, char*, unsigned int);
    using GetUuidFn = nvmlReturn_t (*)(nvmlDevice_t, char*, unsigned int);
    using GetPciInfoFn = nvmlReturn_t (*)(nvmlDevice_t, nvmlPciInfo_t*);
    using GetComputeCapFn = nvmlReturn_t (*)(nvmlDevice_t, int*, int*);
    using GetDriverFn = nvmlReturn_t (*)(char*, unsigned int);
    using GetUtilizationFn = nvmlReturn_t (*)(nvmlDevice_t, nvmlUtilization_t*);
    using GetMemoryFn = nvmlReturn_t (*)(nvmlDevice_t, nvmlMemory_t*);

#ifdef _WIN32
    using LibraryHandle = HMODULE;
    using RawSymbol = FARPROC;
#else
    using LibraryHandle = void*;
    using RawSymbol = void*;
#endif

    LibraryHandle library_ = nullptr;
    InitFn init_ = nullptr;
    ShutdownFn shutdown_ = nullptr;
    GetCountFn get_count_ = nullptr;
    GetHandleFn get_handle_ = nullptr;
    GetNameFn get_name_ = nullptr;
    GetUuidFn get_uuid_ = nullptr;
    GetPciInfoFn get_pci_info_ = nullptr;
    GetComputeCapFn get_compute_cap_ = nullptr;
    GetDriverFn get_driver_ = nullptr;
    GetUtilizationFn get_utilization_ = nullptr;
    GetMemoryFn get_memory_ = nullptr;
    bool ready_ = false;

#ifdef _WIN32
    static LibraryHandle open_library() {
        char system_dir[MAX_PATH] = {};
        const UINT system_dir_length = GetSystemDirectoryA(system_dir, MAX_PATH);
        if (system_dir_length > 0 && system_dir_length < MAX_PATH) {
            const std::string path = std::string(system_dir) + "\\nvml.dll";
            if (HMODULE library = LoadLibraryExA(
                    path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                return library;
            }
        }

        for (const char* env_name : {"ProgramW6432", "ProgramFiles"}) {
            char program_files[MAX_PATH] = {};
            const DWORD length = GetEnvironmentVariableA(
                env_name, program_files, static_cast<DWORD>(sizeof(program_files)));
            if (length == 0 || length >= sizeof(program_files)) {
                continue;
            }

            const std::string path = std::string(program_files)
                + "\\NVIDIA Corporation\\NVSMI\\nvml.dll";
            if (HMODULE library = LoadLibraryExA(
                    path.c_str(), nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                return library;
            }
        }
        return nullptr;
    }

    RawSymbol symbol(const char* name) const {
        return library_ ? GetProcAddress(library_, name) : nullptr;
    }

    void close_library() {
        if (library_) {
            FreeLibrary(library_);
            library_ = nullptr;
        }
    }
#elif defined(__linux__)
    static LibraryHandle open_library() {
        const char* candidates[] = {
            "libnvidia-ml.so.1",
            "/var/lib/snapd/lib/gl/libnvidia-ml.so.1",
#if defined(__x86_64__)
            "/usr/lib/x86_64-linux-gnu/libnvidia-ml.so.1",
            "/lib/x86_64-linux-gnu/libnvidia-ml.so.1",
#elif defined(__aarch64__)
            "/usr/lib/aarch64-linux-gnu/libnvidia-ml.so.1",
            "/lib/aarch64-linux-gnu/libnvidia-ml.so.1",
#endif
            "/usr/lib64/libnvidia-ml.so.1",
            "/lib64/libnvidia-ml.so.1",
        };
        for (const char* candidate : candidates) {
            if (void* library = dlopen(candidate, RTLD_NOW | RTLD_LOCAL)) {
                return library;
            }
        }
        return nullptr;
    }

    RawSymbol symbol(const char* name) const {
        return library_ ? dlsym(library_, name) : nullptr;
    }

    void close_library() {
        if (library_) {
            dlclose(library_);
            library_ = nullptr;
        }
    }
#else
    static LibraryHandle open_library() {
        return nullptr;
    }

    RawSymbol symbol(const char*) const {
        return nullptr;
    }

    void close_library() {
        library_ = nullptr;
    }
#endif

    template <typename T>
    T load_symbol(const char* name) const {
        return reinterpret_cast<T>(symbol(name));
    }

    template <typename T>
    T load_symbol_with_fallback(const char* preferred, const char* fallback) const {
        T result = load_symbol<T>(preferred);
        return result ? result : load_symbol<T>(fallback);
    }

    void load() {
        library_ = open_library();
        if (!library_) {
            return;
        }

        init_ = load_symbol_with_fallback<InitFn>("nvmlInit_v2", "nvmlInit");
        shutdown_ = load_symbol<ShutdownFn>("nvmlShutdown");
        get_count_ = load_symbol_with_fallback<GetCountFn>(
            "nvmlDeviceGetCount_v2", "nvmlDeviceGetCount");
        get_handle_ = load_symbol_with_fallback<GetHandleFn>(
            "nvmlDeviceGetHandleByIndex_v2", "nvmlDeviceGetHandleByIndex");
        get_name_ = load_symbol<GetNameFn>("nvmlDeviceGetName");
        get_uuid_ = load_symbol<GetUuidFn>("nvmlDeviceGetUUID");
        get_pci_info_ = load_symbol<GetPciInfoFn>("nvmlDeviceGetPciInfo_v3");
        get_compute_cap_ = load_symbol<GetComputeCapFn>("nvmlDeviceGetCudaComputeCapability");
        get_driver_ = load_symbol<GetDriverFn>("nvmlSystemGetDriverVersion");
        get_utilization_ = load_symbol<GetUtilizationFn>("nvmlDeviceGetUtilizationRates");
        get_memory_ = load_symbol<GetMemoryFn>("nvmlDeviceGetMemoryInfo");

        ready_ = init_ && shutdown_ && get_count_ && get_handle_ && get_name_;
    }
};

struct NvmlLibraryCache {
    std::mutex mutex;
    std::shared_ptr<NvmlLibrary> library;
    std::chrono::steady_clock::time_point retry_after{};
};

inline NvmlLibraryCache& nvml_library_cache() {
    // Avoid static destruction of the cached driver handle. The OS reclaims it
    // at process exit; runtime failures explicitly invalidate it while running.
    static auto* cache = new NvmlLibraryCache();
    return *cache;
}

inline std::shared_ptr<NvmlLibrary> acquire_nvml_library() {
    auto& cache = nvml_library_cache();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(cache.mutex);

    if (cache.library) {
        return cache.library;
    }
    if (now < cache.retry_after) {
        return {};
    }

    auto library = std::make_shared<NvmlLibrary>();
    if (!library->ready()) {
        cache.retry_after = now + std::chrono::seconds(30);
        return {};
    }

    cache.library = library;
    cache.retry_after = {};
    return library;
}

inline void invalidate_nvml_library(
    const std::shared_ptr<NvmlLibrary>& library) {
    auto& cache = nvml_library_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (cache.library == library) {
        cache.library.reset();
        cache.retry_after =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
    }
}

} // namespace nvidia_metrics_detail

inline std::vector<NvidiaNvmlDevice> query_nvidia_nvml_devices(
    bool include_utilization = true) {
    auto library = nvidia_metrics_detail::acquire_nvml_library();
    if (!library) {
        return {};
    }

    bool runtime_ok = false;
    auto devices = library->query_devices(include_utilization, &runtime_ok);
    if (!runtime_ok) {
        nvidia_metrics_detail::invalidate_nvml_library(library);
    }
    return devices;
}

inline GpuDeviceMetrics nvidia_device_metrics(const NvidiaNvmlDevice& device) {
    GpuDeviceMetrics result;
    if (device.name.empty()) return result;
    result.id = !device.uuid.empty()
        ? "nvidia:" + device.uuid
        : "nvidia:index:" + std::to_string(device.index);
    result.name = device.name;
    result.vendor = "nvidia";
    // NVML memory totals do not establish dedicated vs. unified memory.
    result.memory_type = "unknown";
    result.gpu_percent = device.gpu_percent;
    result.memory_total_gb = device.vram_total_gb;
    result.memory_used_gb = device.vram_used_gb;
    return result;
}

inline std::vector<GpuDeviceMetrics> query_nvidia_gpu_metrics() {
    std::vector<GpuDeviceMetrics> result;
    for (const auto& device : query_nvidia_nvml_devices()) {
        auto metrics = nvidia_device_metrics(device);
        if (!metrics.id.empty()) result.push_back(std::move(metrics));
    }
    return result;
}

} // namespace lemon
