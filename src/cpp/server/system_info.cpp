#include "lemon/system_info.h"
#include "system_info_utils.h"
#include "platform/amd_gpu_type.h"
#include "platform/nvidia_metrics.h"
#include "lemon/runtime_config.h"
#include "lemon/version.h"
#include "lemon/backend_manager.h"
#include "lemon/backend_version_policy.h"
#include "lemon/utils/container_manager.h"
#include "lemon/utils/path_utils.h"
#include "lemon/utils/version_utils.h"
#include "lemon/utils/json_utils.h"
#include "lemon/utils/process_manager.h"
#include "lemon/backends/backend_ops.h"
#include "lemon/backends/backend_utils.h"
#include "lemon/backends/backend_descriptor_registry.h"
#include "lemon/backends/backend_registry.h"
#include "lemon/recipe_backend_def.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <regex>
#include <lemon/utils/aixlog.hpp>
#include <algorithm>
#include <cctype>
#include <set>
#include <map>
#include <mutex>
#include <optional>
#include <vector>
#include <cmath>

#ifdef _WIN32
#include <windows.h>
#include <comdef.h>
#include <Wbemidl.h>
#include <intrin.h>
#include "platform/windows_adapter_metrics.h"
#include "utils/wmi_helper.h"
#include <dxgi1_4.h>
#include <wrl/client.h>
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "dxgi.lib")
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <libdrm/amdgpu.h>
#include <libdrm/amdgpu_drm.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "lemon/amdxdna_accel.h"
#endif

#ifndef _WIN32
#include <sys/wait.h>
#endif

#ifdef HAVE_SYSTEMD
#include <systemd/sd-login.h>
#endif

namespace lemon {

namespace fs = std::filesystem;
using namespace lemon::utils;
using namespace lemon::backends;

// AMD discrete GPU keywords
const std::vector<std::string> AMD_DISCRETE_GPU_KEYWORDS = {
    "rx ", "xt", "pro w", "pro v", "radeon pro", "firepro", "fury"
};

// NVIDIA discrete GPU keywords
const std::vector<std::string> NVIDIA_DISCRETE_GPU_KEYWORDS = {
    "geforce", "rtx", "gtx", "quadro", "tesla", "titan",
    "a100", "a40", "a30", "a10", "a6000", "a5000", "a4000", "a2000"
};

// CUDA Compute Capability targets that the lemonade-sdk/llama.cpp release pipeline
// publishes binaries for. Kept behind the shared helper so production and the
// unit test use the same source of truth.
const std::set<std::string>& CUDA_SUPPORTED_ARCHS =
    system_info_detail::cuda_supported_archs();

#ifdef __linux__
namespace {

// Minimal HSA ABI surface for runtime dlopen probing.
// Keep values aligned with ROCm headers so this works even when headers are
// not present at build time (for example inside release Docker builds).
using hsa_status_t = int32_t;
using hsa_agent_info_t = int32_t;
using hsa_amd_memory_pool_info_t = int32_t;
using hsa_amd_memory_pool_location_t = int32_t;
using hsa_device_type_t = int32_t;
using hsa_amd_segment_t = int32_t;

struct hsa_agent_t {
    uint64_t handle;
};

struct hsa_amd_memory_pool_t {
    uint64_t handle;
};

constexpr hsa_status_t HSA_STATUS_SUCCESS = 0x0;
constexpr hsa_status_t HSA_STATUS_ERROR_INVALID_ARGUMENT = 0x1001;

constexpr hsa_agent_info_t HSA_AGENT_INFO_NAME = 0;
constexpr hsa_agent_info_t HSA_AGENT_INFO_VENDOR_NAME = 1;
constexpr hsa_agent_info_t HSA_AGENT_INFO_DEVICE = 17;
constexpr hsa_agent_info_t HSA_AMD_AGENT_INFO_BDFID = 0xA006;
constexpr hsa_agent_info_t HSA_AMD_AGENT_INFO_PRODUCT_NAME = 0xA009;
constexpr hsa_agent_info_t HSA_AMD_AGENT_INFO_DOMAIN = 0xA00F;
constexpr hsa_agent_info_t HSA_AMD_AGENT_INFO_UUID = 0xA011;
constexpr hsa_agent_info_t HSA_AMD_AGENT_INFO_MEMORY_PROPERTIES = 0xA114;

constexpr hsa_device_type_t HSA_DEVICE_TYPE_CPU = 0;
constexpr hsa_device_type_t HSA_DEVICE_TYPE_GPU = 1;

constexpr hsa_amd_segment_t HSA_AMD_SEGMENT_GLOBAL = 0;
constexpr hsa_amd_memory_pool_info_t HSA_AMD_MEMORY_POOL_INFO_SEGMENT = 0;
constexpr hsa_amd_memory_pool_info_t HSA_AMD_MEMORY_POOL_INFO_GLOBAL_FLAGS = 1;
constexpr hsa_amd_memory_pool_info_t HSA_AMD_MEMORY_POOL_INFO_SIZE = 2;
constexpr hsa_amd_memory_pool_info_t HSA_AMD_MEMORY_POOL_INFO_LOCATION = 17;

constexpr hsa_amd_memory_pool_location_t HSA_AMD_MEMORY_POOL_LOCATION_CPU = 0;
constexpr hsa_amd_memory_pool_location_t HSA_AMD_MEMORY_POOL_LOCATION_GPU = 1;

constexpr uint32_t HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_KERNARG_INIT = 1;
constexpr uint8_t HSA_AMD_MEMORY_PROPERTY_AGENT_IS_APU = (1u << 0);

using HsaAgentCallback = hsa_status_t (*)(hsa_agent_t, void*);
using HsaMemoryPoolCallback = hsa_status_t (*)(hsa_amd_memory_pool_t, void*);

struct RocmAgentInfo {
    std::string display_name;
    std::string arch_name;
    bool is_integrated = false;
    double vram_gb = 0.0;
    int hip_index = -1;
    std::string uuid;
    std::string pci_bus_id;
};

struct HsaRuntimeApi {
    void* handle = nullptr;
    hsa_status_t (*init)() = nullptr;
    hsa_status_t (*shut_down)() = nullptr;
    hsa_status_t (*iterate_agents)(HsaAgentCallback, void*) = nullptr;
    hsa_status_t (*agent_get_info)(hsa_agent_t, hsa_agent_info_t, void*) = nullptr;
    hsa_status_t (*amd_agent_iterate_memory_pools)(hsa_agent_t, HsaMemoryPoolCallback, void*) = nullptr;
    hsa_status_t (*amd_memory_pool_get_info)(hsa_amd_memory_pool_t, hsa_amd_memory_pool_info_t, void*) = nullptr;
};

bool query_amdgpu_is_apu(const fs::path& card_path) {
    return gpu_metrics_detail::is_amd_apu(card_path);
}

std::string trim_copy(const std::string& value) {
    const auto start = value.find_first_not_of(" \t\n\r");
    if (start == std::string::npos) {
        return "";
    }

    const auto end = value.find_last_not_of(" \t\n\r");
    return value.substr(start, end - start + 1);
}

std::string to_lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), ::tolower);
    return value;
}

std::string query_amdgpu_marketing_name(const std::string& drm_render_minor) {
    const fs::path node = fs::path("/dev/dri") / ("renderD" + drm_render_minor);
    const int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return "";
    }

    uint32_t major_version = 0;
    uint32_t minor_version = 0;
    amdgpu_device_handle device = nullptr;
    const int init_result = amdgpu_device_initialize(
        fd, &major_version, &minor_version, &device);
    if (init_result != 0 || device == nullptr) {
        close(fd);
        return "";
    }

    const char* marketing_name = amdgpu_get_marketing_name(device);
    const std::string name = marketing_name ? trim_copy(marketing_name) : "";
    amdgpu_device_deinitialize(device);
    close(fd);

    return name;
}

bool is_dxg_rocm_environment() {
    return fs::exists("/dev/dxg");
}

double round_gb(double value_gb) {
    return std::round(value_gb * 10.0) / 10.0;
}

template <typename T>
bool load_hsa_symbol(void* handle, const char* symbol_name, T& symbol) {
    dlerror();
    void* raw_symbol = dlsym(handle, symbol_name);
    const char* error = dlerror();
    if (error != nullptr || raw_symbol == nullptr) {
        symbol = nullptr;
        return false;
    }

    symbol = reinterpret_cast<T>(raw_symbol);
    return true;
}

bool load_hsa_runtime(HsaRuntimeApi& api) {
    static const std::vector<std::string> HSA_RUNTIME_CANDIDATES = {
        "libhsa-runtime64.so.1",
        "libhsa-runtime64.so",
        "/opt/rocm/lib/libhsa-runtime64.so.1",
        "/opt/rocm/lib/libhsa-runtime64.so"
    };

    for (const auto& candidate : HSA_RUNTIME_CANDIDATES) {
        api.handle = dlopen(candidate.c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (!api.handle) {
            continue;
        }

        if (load_hsa_symbol(api.handle, "hsa_init", api.init) &&
            load_hsa_symbol(api.handle, "hsa_shut_down", api.shut_down) &&
            load_hsa_symbol(api.handle, "hsa_iterate_agents", api.iterate_agents) &&
            load_hsa_symbol(api.handle, "hsa_agent_get_info", api.agent_get_info) &&
            load_hsa_symbol(api.handle, "hsa_amd_agent_iterate_memory_pools", api.amd_agent_iterate_memory_pools) &&
            load_hsa_symbol(api.handle, "hsa_amd_memory_pool_get_info", api.amd_memory_pool_get_info)) {
            return true;
        }

        dlclose(api.handle);
        api = HsaRuntimeApi{};
    }

    return false;
}

void unload_hsa_runtime(HsaRuntimeApi& api) {
    if (api.handle != nullptr) {
        dlclose(api.handle);
        api = HsaRuntimeApi{};
    }
}

struct HsaPoolQueryContext {
    HsaRuntimeApi* api = nullptr;
    double largest_global_pool_gb = 0.0;
};

hsa_status_t collect_hsa_memory_pool_info(hsa_amd_memory_pool_t pool, void* data) {
    auto* context = static_cast<HsaPoolQueryContext*>(data);
    if (!context || !context->api) {
        return HSA_STATUS_ERROR_INVALID_ARGUMENT;
    }

    hsa_amd_segment_t segment = HSA_AMD_SEGMENT_GLOBAL;
    if (context->api->amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_SEGMENT, &segment) != HSA_STATUS_SUCCESS) {
        return HSA_STATUS_SUCCESS;
    }

    if (segment != HSA_AMD_SEGMENT_GLOBAL) {
        return HSA_STATUS_SUCCESS;
    }

    hsa_amd_memory_pool_location_t location = HSA_AMD_MEMORY_POOL_LOCATION_CPU;
    if (context->api->amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_LOCATION, &location) != HSA_STATUS_SUCCESS) {
        return HSA_STATUS_SUCCESS;
    }

    if (location != HSA_AMD_MEMORY_POOL_LOCATION_GPU) {
        return HSA_STATUS_SUCCESS;
    }

    uint32_t global_flags = 0;
    if (context->api->amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_GLOBAL_FLAGS, &global_flags) != HSA_STATUS_SUCCESS) {
        return HSA_STATUS_SUCCESS;
    }

    if ((global_flags & HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_KERNARG_INIT) != 0) {
        return HSA_STATUS_SUCCESS;
    }

    size_t pool_size = 0;
    if (context->api->amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_SIZE, &pool_size) != HSA_STATUS_SUCCESS) {
        return HSA_STATUS_SUCCESS;
    }

    const double pool_gb = round_gb(static_cast<double>(pool_size) / (1024.0 * 1024.0 * 1024.0));
    context->largest_global_pool_gb = std::max(context->largest_global_pool_gb, pool_gb);
    return HSA_STATUS_SUCCESS;
}

struct HsaAgentQueryContext {
    HsaRuntimeApi* api = nullptr;
    std::vector<RocmAgentInfo>* agents = nullptr;
    std::set<std::string>* seen_agents = nullptr;
    int next_gpu_index = 0;
};

hsa_status_t collect_hsa_agent_info(hsa_agent_t agent, void* data) {
    auto* context = static_cast<HsaAgentQueryContext*>(data);
    if (!context || !context->api || !context->agents || !context->seen_agents) {
        return HSA_STATUS_ERROR_INVALID_ARGUMENT;
    }

    hsa_device_type_t device_type = HSA_DEVICE_TYPE_CPU;
    if (context->api->agent_get_info(agent, HSA_AGENT_INFO_DEVICE, &device_type) != HSA_STATUS_SUCCESS ||
        device_type != HSA_DEVICE_TYPE_GPU) {
        return HSA_STATUS_SUCCESS;
    }
    const int hip_index = context->next_gpu_index++;

    char arch_name[64] = {0};
    char marketing_name[64] = {0};
    char vendor_name[64] = {0};

    if (context->api->agent_get_info(agent, HSA_AGENT_INFO_NAME, arch_name) != HSA_STATUS_SUCCESS ||
        context->api->agent_get_info(agent, HSA_AGENT_INFO_VENDOR_NAME, vendor_name) != HSA_STATUS_SUCCESS) {
        return HSA_STATUS_SUCCESS;
    }

    // Product name availability varies across ROCm/WSL runtime builds.
    // Treat it as optional and fall back to the arch name when unavailable.
    if (context->api->agent_get_info(agent, static_cast<hsa_agent_info_t>(HSA_AMD_AGENT_INFO_PRODUCT_NAME), marketing_name) != HSA_STATUS_SUCCESS) {
        marketing_name[0] = '\0';
    }

    const std::string vendor = to_lower_copy(trim_copy(vendor_name));
    const std::string arch = trim_copy(arch_name);
    const std::string marketing = trim_copy(marketing_name);
    if (vendor.find("amd") == std::string::npos || to_lower_copy(arch).find("gfx") != 0) {
        return HSA_STATUS_SUCCESS;
    }

    HsaPoolQueryContext pool_context;
    pool_context.api = context->api;
    context->api->amd_agent_iterate_memory_pools(agent, collect_hsa_memory_pool_info, &pool_context);

    RocmAgentInfo rocm_agent;
    rocm_agent.arch_name = arch;
    rocm_agent.display_name = system_info_detail::gpu_display_name(marketing, arch);

        uint8_t memory_properties[8] = {0};
    if (context->api->agent_get_info(
            agent,
            HSA_AMD_AGENT_INFO_MEMORY_PROPERTIES,
            memory_properties) == HSA_STATUS_SUCCESS) {
        rocm_agent.is_integrated =
            (memory_properties[0] & HSA_AMD_MEMORY_PROPERTY_AGENT_IS_APU) != 0;
    }
    rocm_agent.vram_gb = pool_context.largest_global_pool_gb;
    rocm_agent.hip_index = hip_index;

    char uuid[32] = {0};
    if (context->api->agent_get_info(agent, HSA_AMD_AGENT_INFO_UUID, uuid) == HSA_STATUS_SUCCESS &&
        std::string(uuid) != "GPU-XX") {
        rocm_agent.uuid = trim_copy(uuid);
    }
    uint32_t bdfid = 0;
    uint32_t domain = 0;
    if (context->api->agent_get_info(agent, HSA_AMD_AGENT_INFO_BDFID, &bdfid) == HSA_STATUS_SUCCESS) {
        context->api->agent_get_info(agent, HSA_AMD_AGENT_INFO_DOMAIN, &domain);
        // BDFID uses the KFD location_id packing: bus << 8 | device << 3 | function.
        rocm_agent.pci_bus_id = system_info_detail::pci_bus_id(
            domain, bdfid >> 8, (bdfid >> 3) & 0x1f, bdfid & 0x7);
    }

    // Include the HSA agent handle so two identical GPUs are kept as distinct devices.
    const std::string dedupe_key = rocm_agent.display_name + "|" + rocm_agent.arch_name + "|" + std::to_string(agent.handle);
    if (context->seen_agents->insert(dedupe_key).second) {
        context->agents->push_back(rocm_agent);
    }

    return HSA_STATUS_SUCCESS;
}

std::vector<RocmAgentInfo> query_rocm_agents_via_hsa_runtime() {
    std::vector<RocmAgentInfo> agents;

    if (!is_dxg_rocm_environment()) {
        return agents;
    }

    HsaRuntimeApi api;
    if (!load_hsa_runtime(api)) {
        return agents;
    }

    if (api.init() != HSA_STATUS_SUCCESS) {
        unload_hsa_runtime(api);
        return agents;
    }

    std::set<std::string> seen_agents;
    HsaAgentQueryContext context;
    context.api = &api;
    context.agents = &agents;
    context.seen_agents = &seen_agents;

    api.iterate_agents(collect_hsa_agent_info, &context);
    api.shut_down();
    unload_hsa_runtime(api);
    return agents;
}

std::vector<RocmAgentInfo> query_rocm_agents() {
    return query_rocm_agents_via_hsa_runtime();
}

std::vector<GPUInfo> query_dxg_amd_gpus(const std::string& gpu_type) {
    std::vector<GPUInfo> gpus;
    for (const auto& agent : query_rocm_agents()) {
        if ((gpu_type == "integrated" && !agent.is_integrated) ||
            (gpu_type == "discrete" && agent.is_integrated)) {
            continue;
        }

        GPUInfo gpu;
        gpu.name = agent.display_name;
        gpu.available = true;
        gpu.vram_gb = agent.vram_gb;
        gpu.hip_index = agent.hip_index;
        gpu.uuid = agent.uuid;
        gpu.pci_bus_id = agent.pci_bus_id;
        gpus.push_back(gpu);
    }

    return gpus;
}

}  // namespace
#endif

// ============================================================================
// Recipe/Backend definition table - single source of truth for support matrix
// ============================================================================

// RecipeBackendDef and DeviceConstraints are declared in lemon/recipe_backend_def.h
// so backend descriptors can carry their own support rows.

// Recipe definitions table - single source of truth for all recipe/backend support
// Format: {recipe, backend, {supported_os}, {{device_type, {allowed_families}}}}
//
// IMPORTANT: Backend order matters! For recipes with multiple backends (e.g., llamacpp),
// the order in this table defines the preference order. First listed = most preferred.
// Example: metal is listed before vulkan on macOS, vulkan before cpu elsewhere.
//
// Empty family set {} means "all families of that device type"
// The recipe/backend support matrix is assembled from every backend descriptor's
// `support` rows. Concatenated in registry order; within a recipe, row order is
// the backend preference order.
static const std::vector<RecipeBackendDef>& recipe_defs() {
    static const std::vector<RecipeBackendDef> defs = [] {
        std::vector<RecipeBackendDef> v;
        for (const auto* desc : lemon::backends::all_descriptors()) {
            for (const auto& row : desc->support) {
                v.push_back({desc->recipe, row.backend, row.tier, row.format, row.supported_os,
                             row.devices, row.device_summary, row.arch_gates, row.excluded_families});
            }
        }
        return v;
    }();
    return defs;
}

// ============================================================================
// Device family to human-readable name mapping
// ============================================================================

// Maps device family codes to human-readable descriptions
// Format: {family_code, human_readable_name}
static const std::map<std::string, std::string> DEVICE_FAMILY_NAMES = {
    // CPU architectures
    {"x86_64", "x86-64 processors"},
    {"arm64", "ARM64 processors"},

    // AMD GPU architectures (ROCm) — gfx9* grouped first (gfx09 < gfx10)
    {"gfx908", "AMD Instinct MI100 (CDNA1)"},
    {"gfx90a", "AMD Instinct MI200/MI210/MI250 (CDNA2)"},
    {"gfx942", "AMD Instinct MI300X / MI300A (CDNA3)"},
    {"gfx950", "AMD Instinct MI350X / MI355X (CDNA4)"},
    {"gfx103X", "Radeon RX 6000 series (RDNA2)"},
    {"gfx110X", "Radeon RX 7000 series (RDNA3)"},
    {"gfx1150", "Radeon 880M/890M (Strix Point)"},
    {"gfx1151", "Radeon 8050S/8060S (Strix Halo)"},
    {"gfx1152", "Radeon 840M/860M (Krackan Point)"},
    {"gfx120X", "Radeon RX 9000 series (RDNA4)"},

    // NVIDIA GPU compute capabilities (CUDA)
    {"sm_75",  "GeForce RTX 20 / GTX 16 series (Turing)"},
    {"sm_80",  "NVIDIA A100 (Ampere)"},
    {"sm_86",  "GeForce RTX 30 / A40 / A6000 (Ampere)"},
    {"sm_89",  "GeForce RTX 40 / L40 / L4 (Ada Lovelace)"},
    {"sm_90",  "NVIDIA H100 / H200 (Hopper)"},
    {"sm_100", "NVIDIA B100 / B200 (Blackwell)"},
    {"sm_120", "GeForce RTX 50 series (Blackwell)"},
    {"sm_121", "NVIDIA GB10 (Blackwell)"},

    // NPU architectures
    {"XDNA2", "AMD XDNA 2"},
    {"arc", "Intel Arc A/B series"},
};

// Maps device types to human-readable names (for error messages)
static const std::map<std::string, std::string> DEVICE_TYPE_NAMES = {
    {"cpu", "CPU"},
    {"amd_gpu", "AMD GPU"},
    {"amd_npu", "AMD NPU"},
    {"nvidia_gpu", "NVIDIA GPU"},
    {"intel_gpu", "Intel GPU"},
    {"metal", "MacOS Metal GPU"}
};

// Get human-readable name for a device family (e.g., "gfx1150" -> "Radeon 880M/890M")
static std::string get_family_name(const std::string& family) {
    auto it = DEVICE_FAMILY_NAMES.find(family);
    return it != DEVICE_FAMILY_NAMES.end() ? it->second : family;
}

// Get human-readable name for a device type (e.g., "amd_gpu" -> "AMD GPU")
static std::string get_device_type_name(const std::string& device_type) {
    auto it = DEVICE_TYPE_NAMES.find(device_type);
    return it != DEVICE_TYPE_NAMES.end() ? it->second : device_type;
}

// Generate a human-readable error message for unsupported backend
// Uses RECIPE_DEFS and DEVICE_FAMILY_NAMES to build a descriptive message
std::string SystemInfo::get_unsupported_backend_error(const std::string& recipe, const std::string& backend) {
    std::string error;

    // Find the recipe/backend in RECIPE_DEFS
    for (const auto& def : recipe_defs()) {
        if (def.recipe == recipe && def.backend == backend) {
            // Collect all required family names
            std::vector<std::string> family_names;
            for (const auto& [device_type, families] : def.devices) {
                for (const auto& f : families) {
                    family_names.push_back(get_family_name(f));
                }
            }

            // Build error message
            error = "No compatible device detected for " + recipe;
            error += " (" + backend + " backend)";
            if (!family_names.empty()) {
                error += ". Requires: ";
                for (size_t i = 0; i < family_names.size(); i++) {
                    if (i > 0) error += ", ";
                    error += family_names[i];
                }
            }
            error += ".";
            break;
        }
    }

    if (error.empty()) {
        error = "Unsupported recipe/backend combination: " + recipe + "/" + backend;
    }

    return error;
}

// Detected device with its family
struct DetectedDevice {
    std::string type;      // "cpu", "amd_gpu", "amd_npu"
    std::string name;      // Full device name
    std::string family;    // "x86_64", "gfx1150", "XDNA2", etc.
    bool present;
};

// Get current OS identifier
std::string get_current_os() {
    #ifdef _WIN32
    return "windows";
    #elif defined(__APPLE__)
    return "macos";
    #else
    return "linux";
    #endif
}

// Forward declarations for helper functions
std::string identify_rocm_arch_from_name(const std::string& device_name);
std::string identify_cuda_arch_from_name(const std::string& device_name);
std::string identify_npu_arch();
static system_info_detail::NpuDetection detect_npu();
static const char* const NPU_ACCESS_DENIED_ERROR = "NPU present but not accessible (permission denied)";
static std::string compute_cap_to_sm(const std::string& compute_cap);
static std::string read_version_file(const fs::path& version_file);
static std::string get_expected_backend_version(const std::string& recipe, const std::string& backend);
static std::string select_cuda_arch_from_devices(const json& gpus, bool allow_mixed);

// Check if device matches constraints (empty constraint set = all families allowed)
// A trailing 'X' in an allowed family acts as a wildcard (e.g. "gfx110X" matches "gfx1103").
static bool device_matches_constraint(
    const std::string& device_family,
    const std::set<std::string>& allowed_families) {
    return system_info_detail::device_matches_constraint(
        device_family, allowed_families);
}

// Find the install gate that applies to `arch` in a support row, honoring the
// same trailing-X wildcard the device matrix uses. Returns nullptr when the arch
// has no extra gate (inherits the row's full OS/channel reach).
static const ArchInstallGate* find_arch_gate(const ArchInstallGates& gates,
                                             const std::string& arch) {
    auto exact = gates.find(arch);
    if (exact != gates.end()) {
        return &exact->second;
    }
    for (const auto& [token, gate] : gates) {
        if (device_matches_constraint(arch, {token})) {
            return &gate;
        }
    }
    return nullptr;
}

// True if `arch` clears a support row's per-arch gate for the given OS/channel.
// An empty channel means "channel-agnostic" (e.g. the availability matrix asks
// about the bare "rocm" backend) and only the OS half of the gate is enforced.
static bool arch_gate_allows(const ArchInstallGates& gates, const std::string& arch,
                             const std::string& os, const std::string& channel) {
    const ArchInstallGate* gate = find_arch_gate(gates, arch);
    if (!gate) {
        return true;
    }
    if (!gate->os.empty() && gate->os.count(os) == 0) {
        return false;
    }
    if (!channel.empty() && !gate->channels.empty() && gate->channels.count(channel) == 0) {
        return false;
    }
    return true;
}

// True if (recipe, backend) is published for the given ROCm family/ISA, per the
// support matrix assembled from backend descriptors. The matrix keys ROCm rows
// under "rocm", so a channel-qualified backend (rocm-stable/rocm-nightly) is
// normalized before lookup — the channel it carries is still honored against any
// per-arch gate. `arch` may be a concrete ISA or a family token; the trailing-X
// wildcard in the matrix handles ISA-to-family matching.
bool SystemInfo::backend_supports_arch(const std::string& recipe,
                                       const std::string& backend,
                                       const std::string& arch) {
    std::string matrix_backend = backend;
    std::string channel;
    if (matrix_backend.rfind("rocm-", 0) == 0) {
        channel = matrix_backend.substr(std::string("rocm-").size());
        matrix_backend = "rocm";
    }
    const std::string current_os = get_current_os();
    for (const auto& def : recipe_defs()) {
        if (def.recipe != recipe || def.backend != matrix_backend) {
            continue;
        }
        auto it = def.devices.find("amd_gpu");
        if (it == def.devices.end()) {
            return false;
        }
        if (!device_matches_constraint(arch, it->second)) {
            return false;
        }
        auto excluded = def.excluded_families.find("amd_gpu");
        if (excluded != def.excluded_families.end() &&
            device_matches_constraint(arch, excluded->second)) {
            return false;
        }
        return arch_gate_allows(def.arch_gates, arch, current_os, channel);
    }
    return false;
}

struct NvidiaDriverBlock {
    std::string state;
    std::string message;
    std::string action;
};

// Only rows that run exclusively on an NVIDIA GPU (the CUDA rows) depend on the
// NVIDIA driver. Rows that also list other devices, such as Vulkan, must stay
// available: they are the fallback when CUDA cannot run.
//
// A missing driver blocks the row. A driver older than the row's CUDA major version
// is action_required rather than unsupported so clients surface the driver download
// link. Neither replaces an unsupported-architecture result, since no driver change
// fixes that; the one exception is a missing driver on a GPU whose architecture is
// unknown, which is what a driverless card looks like.
static std::optional<NvidiaDriverBlock> nvidia_driver_block(const RecipeBackendDef& def,
                                                            const json& devices,
                                                            const std::string& current_os,
                                                            bool arch_supported) {
    if (def.devices.size() != 1 || def.devices.count("nvidia_gpu") == 0 ||
        !devices.contains("nvidia_gpu") || !devices["nvidia_gpu"].is_array()) {
        return std::nullopt;
    }

    bool any_gpu = false;
    bool all_missing = true;
    bool any_known_family = false;
    std::string driver_version;
    for (const auto& gpu : devices["nvidia_gpu"]) {
        if (!gpu.value("available", false)) continue;
        any_gpu = true;
        if (!gpu.value("family", "").empty()) any_known_family = true;
        if (!gpu.value("driver_missing", false)) {
            all_missing = false;
            if (driver_version.empty()) driver_version = gpu.value("driver_version", "");
        }
    }
    if (!any_gpu) {
        return std::nullopt;
    }

    if (all_missing) {
        if (arch_supported || !any_known_family) {
            return NvidiaDriverBlock{
                "unsupported",
                "NVIDIA GPU found, but the NVIDIA driver is not installed or not loaded; "
                "restart Lemonade after installing it",
                ""};
        }
        return std::nullopt;
    }
    if (!arch_supported) {
        return std::nullopt;
    }

    bool legacy_cuda = false;
    if (def.recipe == "llamacpp" && def.backend == "cuda") {
        const auto pin = BackendUtils::get_bin_config_value(def.recipe, def.backend);
        const int build = system_info_detail::llamacpp_cuda_build_number(pin);
        legacy_cuda = utils::looks_like_path(pin) ||
                      (build > 0 && !system_info_detail::llamacpp_cuda_has_sm_all(pin));
    }
    const std::string minimum =
        system_info_detail::cuda_min_driver_version(def.recipe, def.backend, current_os,
                                                    legacy_cuda);
    if (!minimum.empty() &&
        system_info_detail::nvidia_driver_older_than(driver_version, minimum)) {
        return NvidiaDriverBlock{
            "action_required",
            "NVIDIA driver " + driver_version + " is too old; " + minimum +
                " or newer is required. Restart Lemonade after updating",
            "https://www.nvidia.com/en-us/drivers/"};
    }
    return std::nullopt;
}

// Marks `status` action_required when a setup check fails, returning whether one did.
static bool mark_container_setup(json& status,
                                 const std::optional<utils::SetupReport>& failure) {
    if (!failure) return false;
    status["state"] = "action_required";
    status["message"] = failure->message();
    status["action"] = failure->action();
    status["setup_checks"] = failure->ids();
    return true;
}

// Generic installation check
static bool is_installed_state(const std::string& state) {
    return state == "installed" || state == "update_available" || state == "update_required";
}

static bool is_recipe_installed(const std::string& recipe, const std::string& backend, std::string& error_message) {
    // Special handling for ROCm backends on gfx1151 (Strix Halo) if the kernel
    // CWSR fix is missing (a per-descriptor flag).
    const auto* cwsr_desc = backends::descriptor_for(recipe);
    if (backend == "rocm" && cwsr_desc && cwsr_desc->rocm_requires_cwsr_fix &&
        needs_gfx1151_cwsr_fix()) {
        error_message = "Linux kernel missing support";
        return false;
    }
    if (cwsr_desc && cwsr_desc->container_for(backend)) {
        return !BackendUtils::get_present_installed_images(utils::ContainerManager::global(), recipe,
                                                           backend)
                    .empty();
    }

    // Find the managed binary, then let the backend's ops decide installed-ness
    // (llamacpp "system" also needs the HIP plugin; flm can be a PATH package).
    bool binary_found = false;
    if (auto* spec = try_get_spec_for_recipe(recipe)) {
        try {
            BackendUtils::get_backend_binary_path(*spec, backend);
            binary_found = true;
        } catch (...) {
            binary_found = false;
        }
    }
    auto check = backends::ops_for(recipe)->check_install(backend, binary_found);
    if (!check.installed && !check.error.empty()) {
        error_message = check.error;
    }
    return check.installed;
}

static std::string get_recipe_version(const std::string& recipe, const std::string& backend) {
    // Read the on-disk version.txt generically, then let the backend's ops
    // override (llamacpp "system" runs llama-server --version; flm queries the
    // CLI when no file is present).
    auto* spec = try_get_spec_for_recipe(recipe);
    std::string file_version;
    if (spec) {
        std::string version_file = BackendUtils::get_installed_version_file(*spec, backend);
        if (!version_file.empty()) {
            file_version = read_version_file(version_file);
        }
    }
    std::string resolved = backends::ops_for(recipe)->resolve_version(backend, file_version);
    if (!spec && resolved.empty()) {
        return "";
    }
    return resolved.empty() ? "unknown" : resolved;
}

static std::string get_install_command(const std::string& recipe, const std::string& backend) {
    if (auto* cfg = RuntimeConfig::global()) {
        if (cfg->no_fetch_executables()) {
            return "";
        }
    }
    return "lemonade backends install " + recipe + ":" + backend;
}

// Extract every contiguous run of digits from `s` into a vector of ints.
// Used by version_compare to handle the variety of upstream tag conventions
// across our backends:
//   - "b8664"             -> [8664]   (llama.cpp, kokoro)
//   - "v1.8.2"            -> [1, 8, 2] (whisper.cpp, flm, ryzenai)
//   - "master-569-ab6afe8"-> [569, 6]  (sd-cpp)
// Hex hashes contribute their numeric digits; that's noisy but harmless because
// we only compare tags from the same repo, which share a tag format.
static std::vector<int> numeric_runs(const std::string& s) {
    std::vector<int> out;
    long long cur = 0;
    bool in_num = false;
    for (char c : s) {
        if (std::isdigit(static_cast<unsigned char>(c))) {
            cur = cur * 10 + (c - '0');
            in_num = true;
        } else if (in_num) {
            out.push_back(static_cast<int>(cur));
            cur = 0;
            in_num = false;
        }
    }
    if (in_num) out.push_back(static_cast<int>(cur));
    return out;
}

// Returns -1 / 0 / +1 for a < b / a == b / a > b. When either input lacks any
// digit runs, returns 0 — this is fail-safe: ambiguous comparisons suppress the
// upgrade signal rather than nag the user incorrectly.
static int version_compare(const std::string& a, const std::string& b) {
    if (a == b) return 0;
    auto pa = numeric_runs(a);
    auto pb = numeric_runs(b);
    if (pa.empty() || pb.empty()) return 0;
    size_t n = pa.size() > pb.size() ? pa.size() : pb.size();
    for (size_t i = 0; i < n; ++i) {
        int ai = i < pa.size() ? pa[i] : 0;
        int bi = i < pb.size() ? pb[i] : 0;
        if (ai < bi) return -1;
        if (ai > bi) return +1;
    }
    return 0;
}

// True if the user's *_bin config value for this (recipe, backend) is "latest".
// A container backend ignores its *_bin while custom_backend_versions is off,
// so its ignored value says nothing about what should be installed.
static bool is_bin_pinned_to_latest(const std::string& recipe, const std::string& backend) {
    if (BackendUtils::get_bin_config_value(recipe, backend) != "latest") return false;
    if (BackendUtils::get_container_policy(recipe, backend)) {
        auto* cfg = RuntimeConfig::global();
        return cfg && cfg->custom_backend_versions();
    }
    return true;
}

static std::string get_expected_backend_version(const std::string& recipe, const std::string& backend) {
    static json backend_versions = []() -> json {
        try {
            std::string config_path = utils::get_resource_path("resources/backend_versions.json");
            std::ifstream file(config_path);
            if (!file.is_open()) {
                return json::object();
            }
            json data = json::parse(file);
            file.close();
            return data;
        } catch (...) {
            return json::object();
        }
    }();

    if (!backend_versions.contains(recipe)) {
        return "";
    }

    // sd-cpp and llamacpp expose a single "rocm" backend but store per-channel
    // version pins ("rocm-stable", "rocm-nightly") in backend_versions.json.
    // Mirror the resolution done by BackendUtils::get_backend_version().
    std::string resolved_backend = backend;
    if (backends::recipe_has_rocm_channels(recipe) && backend == "rocm") {
        std::string channel = "stable";
        if (auto* cfg = RuntimeConfig::global()) {
            channel = cfg->rocm_channel_for_recipe(recipe);
        }
        resolved_backend = "rocm-" + channel;
    }

    const auto& recipe_config = backend_versions[recipe];
    if (!recipe_config.contains(resolved_backend) || !recipe_config[resolved_backend].is_string()) {
        return "";
    }
    return recipe_config[resolved_backend].get<std::string>();
}

// ============================================================================
// SystemInfo base class implementation
// ============================================================================

json SystemInfo::get_system_info_dict() {
    json info;
    info["OS Version"] = get_os_version();
    return info;
}

static void add_amd_gpu_ids(json& gpu_json, const GPUInfo& gpu) {
    if (gpu.hip_index >= 0) gpu_json["hip_index"] = gpu.hip_index;
    if (!gpu.pci_bus_id.empty()) gpu_json["pci_bus_id"] = gpu.pci_bus_id;
    if (!gpu.uuid.empty()) gpu_json["uuid"] = gpu.uuid;
}

json SystemInfo::get_device_dict() {
    json devices;

    // NOTE: This function collects hardware info only (no inference engines).
    // Inference engines are detected separately in get_system_info_with_cache()
    // because they should always be fresh (not cached).

    // Get CPU info - with fault tolerance
    try {
        auto cpu = get_cpu_device();
        devices["cpu"] = {
            {"name", cpu.name},
            {"cores", cpu.cores},
            {"threads", cpu.threads},
            {"available", cpu.available}
        };
        #if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
        devices["cpu"]["family"] = "x86_64";
        #elif defined(__aarch64__) || defined(_M_ARM64)
        devices["cpu"]["family"] = "arm64";
        #else
        devices["cpu"]["family"] = "unknown";
        #endif
        if (!cpu.error.empty()) {
            devices["cpu"]["error"] = cpu.error;
        }
    } catch (const std::exception& e) {
        #if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
        std::string cpu_family = "x86_64";
        #elif defined(__aarch64__) || defined(_M_ARM64)
        std::string cpu_family = "arm64";
        #else
        std::string cpu_family = "unknown";
        #endif
        devices["cpu"] = {
            {"name", "Unknown"},
            {"cores", 0},
            {"threads", 0},
            {"available", true},  // Assume available - trust the user
            {"family", cpu_family},
            {"error", std::string("Detection exception: ") + e.what()}
        };
    }

    // Get AMD GPU info (both integrated and discrete) - with fault tolerance
    try {
        devices["amd_gpu"] = json::array();

        auto amd_igpu = get_amd_igpu_device();
        if (amd_igpu.available) {
            json gpu_json = {
                {"name", amd_igpu.display_name.empty() ? amd_igpu.name : amd_igpu.display_name},
                {"available", amd_igpu.available},
                {"integrated", true}
            };
            if (amd_igpu.vram_gb > 0) {
                gpu_json["vram_gb"] = amd_igpu.vram_gb;
            }
            if (amd_igpu.virtual_gb > 0) {
                gpu_json["virtual_mem_gb"] = amd_igpu.virtual_gb;
            }
            gpu_json["family"] = identify_rocm_arch_from_name(amd_igpu.name);
            add_amd_gpu_ids(gpu_json, amd_igpu);
            if (!amd_igpu.error.empty()) {
                gpu_json["error"] = amd_igpu.error;
            }
            devices["amd_gpu"].push_back(gpu_json);
        }

        auto amd_dgpus = get_amd_dgpu_devices();
        for (const auto& gpu : amd_dgpus) {
            if (gpu.available) {
                json gpu_json = {
                    {"name", gpu.display_name.empty() ? gpu.name : gpu.display_name},
                    {"available", gpu.available},
                    {"integrated", false}
                };
                if (gpu.vram_gb > 0) {
                    gpu_json["vram_gb"] = gpu.vram_gb;
                }
                if (gpu.virtual_gb > 0) {
                    gpu_json["virtual_mem_gb"] = gpu.virtual_gb;
                }
                if (!gpu.driver_version.empty()) {
                    gpu_json["driver_version"] = gpu.driver_version;
                }
                gpu_json["family"] = identify_rocm_arch_from_name(gpu.name);
                add_amd_gpu_ids(gpu_json, gpu);
                if (!gpu.error.empty()) {
                    gpu_json["error"] = gpu.error;
                }
                devices["amd_gpu"].push_back(gpu_json);
            }
        }
    } catch (const std::exception& e) {
        devices["amd_gpu"] = json::array();
        devices["amd_gpu_error"] = std::string("Detection exception: ") + e.what();
    }

    // Get NVIDIA dGPU info - with fault tolerance
    try {
        auto nvidia_gpus = get_nvidia_gpu_devices();
        devices["nvidia_gpu"] = json::array();
        for (const auto& gpu : nvidia_gpus) {
            json gpu_json = {
                {"name", gpu.name},
                {"available", gpu.available}
            };
            if (gpu.index >= 0) {
                gpu_json["index"] = gpu.index;
            }
            if (!gpu.uuid.empty()) {
                gpu_json["uuid"] = gpu.uuid;
            }
            if (gpu.available) {
                std::string family;
                const bool has_compute_cap = !gpu.compute_capability.empty();
                if (has_compute_cap) {
                    // Primary: derive sm_XX from nvidia-smi compute_cap (e.g. "8.6" -> "sm_86").
                    // Keep the derived value even when unsupported so availability logic can
                    // surface a precise "Unsupported GPU: sm_XX" message.
                    family = compute_cap_to_sm(gpu.compute_capability);
                    gpu_json["compute_capability"] = gpu.compute_capability;
                }
                if (family.empty() && !has_compute_cap && !gpu.name.empty()) {
                    // Fallback only when compute_cap is unavailable.
                    family = identify_cuda_arch_from_name(gpu.name);
                }
                gpu_json["family"] = family;
            }
            if (gpu.vram_gb > 0) {
                gpu_json["vram_gb"] = gpu.vram_gb;
            }
            if (!gpu.driver_version.empty()) {
                gpu_json["driver_version"] = gpu.driver_version;
            }
            if (gpu.driver_missing) {
                gpu_json["driver_missing"] = true;
            }
            if (!gpu.error.empty()) {
                gpu_json["error"] = gpu.error;
            }
            devices["nvidia_gpu"].push_back(gpu_json);
        }
    } catch (const std::exception& e) {
        devices["nvidia_gpu"] = json::array();
        devices["nvidia_gpu_error"] = std::string("Detection exception: ") + e.what();
    }

#ifdef __linux__
    devices["intel_gpu"] = json::array();
    const fs::path drm("/sys/class/drm");
    std::error_code drm_error;
    for (const auto& entry : fs::directory_iterator(drm, drm_error)) {
        const auto name = entry.path().filename().string();
        if (!std::regex_match(name, std::regex("card[0-9]+"))) continue;
        std::ifstream vendor_file(entry.path() / "device" / "vendor");
        std::ifstream device_file(entry.path() / "device" / "device");
        unsigned vendor = 0, device = 0;
        if (!(vendor_file >> std::hex >> vendor) || !(device_file >> std::hex >> device) || vendor != 0x8086) continue;
        // Intel integrated GPUs share the vendor id but are not supported by Strata's SYCL engine.
        if ((device >= 0x5690 && device <= 0x56c1) || (device >= 0xe200 && device <= 0xe2ff)) {
            bool render_accessible = false;
            std::error_code render_error;
            for (fs::directory_iterator node(entry.path() / "device" / "drm", render_error), end;
                 node != end && !render_error; node.increment(render_error)) {
                const auto render_name = node->path().filename().string();
                if (render_name.rfind("renderD", 0) != 0) continue;
                const int fd = open((fs::path("/dev/dri") / render_name).c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0) continue;
                close(fd);
                render_accessible = true;
            }
            devices["intel_gpu"].push_back({{"name", "Intel Arc"}, {"family", "arc"}, {"available", true},
                                            {"render_node_accessible", render_accessible}});
        }
    }
    if (drm_error) devices["intel_gpu_error"] = drm_error.message();
#endif

    // Get NPU info - with fault tolerance
    // Use CPU processor name as the NPU device name (e.g., "AMD Ryzen AI 9 HX 375")
    try {
        auto npu = get_npu_device();
        std::string cpu_name = devices.contains("cpu") ? devices["cpu"].value("name", "") : "";
        devices["amd_npu"] = {
            {"name", cpu_name.empty() ? npu.name : cpu_name},
            {"available", npu.available}
        };
        const auto npu_detection = detect_npu();
        devices["amd_npu"]["family"] = npu_detection.family;
        if (npu_detection.access_denied) {
            npu.error = NPU_ACCESS_DENIED_ERROR;
        }
        if (npu.tops_max > 0) {
            devices["amd_npu"]["tops_max_int"] = npu.tops_max;
        }
        devices["amd_npu"]["utilization"] = npu.utilization;
        if (!npu.power_mode.empty()) {
            devices["amd_npu"]["power_mode"] = npu.power_mode;
        }
        if (!npu.error.empty()) {
            devices["amd_npu"]["error"] = npu.error;
        }
    } catch (const std::exception& e) {
        #ifdef _WIN32
        // On Windows, assume NPU may be available - trust the user
        devices["amd_npu"] = {
            {"name", "Unknown"},
            {"available", true},
            {"error", std::string("Detection exception: ") + e.what()}
        };
        #else
        devices["amd_npu"] = {
            {"name", "Unknown"},
            {"available", false},
            {"error", std::string("Detection exception: ") + e.what()}
        };
        #endif
    }

    #ifdef __APPLE__
    // Get Metal GPU info (macOS only) - with fault tolerance
    try {
        auto* mac_info = dynamic_cast<MacOSSystemInfo*>(this);

        if (mac_info) {
            auto metal_gpus = dynamic_cast<MacOSSystemInfo*>(this)->detect_metal_gpus();
            if (!metal_gpus.empty() && metal_gpus[0].available) {
                // Use first available Metal GPU (similar to how single devices are handled)
                const auto& gpu = metal_gpus[0];
                devices["metal"] = {
                    {"name", gpu.name},
                    {"available", gpu.available}
                };
                if (gpu.vram_gb > 0) {
                    devices["metal"]["vram_gb"] = gpu.vram_gb;
                }
                if (!gpu.driver_version.empty()) {
                    devices["metal"]["driver_version"] = gpu.driver_version;
                }
                devices["metal"]["family"] = "metal";
                if (!gpu.error.empty()) {
                    devices["metal"]["error"] = gpu.error;
                }
            } else {
                devices["metal"] = {
                    {"name", "Unknown"},
                    {"available", false},
                    {"error", "No Metal-compatible GPU found"}
                };
            }
        }
        else {
            devices["metal"] = {
                {"name", "Unknown"},
                {"available", false},
                {"error", std::string("Detection exception: ")}
            };
        }
    } catch (const std::exception& e) {
        devices["metal"] = {
            {"name", "Unknown"},
            {"available", false},
            {"error", std::string("Detection exception: ") + e.what()}
        };
    }
    #endif

    return devices;
}

std::string SystemInfo::get_os_version() {
    // Platform-specific implementation would go here
    // For now, return a basic string
    #ifdef _WIN32
    return "Windows";
    #elif __linux__
    return "Linux";
    #elif __APPLE__
    return "macOS";
    #else
    return "Unknown";
    #endif
}

json SystemInfo::build_recipes_info(const json& devices) {
    json recipes;

    // Get current OS
    std::string current_os = get_current_os();

    std::vector<DetectedDevice> detected_devices;

    // Build detected_devices from devices JSON, reading cached "family" fields
    // CPU is always present
    if (devices.contains("cpu")) {
        const auto& cpu = devices["cpu"];
        std::string name = cpu.value("name", "CPU");
        std::string family = cpu.value("family", "");
        detected_devices.push_back({"cpu", name, family, true});
    } else {
        detected_devices.push_back({"cpu", "CPU", "", true});
    }

    // AMD GPUs
    if (devices.contains("amd_gpu") && devices["amd_gpu"].is_array()) {
        for (const auto& gpu : devices["amd_gpu"]) {
            if (gpu.value("available", false)) {
                std::string name = gpu.value("name", "");
                std::string family = gpu.value("family", "");
                if (!name.empty()) {
                    detected_devices.push_back({
                        "amd_gpu",
                        name,
                        family,
                        true
                    });
                }
            }
        }
    }

    // NVIDIA GPUs
    if (devices.contains("nvidia_gpu") && devices["nvidia_gpu"].is_array()) {
        for (const auto& gpu : devices["nvidia_gpu"]) {
            if (gpu.value("available", false)) {
                std::string name = gpu.value("name", "");
                std::string family = gpu.value("family", "");
                if (!name.empty()) {
                    detected_devices.push_back({
                        "nvidia_gpu",
                        name,
                        family,
                        true
                    });
                }
            }
        }
    }

    if (devices.contains("intel_gpu") && devices["intel_gpu"].is_array()) {
        for (const auto& gpu : devices["intel_gpu"]) {
            if (gpu.value("available", false)) {
                detected_devices.push_back({"intel_gpu", gpu.value("name", ""),
                                            gpu.value("family", ""), true});
            }
        }
    }

    // AMD NPU
    if (devices.contains("amd_npu") && devices["amd_npu"].is_object()) {
        const auto& npu = devices["amd_npu"];
        if (npu.value("available", false)) {
            std::string name = npu.value("name", "");
            std::string family = npu.value("family", "");
            detected_devices.push_back({
                "amd_npu",
                name,
                family,
                true
            });
        }
    }

    // Metal
    if (devices.contains("metal")) {
        if (devices["metal"].is_object()) {
            // Single Metal device (legacy format)
            const auto& metal = devices["metal"];
            if (metal.value("available", false)) {
                std::string name = metal.value("name", "");
                std::string family = metal.value("family", "");
                detected_devices.push_back({
                    "metal",
                    name,
                    family,
                    true
                });
            }
        } else if (devices["metal"].is_array()) {
            // Multiple Metal devices
            for (const auto& metal : devices["metal"]) {
                if (metal.value("available", false)) {
                    std::string name = metal.value("name", "");
                    std::string family = metal.value("family", "");
                    if (!name.empty()) {
                        detected_devices.push_back({
                            "metal",
                            name,
                            family,
                            true
                        });
                    }
                }
            }
        }
    }

    // Special case: Metal is always available on macOS (system GPU)
    if (current_os == "macos" && std::find_if(detected_devices.begin(), detected_devices.end(),
        [](const DetectedDevice& d) { return d.type == "metal"; }) == detected_devices.end()) {
        detected_devices.push_back({"metal", "Apple Metal", "metal", true});
    }

    // Explicit backend selections in config.json define the recipe default
    // reported to clients. "auto" falls back to RECIPE_DEFS preference order.
    // Unknown backend names (e.g., a renamed or removed backend left in
    // config.json) are dropped with a warning so the recipe still gets a
    // valid default_backend from the fallback path below.
    std::map<std::string, std::string> configured_default_backends;
    if (auto* cfg = RuntimeConfig::global()) {
        std::set<std::string> processed_recipes;
        for (const auto& def : recipe_defs()) {
            if (!processed_recipes.insert(def.recipe).second) continue;
            std::string section = RuntimeConfig::recipe_to_config_section(def.recipe);
            std::string backend = cfg->backend_string(section, "backend");
            if (backend.empty() || backend == "auto") continue;
            bool known = std::any_of(recipe_defs().begin(), recipe_defs().end(),
                [&](const RecipeBackendDef& d) {
                    return d.recipe == def.recipe && d.backend == backend;
                });
            if (!known) {
                LOG(WARNING, "Server")
                    << "Ignoring unknown configured backend '" << backend
                    << "' for recipe '" << def.recipe
                    << "'; falling back to RECIPE_DEFS preference order."
                    << std::endl;
                continue;
            }
            configured_default_backends[def.recipe] = backend;
        }
    }

    // Some recipe/backend pairs are defined multiple times for OS-specific
    // support, e.g. moonshine/cpu has separate Windows, Linux, and macOS
    // entries. Keep the most useful status for the current system:
    // non-unsupported states beat current-OS unsupported states, which beat
    // unsupported fallback entries from other OS definitions.
    static constexpr int kOtherOsUnsupportedPriority = 0;
    static constexpr int kCurrentOsUnsupportedPriority = 1;
    static constexpr int kNonUnsupportedPriority = 2;

    std::map<std::pair<std::string, std::string>, int> backend_status_priority;
    std::set<std::string> default_backend_installed;
    std::set<std::string> default_backend_external_override;

    auto set_backend_status = [&recipes, &backend_status_priority](
                                const RecipeBackendDef& def,
                                json backend_status,
                                int unsupported_priority) {
        const std::string& recipe = def.recipe;
        const std::string& backend_name = def.backend;
        const std::string state = backend_status.value("state", "unsupported");
        const int priority = (state == "unsupported")
            ? unsupported_priority
            : kNonUnsupportedPriority;
        const auto key = std::make_pair(recipe, backend_name);

        auto existing_priority = backend_status_priority.find(key);
        if (existing_priority != backend_status_priority.end()
            && priority <= existing_priority->second) {
            return;
        }

        if (!recipes.contains(recipe)) {
            recipes[recipe] = {{"backends", json::object()}};
        }

        backend_status["tier"] = backend_tier_to_string(def.tier);
        backend_status["format"] = backend_format_to_string(def.format);
        if (const auto* desc = backends::descriptor_for(recipe)) {
            auto about = desc->about.find(backend_name);
            if (about != desc->about.end()) {
                backend_status["description"] = about->second.description;
                backend_status["author"] = about->second.author;
                backend_status["publisher"] = about->second.publisher;
                backend_status["license"] = about->second.license;
                backend_status["project_url"] = about->second.project_url;
            }
        }
        recipes[recipe]["backends"][backend_name] = backend_status;
        backend_status_priority[key] = priority;
    };

    // Build recipes from the definition table
    std::optional<std::optional<utils::SetupReport>> container_setup;
    for (const auto& def : recipe_defs()) {
        const auto* def_desc = backends::descriptor_for(def.recipe);
        const bool container_backend = def_desc && def_desc->container_for(def.backend);
        if (container_backend && current_os != "linux") {
            continue;
        }

        // Skip if not supported on current OS
        if (def.supported_os.count(current_os) == 0) {
            // Helper to format OS name nicely
            auto format_os_name = [](const std::string& os) -> std::string {
                if (os == "macos") return "macOS";
                if (os == "windows") return "Windows";
                if (os == "linux") return "Linux";
                // Fallback: capitalize first letter
                std::string result = os;
                if (!result.empty()) result[0] = std::toupper(result[0]);
                return result;
            };

            // Generate concise OS requirement message
            std::string required_os;
            if (def.supported_os.size() == 1) {
                required_os = format_os_name(*def.supported_os.begin());
            } else {
                for (const auto& os : def.supported_os) {
                    if (!required_os.empty()) required_os += "/";
                    required_os += format_os_name(os);
                }
            }

            std::string message = "Requires " + required_os;
            // Still add the recipe but mark as unsupported
            json backend = {
                {"devices", json::array()},
                {"state", "unsupported"},
                {"message", message},
                {"action", ""},
                {"can_uninstall", true},
            };

            set_backend_status(def, backend, kOtherOsUnsupportedPriority);
            continue;
        }

        // Find matching devices on this system and track failures for error reporting
        json matching_devices = json::array();
        // Track missing devices with their required families for error messages
        std::vector<std::pair<std::string, std::set<std::string>>> missing_devices;  // Device types not present
        std::vector<std::pair<std::string, std::set<std::string>>> wrong_family;     // Device present but wrong family

        // Resolve the ROCm channel this recipe is configured for, so per-arch gates
        // (e.g. gfx950 is stable-only) can be enforced against the active channel.
        std::string row_channel;
        if (!def.arch_gates.empty() && def.backend == "rocm" &&
            backends::recipe_has_rocm_channels(def.recipe)) {
            row_channel = "stable";
            if (auto* cfg = RuntimeConfig::global()) {
                row_channel = cfg->rocm_channel_for_recipe(def.recipe);
            }
        }

        // A host with an excluded device is unsupported for the whole row, so the
        // backend can't be chosen through another device and then see the excluded one.
        std::string excluded_family;
        for (const auto& detected : detected_devices) {
            auto excluded = def.excluded_families.find(detected.type);
            if (excluded == def.excluded_families.end()) {
                continue;
            }
            const auto family = backends::ops_for(def.recipe)->device_family(
                detected.family, detected.name);
            if (device_matches_constraint(family, excluded->second)) {
                excluded_family = family;
                break;
            }
        }

        for (const auto& [required_device_type, required_families] : def.devices) {
            if (!excluded_family.empty()) {
                break;
            }
            bool device_type_found = false;
            bool family_matched = false;

            for (const auto& detected : detected_devices) {
                if (detected.type == required_device_type) {
                    device_type_found = true;
                    const auto family = backends::ops_for(def.recipe)->device_family(
                        detected.family, detected.name);
                    if (device_matches_constraint(family, required_families) &&
                        arch_gate_allows(def.arch_gates, family, current_os, row_channel)) {
                        matching_devices.push_back(detected.type);
                        family_matched = true;
                    }
                }
            }

            if (!device_type_found) {
                missing_devices.push_back({required_device_type, required_families});
            } else if (!family_matched) {
                wrong_family.push_back({required_device_type, required_families});
            }
        }

        // Remove duplicates (e.g., multiple dGPUs of same type)
        std::set<std::string> unique_devices;
        json unique_matching = json::array();
        for (const auto& dev : matching_devices) {
            if (unique_devices.insert(dev.get<std::string>()).second) {
                unique_matching.push_back(dev);
            }
        }

        const bool device_supported = !unique_matching.empty();
        bool supported = device_supported;
        std::string install_error;
        bool available = is_recipe_installed(def.recipe, def.backend, install_error);

        json backend = {
            {"devices", unique_matching}
        };

        // Special case for 'system' backend: it's either installed or unsupported.
        // It's never 'installable' because Lemonade cannot install system packages.
        if (def.backend == "system") {
            backend["can_uninstall"] = false;
            const bool cpu_capable = def.devices.count("cpu") > 0;
            if (available) {
                if (cpu_capable) {
                    supported = true;
                }
            } else {
                supported = false;
                if ((device_supported || cpu_capable) && install_error.empty()) {
                    auto* spec = backends::try_get_spec_for_recipe(def.recipe);
                    install_error = (spec ? spec->binary : "binary") + " not found in PATH";
                }
            }
        }

        if (!supported) {
            std::string message;

            if (def.backend == "system" && !available && !install_error.empty()) {
                message = install_error;
            } else if (!excluded_family.empty()) {
                message = "Unsupported GPU: " + excluded_family;
            } else if (!missing_devices.empty() || !wrong_family.empty()) {
                // Get the first unsupported device (prefer wrong family over missing,
                // since wrong family means we detected the device but it's not supported)
                const auto& [device_type, required_families] = !wrong_family.empty()
                    ? wrong_family[0]
                    : missing_devices[0];

                // For AMD/NVIDIA GPUs, include the detected family in the message
                if (device_type == "amd_gpu" || device_type == "nvidia_gpu") {
                    // Find the detected GPU family for this device type
                    std::string detected_family;
                    for (const auto& detected : detected_devices) {
                        if (detected.type == device_type && !detected.family.empty()) {
                            detected_family = detected.family;
                            break;
                        }
                    }

                    if (device_type == "nvidia_gpu" && devices.contains("nvidia_gpu") && devices["nvidia_gpu"].is_array()) {
                        std::string detected_compute_cap;
                        for (const auto& gpu : devices["nvidia_gpu"]) {
                            if (!gpu.value("available", false)) continue;
                            std::string cc = gpu.value("compute_capability", "");
                            if (!cc.empty()) {
                                detected_compute_cap = cc;
                                break;
                            }
                        }
                        if (!detected_family.empty() && !detected_compute_cap.empty()) {
                            message = "Unsupported GPU: " + detected_family + " (compute capability " + detected_compute_cap + ")";
                        } else if (!detected_family.empty()) {
                            message = "Unsupported GPU: " + detected_family;
                        } else if (!detected_compute_cap.empty()) {
                            message = "Unsupported GPU (compute capability " + detected_compute_cap + ")";
                        } else {
                            message = "Unsupported GPU";
                        }
                    } else if (!detected_family.empty()) {
                        message = "Unsupported GPU: " + detected_family;
                    } else {
                        message = "Unsupported GPU";
                    }
                } else if (device_type == "amd_npu" && devices.contains("amd_npu") &&
                           devices["amd_npu"].value("error", "") == NPU_ACCESS_DENIED_ERROR) {
                    // Kept short to fit the `lemonade backends` Message column; the server log has the full hint.
                    message = "NPU present but permission denied";
                } else if (!required_families.empty()) {
                    // Show specific family requirement for other devices (e.g., "Requires XDNA2 NPU")
                    message = "Requires " + get_family_name(*required_families.begin()) + " " + get_device_type_name(device_type);
                } else {
                    // No specific family required (e.g., "Requires CPU")
                    message = "Requires " + get_device_type_name(device_type);
                }
            } else {
                message = "No compatible device";
            }
            backend["state"] = "unsupported";
            backend["message"] = message;
            backend["action"] = "";
        } else if (!available) {
            // Backends with bespoke unavailable-state guidance (flm: a system .deb
            // + drivers needing manual setup) classify themselves; everyone else
            // uses the generic installable/no-fetch default below.
            const std::string default_install_command = get_install_command(def.recipe, def.backend);
            if (auto st = backends::ops_for(def.recipe)->classify_unavailable(
                    def.backend, install_error, default_install_command)) {
                backend["state"] = st->state;
                backend["message"] = st->message;
                backend["action"] = st->action;
                if (st->attach_installed_version) {
                    std::string installed_version = get_recipe_version(def.recipe, def.backend);
                    if (!installed_version.empty() && installed_version != "unknown") {
                        backend["version"] = installed_version;
                    }
                }
            } else {
                auto* cfg = RuntimeConfig::global();
                bool no_fetch = cfg && cfg->no_fetch_executables();
                backend["state"] = no_fetch ? "unsupported" : "installable";
                std::string default_message = no_fetch
                    ? "Automatic backend install is disabled."
                    : "Backend is supported but not installed.";
                backend["message"] = install_error.empty() ? default_message : install_error;

                const auto* cwsr_desc = backends::descriptor_for(def.recipe);
                bool is_rocm_backend = def.backend == "rocm" && cwsr_desc &&
                                       cwsr_desc->rocm_requires_cwsr_fix;

                // Special action for ROCm backends that need the gfx1151 CWSR fix.
                if (is_rocm_backend
                    && !install_error.empty() && needs_gfx1151_cwsr_fix()) {
                    backend["action"] = std::string("Visit ") + kGfx1151CwsrGuideUrl;
                } else {
                    backend["action"] = default_install_command;
                }
            }
        } else {
            std::string installed_version = get_recipe_version(def.recipe, def.backend);
            std::string expected_version = get_expected_backend_version(def.recipe, def.backend);
            installed_version = backends::short_container_pin(installed_version);
            expected_version = backends::short_container_pin(expected_version);

            // The user's *_bin pin overrides what the state machine considers
            // "expected" — otherwise an explicit-tag pin (e.g. b8664) would
            // perpetually emit update_required because the lemonade baseline
            // differs, and a path pin would do the same with no version.txt.
            {
                std::string user_pin = BackendUtils::get_bin_config_value(def.recipe, def.backend);
                // A container backend ignores its *_bin while
                // custom_backend_versions is off; the ignored value must not
                // stand in for the pinned image this release actually runs.
                if (user_pin != "builtin" && !user_pin.empty() &&
                    BackendUtils::get_container_policy(def.recipe, def.backend)) {
                    auto* cfg = RuntimeConfig::global();
                    if (!cfg || !cfg->custom_backend_versions()) user_pin.clear();
                }
                if (!user_pin.empty() && user_pin != "builtin" && user_pin != "latest") {
                    if (utils::looks_like_path(user_pin)) {
                        // User-managed binary; lemonade doesn't track its version.
                        expected_version.clear();
                    } else {
                        // Bare upstream tag — that tag IS what the user expects.
                        expected_version = user_pin;
                    }
                }
            }

            if (!installed_version.empty() && installed_version != "unknown") {
                backend["version"] = installed_version;
            }

            bool version_known = !installed_version.empty() && installed_version != "unknown";
            bool has_expected = !expected_version.empty();
            bool latest_pin = is_bin_pinned_to_latest(def.recipe, def.backend);
            bool needs_update;

            // Some recipes (e.g. vllm) install with per-GPU-target release
            // tags (e.g. "{base}-gfx1151") via version_override, while
            // backend_versions.json stores only the base. Treat
            // "{expected}-{anything}" as a match for "{expected}" so the
            // suffix doesn't perpetually trigger update_required.
            auto versions_match = [](const std::string& installed,
                                     const std::string& expected) {
                if (installed == expected) return true;
                const std::string prefix = expected + "-";
                return installed.compare(0, prefix.size(), prefix) == 0;
            };
#if !defined(_WIN32)
            // System-managed packages (e.g. flm on Linux) accept a version newer
            // than the minimum required.
            const auto* ver_desc = backends::descriptor_for(def.recipe);
            if (ver_desc && ver_desc->version_policy == VersionPolicy::AtLeast) {
                auto installed_ver = utils::Version::parse(installed_version);
                auto expected_ver = utils::Version::parse(expected_version);
                // If either version cannot be parsed, fall back to exact equality check
                bool version_at_least_expected = (!installed_ver.empty() && !expected_ver.empty())
                    ? (installed_ver >= expected_ver)
                    : (installed_version == expected_version);
                needs_update = has_expected && (!version_known || !version_at_least_expected);
            } else
#endif
            if (latest_pin) {
                // For *_bin = "latest", the installed version is allowed to be
                // newer than the lemonade-shipped baseline. Only force
                // update_required when it is *older* than the baseline.
                needs_update = has_expected
                    && (!version_known
                        || version_compare(installed_version, expected_version) < 0);
            } else {
                // A container's installed version carries its digest while a
                // chosen *_bin names the bare tag; compare tag against tag so
                // a chosen version matches its own install.
                std::string installed_for_match = installed_version;
                if (backends::BackendUtils::get_container_policy(def.recipe, def.backend) &&
                    expected_version.find('@') == std::string::npos) {
                    installed_for_match = container_pin_tag(installed_for_match);
                }
                needs_update = has_expected
                    && (!version_known || !versions_match(installed_for_match, expected_version));
            }

            // A locked environment is named by its pin and a digest of its profile,
            // so a new profile makes the install stale while the pin stays the same.
            if (const auto exact = backends::ops_for(def.recipe)->expected_install_version(def.backend)) {
                needs_update = !version_known || installed_version != *exact;
            }

            // A release tag alone does not identify a CUDA archive. A GPU change
            // can require sm_all (or another SM) even at the same installed tag.
            if (!needs_update && def.recipe == "llamacpp" && def.backend == "cuda" &&
                has_expected && version_known && devices.contains("nvidia_gpu") &&
                devices["nvidia_gpu"].is_array()) {
                const auto target = select_cuda_arch_from_devices(
                    devices["nvidia_gpu"],
                    system_info_detail::llamacpp_cuda_has_sm_all(installed_version));
                const auto installed = BackendUtils::get_installed_llamacpp_cuda_asset_arch();
                if (!target.empty()) {
                    needs_update = installed != target &&
                        !system_info_detail::cuda_asset_covers_arch(installed, target);
                }
            }

            if (needs_update) {
                backend["state"] = "update_required";
                backend["message"] = "Backend update is required before use.";
                backend["action"] = get_install_command(def.recipe, def.backend);
            } else {
                // Soft "update_available" signal for *_bin = "latest" backends
                // when GitHub has a newer release than what's installed. The
                // backend keeps running on the installed version; the user
                // triggers the upgrade explicitly via the install command/UI.
                std::string latest_tag;
                if (latest_pin && version_known) {
                    if (auto* bm = BackendManager::global()) {
                        latest_tag = bm->get_or_resolve_latest_tag(def.recipe, def.backend);
                    }
                }
                if (!latest_tag.empty()
                    && version_compare(installed_version, latest_tag) < 0) {
                    backend["state"] = "update_available";
                    backend["message"] = "Newer upstream release available: " + latest_tag;
                    backend["action"] = get_install_command(def.recipe, def.backend);
                } else {
                    backend["state"] = "installed";
                    backend["message"] = "";
                    backend["action"] = "";
                }
            }
        }

        // Note: release_url and download_size_mb are added by the system-info route
        // using BackendManager as the single source of truth for repo/version mappings.

        if (supported && container_backend) {
            if (!container_setup) container_setup = backends::container_setup_failure();
            mark_container_setup(backend, backends::container_setup_failure(
                                              def.recipe, def.backend, *container_setup));
        }

        if (auto block = nvidia_driver_block(def, devices, current_os, supported)) {
            supported = false;
            backend["state"] = block->state;
            backend["message"] = block->message;
            backend["action"] = block->action;
        }

#ifdef __linux__
        if (supported && def.backend == "sycl") {
            const auto& gpus = devices.value("intel_gpu", json::array());
            const bool render_accessible = std::any_of(gpus.begin(), gpus.end(), [](const json& gpu) {
                return gpu.value("available", false) && gpu.value("render_node_accessible", false);
            });
            void* loader = dlopen("libze_loader.so.1", RTLD_NOW | RTLD_LOCAL);
            const auto ze_init = loader
                ? reinterpret_cast<uint32_t (*)(uint32_t)>(dlsym(loader, "zeInit")) : nullptr;
            const auto ze_driver_get = loader
                ? reinterpret_cast<uint32_t (*)(uint32_t*, void**)>(dlsym(loader, "zeDriverGet")) : nullptr;
            uint32_t drivers = 0;
            // ZE_INIT_FLAG_GPU_ONLY excludes CPU-only runtimes from this probe.
            const bool runtime_available = render_accessible && ze_init && ze_driver_get &&
                ze_init(1) == 0 && ze_driver_get(&drivers, nullptr) == 0 && drivers > 0;
            if (loader) dlclose(loader);
            if (!render_accessible || !runtime_available) {
                supported = false;
                backend["state"] = "action_required";
                backend["message"] = !render_accessible
                    ? "Grant the Lemonade server account read/write access to the Intel Arc render node "
                      "in /dev/dri (render/video groups), then restart Lemonade."
                    : "Install the Intel Level Zero loader and GPU compute runtime "
                      "(libze1 and libze-intel-gpu1 on Ubuntu), then restart Lemonade.";
                backend["action"] = "https://github.com/Niko1221/Strata/blob/main/docs/INTEL_ARC.md#what-you-need";
            }
        }
#endif

        set_backend_status(def, backend, kCurrentOsUnsupportedPriority);

        auto configured_default = configured_default_backends.find(def.recipe);
        if (configured_default != configured_default_backends.end()) {
            if (def.backend == configured_default->second) {
                recipes[def.recipe]["default_backend"] = def.backend;
            }
            continue;
        }

        bool prefer_system = false;
        if (def.backend == "system") {
            if (auto* cfg = RuntimeConfig::global()) {
                prefer_system = cfg->backend_bool(
                    RuntimeConfig::recipe_to_config_section(def.recipe), "prefer_system");
            }
        }
        bool skip_as_default = (def.backend == "system" && !prefer_system);
        if (supported && !skip_as_default) {
            const std::string effective_state =
                recipes[def.recipe]["backends"][def.backend].value("state", "unsupported");
            if (effective_state == "unsupported") {
                continue;
            }
            const bool locally_installed = is_installed_state(effective_state);
            bool external_override = false;
            if (locally_installed && def.backend != "system") {
                try {
                    const std::string external_path =
                        BackendUtils::find_external_backend_binary(def.recipe, def.backend);
                    if (!external_path.empty()) {
                        std::error_code ec;
                        const fs::path resolved = utils::path_from_utf8(external_path);
                        external_override = fs::is_regular_file(resolved, ec) && !ec;
#ifndef _WIN32
                        if (external_override) {
                            external_override = (::access(resolved.c_str(), X_OK) == 0);
                        }
#endif
                    }
                } catch (...) {
                    external_override = false;
                }
            }
            const bool overrides_non_external_default =
                external_override && default_backend_external_override.count(def.recipe) == 0;
            const bool overrides_uninstalled_default =
                locally_installed && default_backend_installed.count(def.recipe) == 0 &&
                default_backend_external_override.count(def.recipe) == 0;
            if (!recipes[def.recipe].contains("default_backend") ||
                overrides_non_external_default || overrides_uninstalled_default) {
                recipes[def.recipe]["default_backend"] = def.backend;
                if (locally_installed) {
                    default_backend_installed.insert(def.recipe);
                }
                if (external_override) {
                    default_backend_external_override.insert(def.recipe);
                }
            }
        }
    }

    // Enrich each recipe entry with descriptor metadata so clients (the desktop
    // app, the docs generator) can render display names and per-recipe option
    // schemas without hardcoding them.
    int recipe_order = 0;
    for (const auto* desc : lemon::backends::all_descriptors()) {
        auto it = recipes.find(desc->recipe);
        if (it == recipes.end()) {
            ++recipe_order;
            continue;  // recipe not surfaced on this system (e.g. cloud has no support rows)
        }
        json& entry = it.value();
        entry["order"] = recipe_order++;  // descriptor registry order, for deterministic doc rendering
        entry["display_name"] = desc->display_name;
        entry["selectable_backend"] = desc->selectable_backend;
        entry["uses_ctx_size"] = desc->uses_ctx_size;
        entry["modality"] = lemon::backends::modality_display_for(*desc);
        entry["supported_modes"] = desc->supported_modes;
        entry["required_checkpoints"] = desc->required_checkpoints;
        entry["optional_checkpoints"] = desc->optional_checkpoints;
        const std::string selected_backend = entry.value("default_backend", "");
        const std::string selected_tier =
            entry["backends"].value(selected_backend, json::object()).value("tier", "");
        entry["experimental"] = !selected_backend.empty() &&
            selected_tier != backend_tier_to_string(BackendTier::Core);
        entry["web_display_name"] = desc->web_display_name.empty() ? desc->display_name : desc->web_display_name;
        entry["slot_policy"] = slot_policy_to_string(desc->slot_policy);
        // Machine-independent support matrix (OS + device families + friendly
        // device summary per backend), straight from the descriptor.
        json support = json::array();
        for (const auto& row : desc->support) {
            json devices = json::array();
            for (const auto& [device, families] : row.devices) {
                devices.push_back({{"device", device},
                                   {"families", std::vector<std::string>(families.begin(), families.end())}});
            }
            support.push_back({
                {"backend", row.backend},
                {"tier", backend_tier_to_string(row.tier)},
                {"format", backend_format_to_string(row.format)},
                {"os", std::vector<std::string>(row.supported_os.begin(), row.supported_os.end())},
                {"devices", devices},
                {"device_summary", row.device_summary},
            });
        }
        entry["support"] = support;
        json options = json::array();
        for (const auto& opt : desc->options) {
            json o = {
                {"name", opt.name},
                {"cli_flag", opt.cli_flag},
                {"default", opt.default_value},
                {"type_name", opt.type_name},
                {"help", opt.help},
                {"group", opt.group},
                {"user_configurable", opt.user_configurable},
            };
            options.push_back(o);
        }
        entry["options"] = options;
    }

    return recipes;
}

SystemInfo::SupportedBackendsResult SystemInfo::get_supported_backends(const std::string& recipe) {
    SupportedBackendsResult result;
    json system_info = SystemInfoCache::get_system_info_with_cache();

    if (!system_info.contains("recipes") || !system_info["recipes"].contains(recipe)) {
        result.not_supported_error = "Recipe '" + recipe + "' not found";
        return result;
    }

    const auto& recipe_info = system_info["recipes"][recipe];
    if (!recipe_info.contains("backends")) {
        result.not_supported_error = "No backends found for recipe '" + recipe + "'";
        return result;
    }

    // If a default_backend is specified, add it first (if supported)
    std::string default_backend;
    if (recipe_info.contains("default_backend")) {
        default_backend = recipe_info["default_backend"].get<std::string>();
        if (recipe_info["backends"].contains(default_backend)) {
            const auto& backend = recipe_info["backends"][default_backend];
            std::string state = backend.value("state", "unsupported");
            if (state != "unsupported") {
                result.backends.push_back(default_backend);
            }
        }
    }

    // Collect remaining supported backends and capture first error (in preference order from RECIPE_DEFS)
    for (const auto& def : recipe_defs()) {
        if (def.recipe == recipe) {
            // Skip the default_backend since we already added it
            if (def.backend == default_backend) {
                continue;
            }

            if (recipe_info["backends"].contains(def.backend)) {
                const auto& backend = recipe_info["backends"][def.backend];
                std::string state = backend.value("state", "unsupported");
                if (state != "unsupported") {
                    result.backends.push_back(def.backend);
                } else if (result.not_supported_error.empty() && backend.contains("message")) {
                    // Capture first error encountered (in preference order)
                    result.not_supported_error = backend["message"].get<std::string>();
                }
            }
        }
    }

    // If no backends supported and no specific error, provide generic message
    if (result.backends.empty() && result.not_supported_error.empty()) {
        result.not_supported_error = "No supported backend found for recipe '" + recipe + "'";
    }

    return result;
}

std::string SystemInfo::check_recipe_supported(const std::string& recipe) {
    // A backend whose descriptor declares no support rows has no local
    // hardware/OS gating (e.g. cloud offload): availability is determined at
    // runtime (provider creds via the CloudProviderRegistry / API key).
    const auto* desc = lemon::backends::descriptor_for(recipe);
    if (desc && desc->support.empty()) {
        return "";
    }
    auto result = get_supported_backends(recipe);
    return result.backends.empty() ? result.not_supported_error : "";
}

bool SystemInfo::refresh_container_setup(json& recipes) {
    bool cleared = false;
    std::optional<std::optional<utils::SetupReport>> container_setup;
    for (auto& [recipe, info] : recipes.items()) {
        const auto* desc = lemon::backends::descriptor_for(recipe);
        if (!desc || desc->containers.empty() || !info.contains("backends")) {
            continue;
        }
        for (auto& [backend, status] : info["backends"].items()) {
            const std::string state = status.value("state", "unsupported");
            if (!desc->container_for(backend) || state == "unsupported") {
                continue;
            }
            if (!container_setup) container_setup = backends::container_setup_failure();
            const auto failure = backends::container_setup_failure(recipe, backend, *container_setup);
            if (!mark_container_setup(status, failure) && state == "action_required") {
                cleared = true;
            }
        }
    }
    return cleared;
}

bool SystemInfo::is_backend_installed(const std::string& recipe, const std::string& backend) {
    const auto* desc = backends::descriptor_for(recipe);
    if (!desc) return false;
    const std::string current_os = get_current_os();
    const bool runs_here = std::any_of(desc->support.begin(), desc->support.end(),
                                       [&](const BackendSupport& row) {
                                           return row.backend == backend &&
                                                  row.supported_os.count(current_os) > 0;
                                       });
    std::string ignored;
    return runs_here && is_recipe_installed(recipe, backend, ignored);
}

std::string SystemInfo::check_guest_backend_installed(const std::string& recipe,
                                                      const json& system_info) {
    if (!system_info.contains("recipes") || !system_info["recipes"].contains(recipe)) {
        return "";
    }
    const json backends = system_info["recipes"][recipe].value("backends", json::object());

    std::string guest_backend;
    for (const auto& [name, info] : backends.items()) {
        const std::string state = info.value("state", "unsupported");
        if (state == "unsupported") {
            continue;
        }
        if (info.value("tier", "") == backend_tier_to_string(BackendTier::Core)) {
            return "";
        }
        if (is_installed_state(state)) {
            return "";
        }
        if (guest_backend.empty()) {
            guest_backend = recipe + ":" + name;
        }
    }
    if (guest_backend.empty()) {
        return "";
    }
    return "This model requires an installed experimental or guest backend. "
           "Install a compatible backend, for example with `lemonade backends install " +
           guest_backend + "`, to use this model.";
}

std::vector<SystemInfo::RecipeStatus> SystemInfo::get_all_recipe_statuses() {
    std::vector<RecipeStatus> statuses;
    json system_info = SystemInfoCache::get_system_info_with_cache();

    if (!system_info.contains("recipes") || !system_info["recipes"].is_object()) {
        return statuses;
    }

    const auto& recipes = system_info["recipes"];
    for (auto& [recipe_name, recipe_info] : recipes.items()) {
        std::vector<BackendStatus> backends;

        if (recipe_info.contains("backends") && recipe_info["backends"].is_object()) {
            // Iterate in preference order (from RECIPE_DEFS table)
            for (const auto& def : recipe_defs()) {
                if (def.recipe != recipe_name) continue;

                if (!recipe_info["backends"].contains(def.backend)) continue;

                // A backend with a support row per OS still has one status.
                if (std::any_of(backends.begin(), backends.end(), [&](const BackendStatus& b) {
                        return b.name == def.backend;
                    })) {
                    continue;
                }

                const auto& backend_info = recipe_info["backends"][def.backend];
                std::string state = backend_info.value("state", "unsupported");
                std::string version = backend_info.value("version", "");
                std::string message = backend_info.value("message", "");
                std::string action = backend_info.value("action", "");
                backends.push_back({def.backend, state, version, message, action});
            }
        }

        statuses.push_back({recipe_name, backends});
    }

    return statuses;
}

// Helper to read version from a version.txt file
static std::string read_version_file(const fs::path& version_file) {
    if (fs::exists(version_file)) {
        std::ifstream file(version_file);
        if (file.is_open()) {
            std::string version;
            std::getline(file, version);
            file.close();
            // Trim whitespace
            size_t start = version.find_first_not_of(" \t\n\r");
            size_t end = version.find_last_not_of(" \t\n\r");
            if (start != std::string::npos && end != std::string::npos) {
                return version.substr(start, end - start + 1);
            }
        }
    }
    return "unknown";
}

// Map a CUDA Compute Capability "MAJOR.MINOR" string (as reported by nvidia-smi
// --query-gpu=compute_cap) to the sm_XX token used in llamacpp-cuda release filenames.
// Returns empty if the value cannot be parsed.
static std::string compute_cap_to_sm(const std::string& compute_cap) {
    return system_info_detail::compute_cap_to_sm(compute_cap);
}

// Helper to identify CUDA Compute Capability from a marketing GPU name.
// Returns an sm_XX token (e.g. "sm_86") when the model can be inferred, or an
// empty string otherwise. This is the fallback path used when nvidia-smi
// compute_cap is not available; it intentionally only covers GPUs for which
// the llamacpp-cuda backend ships binaries (CUDA_SUPPORTED_ARCHS).
//
// IMPORTANT: nvidia-smi compute_cap is preferred — only extend this table for
// GPUs that are confirmed to have a supported sm_XX binary.
std::string identify_cuda_arch_from_name(const std::string& device_name) {
    return system_info_detail::identify_cuda_arch_from_name(device_name);
}

// Helper to identify ROCm architecture from GPU name.
std::string identify_rocm_arch_from_name(const std::string& device_name) {
    std::string device_lower = device_name;
    std::transform(device_lower.begin(), device_lower.end(), device_lower.begin(), ::tolower);

    std::smatch gfx_match;
    // Match 3- or 4-digit gfx tokens; the trailing nibble can be hex (e.g. gfx90a).
    if (std::regex_search(device_lower, gfx_match, std::regex(R"((gfx[0-9a-f]{3,4}))"))) {
        return gfx_match[1].str();
    }

    // Linux will pass the ISA from KFD, transform it to what the rest of lemonade expects
    if (!device_lower.empty() &&
        std::all_of(device_lower.begin(), device_lower.end(), ::isdigit)) {
        std::string arch = system_info_detail::gfx_target_version_to_arch(device_lower);
        if (arch.empty()) {
            throw std::runtime_error(
                "Failed to parse gfx_target_version '" + device_lower + "'");
        }
        return arch;
    }

    if (device_lower.find("radeon") == std::string::npos &&
        device_lower.find("amd") == std::string::npos) {
        return "";
    }

    if (device_lower.find("8050s") != std::string::npos ||
        device_lower.find("8060s") != std::string::npos ||
        device_lower.find("8065s") != std::string::npos ||
        device_lower.find("device 1586") != std::string::npos) {
        return "gfx1151";
    }

    if (device_lower.find("880m") != std::string::npos ||
        device_lower.find("890m") != std::string::npos) {
        return "gfx1150";
    }

    if (device_lower.find("840m") != std::string::npos ||
        device_lower.find("860m") != std::string::npos) {
        return "gfx1152";
    }

    if (device_lower.find("r9700") != std::string::npos ||
        device_lower.find("9060") != std::string::npos ||
        device_lower.find("9070") != std::string::npos) {
        return "gfx120X";
    }

    // "7600" alone is not product-specific enough: it also matches names like
    // "AMD Radeon HD 7600M Series" (a GCN1 card from 2012, not RDNA3). Match
    // the actual product family instead.
    if (device_lower.find("rx 7600") != std::string::npos ||
        device_lower.find("rx7600") != std::string::npos ||
        device_lower.find("pro w7600") != std::string::npos ||
        device_lower.find("7700") != std::string::npos ||
        device_lower.find("7800") != std::string::npos ||
        device_lower.find("7900") != std::string::npos ||
        device_lower.find("v710") != std::string::npos) {
        return "gfx110X";
    }

	// AMD RDNA2 dGPUs (RX 6000 series) → gfx103X
    if (device_lower.find("6950") != std::string::npos ||
        device_lower.find("6900") != std::string::npos ||
        device_lower.find("6800") != std::string::npos ||
        device_lower.find("6750") != std::string::npos ||
        device_lower.find("6700") != std::string::npos ||
        device_lower.find("6650") != std::string::npos ||
        device_lower.find("6600") != std::string::npos ||
        device_lower.find("6500") != std::string::npos) {
        return "gfx103X";
    }

    return "";
}

// Linux: identify NPU architecture from sysfs accel subsystem
// Checks /sys/class/accel/*/device/driver for amdxdna, then reads number of columns
// If amdxdna not loaded, fall back to PCI device IDs
static system_info_detail::NpuDetection identify_npu_arch_linux() {
    system_info_detail::NpuDetection detection;
#ifdef __linux__
    detection = system_info_detail::detect_npu_arch_linux(
        "/sys/class/accel", "/dev/accel", "/sys/bus/pci/devices", [](const fs::path& device) {
            system_info_detail::NpuOpenResult result;
            int fd = open(device.c_str(), O_RDWR);
            if (fd < 0) {
                result.open_errno = errno;
                return result;
            }
            amdxdna_drm_query_aie_metadata query_aie_metadata = {};
            amdxdna_drm_get_info get_info = {
                .param = DRM_AMDXDNA_QUERY_AIE_METADATA,
                .buffer_size = sizeof(amdxdna_drm_query_aie_metadata),
                .buffer = (unsigned long)&query_aie_metadata,
            };
            ioctl(fd, DRM_IOCTL_AMDXDNA_GET_INFO, &get_info);
            close(fd);
            result.cols = query_aie_metadata.cols;
            return result;
        });
    if (!detection.family.empty()) {
        return detection;
    }
    if (detection.access_denied) {
        const std::string& accel_dev = detection.denied_device;
        const bool eperm = detection.access_errno == EPERM;
        LOG(WARNING, "SystemInfo") << "AMD NPU found at " << accel_dev
            << " but it cannot be opened (" << (eperm ? "operation not permitted" : "permission denied") << "). "
            << (eperm
                ? "This usually means a container device policy blocked it; pass it with "
                  "--device=" + accel_dev + " instead of a volume mount."
                : "Add this user to the group owning the device (in Docker: --group-add "
                  "<GID from stat -c %g " + accel_dev + ">).")
            << " See https://lemonade-server.ai/docs/guide/install/docker/" << std::endl;
    }
    for (const auto& accel_dev : detection.missing_devices) {
        LOG(WARNING, "SystemInfo") << "AMD NPU listed in sysfs but " << accel_dev
            << " is missing; in a container, pass it with --device=" << accel_dev << "."
            << " See https://lemonade-server.ai/docs/guide/install/docker/" << std::endl;
    }
#endif
    return detection;
}

// Check if kernel has CWSR fix for Strix Halo by looking for cwsr_size/ctl_stack_size in sysfs
// The kernel fix exports these properties; older kernels don't have them
bool needs_gfx1151_cwsr_fix() {
    std::string kfd_path = "/sys/class/kfd/kfd/topology/nodes";

    if (!fs::exists(kfd_path))
        return false;

    for (const auto& node_entry : fs::directory_iterator(kfd_path)) {
        if (!node_entry.is_directory()) continue;

        std::string properties_file = node_entry.path().string() + "/properties";
        if (!fs::exists(properties_file)) continue;

        std::ifstream props(properties_file);
        if (!props.is_open())
            continue;

        bool is_gfx1151 = false;
        bool has_cwsr_size = false;
        bool has_ctl_stack_size = false;

        std::string line;
        while (std::getline(props, line)) {
            if (line.find("gfx_target_version") == 0) {
                std::string value = line.substr(line.find(" ") + 1);
                value.erase(value.find_last_not_of(" \t\n\r") + 1);
                if (value == "110501") {
                    is_gfx1151 = true;
                }
            }

            if (line.find("cwsr_size") == 0)
                has_cwsr_size = true;
            if (line.find("ctl_stack_size") == 0)
                has_ctl_stack_size = true;
        }

        if (is_gfx1151) {
            return !has_cwsr_size || !has_ctl_stack_size;
        }
    }

    return false;
}

std::string hip_visible_device(const std::string& recipe, const std::string& backend) {
    return system_info_detail::hip_visible_device(
        "/sys/class/kfd/kfd/topology/nodes", [&](const std::string& arch) {
            return SystemInfo::backend_supports_arch(recipe, backend, arch);
        });
}

std::string kfd_gpu_properties(const std::string& arch) {
    return system_info_detail::kfd_gpu_properties("/sys/class/kfd/kfd/topology/nodes", arch);
}

// Identify NPU architecture by checking for known hardware
// Windows: PCI device ID via WMI; Linux: amdxdna driver in sysfs accel subsystem
// Returns the NPU family (e.g., "XDNA2") or empty string if no NPU found
// This is the single source of truth for NPU family detection
static system_info_detail::NpuDetection detect_npu() {
    system_info_detail::NpuDetection detection;
#ifdef _WIN32
    wmi::WMIConnection wmi_conn;
    if (!wmi_conn.is_valid()) {
        return detection;
    }

    // XDNA2 NPU: AMD vendor 1022, device 17F0
    bool found_xdna2 = false;
    wmi_conn.query(
        L"SELECT PNPDeviceID FROM Win32_PnPEntity WHERE PNPDeviceID LIKE '%VEN_1022&DEV_17F0%'",
        [&found_xdna2](IWbemClassObject* pObj) {
            found_xdna2 = true;
        });

    if (found_xdna2) {
        detection.family = "XDNA2";
    }
#else
    detection = identify_npu_arch_linux();
#endif

    // Future: Add XDNA3, XDNA4, etc. with their PCI device IDs

    return detection;
}

std::string identify_npu_arch() {
    return detect_npu().family;
}

namespace {
    // Per-thread arch override consumed by get_rocm_arch(). Empty = probe hardware.
    thread_local std::string g_rocm_arch_override;
}

void SystemInfo::set_rocm_arch_override(const std::string& arch) {
    g_rocm_arch_override = arch;
}

std::string SystemInfo::rocm_asset_family(const std::string& arch) {
    static const json families = []() -> json {
        try {
            std::string config_path = utils::get_resource_path("resources/backend_versions.json");
            std::ifstream file(config_path);
            if (!file.is_open()) {
                return json::object();
            }
            return json::parse(file).value("rocm_asset_families", json::object());
        } catch (...) {
            return json::object();
        }
    }();

    // An ISA absent from the map (e.g. gfx908/gfx90a, which ship individually)
    // is used verbatim, as are family inputs already in family form.
    if (auto it = families.find(arch); it != families.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return arch;
}

std::string SystemInfo::select_rocm_arch(const json& amd_gpu_devices) {
    if (!amd_gpu_devices.is_array()) {
        return "";
    }
    // The device array is iGPU-first, so taking the first supported match would pick the
    // APU on a hybrid host. Prefer a discrete GPU; fall back to integrated.
    std::string integrated_fallback;
    for (const auto& gpu : amd_gpu_devices) {
        if (!gpu.value("available", false)) {
            continue;
        }
        // The "family" field is identify_rocm_arch_from_name(name) captured at
        // detection time; fall back to re-deriving from the name if it is absent.
        std::string arch = gpu.value("family", "");
        if (arch.empty()) {
            arch = identify_rocm_arch_from_name(gpu.value("name", ""));
        }
        if (arch.empty()) {
            continue;
        }
        if (gpu.value("integrated", false)) {
            if (integrated_fallback.empty()) {
                integrated_fallback = arch;
            }
            continue;
        }
        return arch;  // discrete GPU wins
    }
    return integrated_fallback;  // empty if no supported AMD GPU found
}

std::string SystemInfo::get_rocm_arch() {
    if (!g_rocm_arch_override.empty()) {
        return g_rocm_arch_override;
    }
    try {
        // Use cached system info to avoid re-detecting GPUs
        json system_info = SystemInfoCache::get_system_info_with_cache();

        if (!system_info.contains("devices")) {
            return "";
        }

        const auto& devices = system_info["devices"];
        if (devices.contains("amd_gpu")) {
            return select_rocm_arch(devices["amd_gpu"]);
        }
    } catch (...) {
        // Detection failed
    }

    return "";  // No supported architecture found
}

static std::string cuda_arch_from_gpu_json(const json& gpu) {
    std::string family = gpu.value("family", "");
    if (!family.empty()) {
        return CUDA_SUPPORTED_ARCHS.count(family) ? family : "";
    }

    std::string name = gpu.value("name", "");
    if (!name.empty()) {
        std::string name_arch = identify_cuda_arch_from_name(name);
        if (!name_arch.empty() && CUDA_SUPPORTED_ARCHS.count(name_arch)) {
            return name_arch;
        }
    }

    return "";
}

static std::string select_cuda_arch_from_devices(const json& gpus, bool allow_mixed) {
    std::vector<std::string> archs;
    for (const auto& gpu : gpus) {
        if (gpu.value("available", false)) archs.push_back(cuda_arch_from_gpu_json(gpu));
    }
    return system_info_detail::select_cuda_asset_arch(archs, allow_mixed);
}

std::string SystemInfo::get_cuda_arch(bool allow_mixed) {
    // Other CUDA backends still use the highest supported single SM. Only
    // llama.cpp releases that actually publish sm_all opt into mixed SMs.
    try {
        json system_info = SystemInfoCache::get_system_info_with_cache();

        if (!system_info.contains("devices")) {
            return "";
        }

        const auto& devices = system_info["devices"];

        if (!devices.contains("nvidia_gpu") || !devices["nvidia_gpu"].is_array()) {
            return "";
        }

        return select_cuda_arch_from_devices(devices["nvidia_gpu"], allow_mixed);
    } catch (...) {
        // Detection failed
    }

    return "";
}

std::string SystemInfo::get_llamacpp_cuda_arch(const std::string& version) {
    return get_cuda_arch(system_info_detail::llamacpp_cuda_has_sm_all(version));
}

std::vector<int> SystemInfo::get_cuda_device_indices_for_arch(const std::string& arch) {
    std::vector<int> indices;
    if (arch.empty()) {
        return indices;
    }

    try {
        json system_info = SystemInfoCache::get_system_info_with_cache();
        if (!system_info.contains("devices")) {
            return indices;
        }

        const auto& devices = system_info["devices"];
        if (!devices.contains("nvidia_gpu") || !devices["nvidia_gpu"].is_array()) {
            return indices;
        }

        int ordinal = 0;
        for (const auto& gpu : devices["nvidia_gpu"]) {
            if (!gpu.value("available", false)) {
                ordinal++;
                continue;
            }

            if (system_info_detail::cuda_asset_covers_arch(arch, cuda_arch_from_gpu_json(gpu))) {
                int index = gpu.value("index", -1);
                if (index < 0) {
                    index = ordinal;
                }
                indices.push_back(index);
            }
            ordinal++;
        }
    } catch (...) {
        indices.clear();
    }

    return indices;
}

std::string SystemInfo::get_cuda_visible_devices_for_arch(const std::string& arch,
                                                          bool require_safe_mask) {
    if (arch.empty()) return "";

    // Preserve native enumeration when all GPUs can run the installed asset.
    // In particular, avoid UUID masks on all-compatible RTX 50 hosts.
    std::vector<std::pair<std::string, std::string>> gpu_ids;
    try {
        json system_info = SystemInfoCache::get_system_info_with_cache();
        if (!system_info.contains("devices")) return "";
        const auto& devices = system_info["devices"];
        if (!devices.contains("nvidia_gpu") || !devices["nvidia_gpu"].is_array()) return "";

        for (const auto& gpu : devices["nvidia_gpu"]) {
            if (!gpu.value("available", false)) continue;
            gpu_ids.emplace_back(cuda_arch_from_gpu_json(gpu), gpu.value("uuid", ""));
        }
    } catch (...) {
        return "";
    }

    const auto mask = system_info_detail::cuda_visibility_for_asset(arch, gpu_ids);
    if (!mask && require_safe_mask) {
        throw std::runtime_error("Cannot safely expose GPUs compatible with installed llama.cpp CUDA asset " +
                                 arch + "; update the CUDA backend or select a compatible device explicitly");
    }
    return mask.value_or("");
}

bool SystemInfo::get_has_igpu() {
    // Detect at runtime using OS-level iGPU detection
    // Linux: checks for absence of board_info in sysfs (iGPUs don't have it)
    // Windows: checks GPU name against discrete GPU keywords
    try {
        auto sys_info = create_system_info();
        GPUInfo igpu = sys_info->get_amd_igpu_device();
        return igpu.available;
    } catch (...) {
        // Detection failed
    }

    return false;  // No iGPU detected
}

// ============================================================================
// Factory function
// ============================================================================

std::unique_ptr<SystemInfo> create_system_info() {
    #ifdef _WIN32
    return std::make_unique<WindowsSystemInfo>();
    #elif __linux__
    return std::make_unique<LinuxSystemInfo>();
    #elif __APPLE__
    return std::make_unique<MacOSSystemInfo>();
    #else
    throw std::runtime_error("Unsupported operating system");
    #endif
}

// ============================================================================
// NVIDIA detection helper
// ============================================================================

struct NvidiaSmiGpuInfo {
    int index = -1;
    std::string uuid;          // e.g. "GPU-..."
    std::string pci_bus_id;
    std::string name;
    std::string compute_cap;   // e.g. "8.6"
    std::string driver_version;
    double vram_gb = 0.0;
    double vram_used_gb = -1.0;
};

// Query nvidia-smi for all GPUs. Returns one entry per GPU or an empty vector
// if nvidia-smi is not available (e.g. drivers not installed).
// Uses: nvidia-smi --query-gpu=index,uuid,name,compute_cap,driver_version,memory.total,memory.used,pci.bus_id
//                  --format=csv,noheader,nounits
static std::vector<NvidiaSmiGpuInfo> query_nvidia_smi() {
    std::vector<NvidiaSmiGpuInfo> result;
    std::string output;

#ifdef _WIN32
    int rc = lemon::utils::ProcessManager::run_command(
        "nvidia-smi --query-gpu=index,uuid,name,compute_cap,driver_version,memory.total,memory.used,pci.bus_id "
        "--format=csv,noheader,nounits 2>NUL",
        output, 10);
    if (rc != 0 || output.empty()) return result;
#else
    static const char* smi_query =
        " --query-gpu=index,uuid,name,compute_cap,driver_version,memory.total,memory.used,pci.bus_id"
        " --format=csv,noheader,nounits 2>/dev/null";
    for (const char* smi : {"nvidia-smi", "/usr/bin/nvidia-smi"}) {
        std::string cmd = std::string(smi) + smi_query;
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) continue;
        std::string candidate;
        char buffer[512];
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr) candidate += buffer;
        int rc = pclose(pipe);
        if (rc == 0 && !candidate.empty()) {
            output = candidate;
            break;
        }
    }
    if (output.empty()) return result;
#endif

    auto trim = [](std::string s) -> std::string {
        size_t start = s.find_first_not_of(" \t\r\n");
        size_t end   = s.find_last_not_of(" \t\r\n");
        return (start == std::string::npos) ? "" : s.substr(start, end - start + 1);
    };

    std::istringstream ss(output);
    std::string line;
    while (std::getline(ss, line)) {
        line = trim(line);
        if (line.empty()) continue;

        // The five fields after name cannot contain commas, while GPU names can.
        // Splitting those fields from the right preserves names containing commas.
        std::string remaining = line;
        std::vector<std::string> tail;
        for (int i = 0; i < 5; i++) {
            size_t pos = remaining.rfind(", ");
            if (pos == std::string::npos) break;
            tail.insert(tail.begin(), trim(remaining.substr(pos + 2)));
            remaining = remaining.substr(0, pos);
        }
        if (tail.size() != 5) continue;

        NvidiaSmiGpuInfo info;
        size_t first_comma = remaining.find(", ");
        size_t second_comma = first_comma == std::string::npos
            ? std::string::npos
            : remaining.find(", ", first_comma + 2);

        if (first_comma != std::string::npos && second_comma != std::string::npos) {
            try {
                info.index = std::stoi(trim(remaining.substr(0, first_comma)));
            } catch (...) {
                info.index = static_cast<int>(result.size());
            }
            info.uuid = trim(remaining.substr(first_comma + 2, second_comma - first_comma - 2));
            info.name = trim(remaining.substr(second_comma + 2));
        } else if (first_comma != std::string::npos) {
            try {
                info.index = std::stoi(trim(remaining.substr(0, first_comma)));
            } catch (...) {
                info.index = static_cast<int>(result.size());
            }
            info.name = trim(remaining.substr(first_comma + 2));
        } else {
            info.index = static_cast<int>(result.size());
            info.name = trim(remaining);
        }
        info.compute_cap    = tail[0];
        info.driver_version = tail[1];
        info.pci_bus_id     = tail[4];
        try {
            double mem_mb = std::stod(tail[2]);
            info.vram_gb = mem_mb / 1024.0;
        } catch (...) {}
        try {
            double used_mb = std::stod(tail[3]);
            info.vram_used_gb = used_mb / 1024.0;
        } catch (...) {}
        result.push_back(info);
    }
    return result;
}

#ifdef __linux__
// Query GPU info via NVML (libnvidia-ml.so.1) using dlopen so no link-time
// dependency is required.  NVML communicates with the NVIDIA kernel module
// through /dev/nvidiactl (allowed by the snap opengl interface) rather than
// through /proc/driver/nvidia/, making it the correct fallback when nvidia-smi
// fails due to AppArmor restrictions in snap strict confinement.
static std::vector<NvidiaSmiGpuInfo> query_nvidia_nvml() {
    std::vector<NvidiaSmiGpuInfo> result;
    for (const auto& device : query_nvidia_nvml_devices(false)) {
        if (device.name.empty()) continue;
        NvidiaSmiGpuInfo info;
        info.index = device.index;
        info.uuid = device.uuid;
        info.pci_bus_id = device.pci_bus_id;
        info.name = device.name;
        info.compute_cap = device.compute_cap;
        info.driver_version = device.driver_version;
        if (device.vram_total_gb >= 0.0) info.vram_gb = device.vram_total_gb;
        info.vram_used_gb = device.vram_used_gb;
        result.push_back(info);
    }
    return result;
}
#endif

// ============================================================================
// Windows implementation
// ============================================================================

#ifdef _WIN32

// HIP's device order on Windows comes from the driver and is not visible through
// WMI, so ask HIP itself through lemonade-hip-probe.exe (src/cpp/hip_probe), which
// ships beside the server executable. Without it, AMD GPUs get no hip_index.
// The result is fixed per boot.
static const std::vector<system_info_detail::HipProbeDevice>& hip_probe_devices() {
    static std::once_flag once;
    static std::vector<system_info_detail::HipProbeDevice> devices;
    std::call_once(once, [] {
        wchar_t path[MAX_PATH] = {0};
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) return;
        const fs::path probe = fs::path(path).parent_path() / L"lemonade-hip-probe.exe";
        std::error_code ec;
        if (!fs::is_regular_file(probe, ec)) {
            LOG(DEBUG, "SystemInfo") << "HIP probe not found: " << utils::path_to_utf8(probe) << std::endl;
            return;
        }
        std::string output;
        try {
            const int rc = utils::ProcessManager::run_process_with_output(
                utils::path_to_utf8(probe), {},
                [&output](const std::string& line) { output += line + "\n"; return true; },
                "", 30, /*capture_stderr=*/false);
            if (rc == 0) {
                devices = system_info_detail::parse_hip_probe_output(output);
            } else {
                LOG(DEBUG, "SystemInfo") << "HIP probe exited with " << rc << std::endl;
            }
        } catch (const std::exception& e) {
            LOG(DEBUG, "SystemInfo") << "HIP probe failed: " << e.what() << std::endl;
        }
    });
    return devices;
}

WindowsSystemInfo::WindowsSystemInfo() {
    // COM initialization handled by WMIConnection
}

// Read CPU brand string, physical core count, and logical processor count in one pass.
static WindowsSystemInfo::CpuHardware read_cpu_hardware() {
    WindowsSystemInfo::CpuHardware hw;

    // Brand string via CPUID leaves 0x80000002-4
    char brand[49] = {};
    int cpui[4] = {};
    for (int leaf = 0x80000002; leaf <= 0x80000004; ++leaf) {
        __cpuid(cpui, leaf);
        memcpy(brand + (leaf - 0x80000002) * 16, cpui, 16);
    }
    brand[48] = '\0';
    hw.brand = brand;
    size_t start = hw.brand.find_first_not_of(" \t");
    size_t end   = hw.brand.find_last_not_of(" \t");
    if (start != std::string::npos) {
        hw.brand = hw.brand.substr(start, end - start + 1);
    }

    // Logical processor count
    SYSTEM_INFO si = {};
    GetSystemInfo(&si);
    hw.logical = static_cast<int>(si.dwNumberOfProcessors);

    // Physical core count
    DWORD buf_size = 0;
    GetLogicalProcessorInformation(NULL, &buf_size);
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> lpi_buf(
        buf_size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
    if (GetLogicalProcessorInformation(lpi_buf.data(), &buf_size)) {
        for (const auto& entry : lpi_buf) {
            if (entry.Relationship == RelationProcessorCore) {
                ++hw.physical;
            }
        }
    }

    return hw;
}

CPUInfo WindowsSystemInfo::get_cpu_device() {
    CPUInfo cpu;
    auto hw = read_cpu_hardware();
    cpu.name    = hw.brand;
    cpu.threads = hw.logical;
    cpu.cores   = hw.physical;
    cpu.available = !cpu.name.empty();
    if (!cpu.available) {
        cpu.error = "No CPU information found";
    }
    return cpu;
}

GPUInfo WindowsSystemInfo::get_amd_igpu_device() {
    auto gpus = detect_amd_gpus("integrated");
    if (!gpus.empty()) {
        return gpus[0];
    }

    GPUInfo gpu;
    gpu.available = false;
    gpu.error = "No AMD integrated GPU found";
    return gpu;
}

std::vector<GPUInfo> WindowsSystemInfo::get_amd_dgpu_devices() {
    return detect_amd_gpus("discrete");
}

std::vector<GPUInfo> WindowsSystemInfo::get_nvidia_gpu_devices() {
    std::vector<GPUInfo> gpus;

    // Primary: nvidia-smi gives us name, compute capability, driver version, and VRAM
    // in one query. This is more reliable than WMI for compute capability.
    auto smi_gpus = query_nvidia_smi();
    if (!smi_gpus.empty()) {
        for (const auto& smi : smi_gpus) {
            GPUInfo gpu;
            gpu.index              = smi.index;
            gpu.uuid               = smi.uuid;
            gpu.pci_bus_id         = smi.pci_bus_id;
            gpu.name               = smi.name;
            gpu.available          = true;
            gpu.compute_capability = smi.compute_cap;
            gpu.driver_version     = smi.driver_version;
            gpu.vram_gb            = smi.vram_gb;
            gpu.vram_used_gb       = smi.vram_used_gb;
            gpus.push_back(gpu);
        }
        return gpus;
    }

    // Fallback: WMI (for systems where nvidia-smi is not in PATH)
    wmi::WMIConnection wmi;
    if (!wmi.is_valid()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "Failed to connect to WMI";
        gpus.push_back(gpu);
        return gpus;
    }

    wmi.query(L"SELECT * FROM Win32_VideoController", [&gpus, this](IWbemClassObject* pObj) {
        std::string name = wmi::get_property_string(pObj, L"Name");

        if (name.find("NVIDIA") != std::string::npos) {
            std::string name_lower = name;
            std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);

            bool is_discrete = true;
            for (const auto& keyword : NVIDIA_DISCRETE_GPU_KEYWORDS) {
                if (name_lower.find(keyword) != std::string::npos) {
                    is_discrete = true;
                    break;
                }
            }

            if (is_discrete) {
                GPUInfo gpu;
                gpu.name = name;
                gpu.available = true;

                std::string driver_version = get_driver_version("NVIDIA");
                if (driver_version.empty()) {
                    driver_version = wmi::get_property_string(pObj, L"DriverVersion");
                }
                gpu.driver_version = driver_version.empty()
                    ? "Unknown"
                    : system_info_detail::nvidia_driver_version_from_windows(driver_version);

                gpu.vram_gb = get_gpu_vram_dxdiag(name);
                if (gpu.vram_gb == 0.0) {
                    gpu.vram_gb = get_nvidia_vram_smi();
                }

                gpus.push_back(gpu);
            }
        }
    });

    // Without the NVIDIA driver, Windows binds the Microsoft Basic Display Adapter,
    // so the card is only recognizable by its PCI vendor ID.
    if (gpus.empty()) {
        wmi.query(
            L"SELECT PNPDeviceID FROM Win32_PnPEntity "
            L"WHERE PNPDeviceID LIKE '%VEN_10DE%' AND PNPClass = 'Display'",
            [&gpus](IWbemClassObject* pObj) {
                std::string pnp_id = wmi::get_property_string(pObj, L"PNPDeviceID");
                std::string device_id;
                size_t dev_pos = pnp_id.find("DEV_");
                if (dev_pos != std::string::npos) {
                    device_id = pnp_id.substr(dev_pos + 4, 4);
                }

                GPUInfo gpu;
                gpu.name = device_id.empty() ? "NVIDIA GPU" : "NVIDIA GPU [" + device_id + "]";
                gpu.available = true;
                gpu.driver_missing = true;
                gpu.driver_version = "Unknown";
                gpus.push_back(gpu);
            });
    }

    if (gpus.empty()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "No NVIDIA discrete GPU found";
        gpus.push_back(gpu);
    }

    return gpus;
}

NPUInfo WindowsSystemInfo::get_npu_device() {
    NPUInfo npu;
    npu.name = "AMD NPU";
    npu.available = false;

    // Check for XDNA NPU hardware via PCI device ID
    std::string npu_arch = identify_npu_arch();
    if (npu_arch.empty()) {
        npu.error = "No XDNA NPU hardware detected";
        return npu;
    }

    // Check for NPU driver
    std::string driver_version = get_driver_version("NPU Compute Accelerator Device");
    if (!driver_version.empty()) {
        npu.available = true;
    } else {
        npu.error = "NPU hardware found but driver not installed";
    }

    return npu;
}

// Use PCI identity for discrete GPUs: identical cards can share a DXGI name.
// Keep the existing name/sole-adapter fallback for integrated GPUs only.
static bool query_dxgi_amd_memory(const std::string& name,
                                  double& dedicated_gb, double& shared_gb,
                                  double& dedicated_used_gb, double& shared_used_gb,
                                  const std::string& pci_bus_id = {},
                                  std::string* hal_identity = nullptr) {
    dedicated_used_gb = -1.0;
    shared_used_gb = -1.0;
    if (hal_identity) hal_identity->clear();
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

    const windows_adapter_detail::D3dkmtLibrary d3dkmt;
    std::vector<DXGI_ADAPTER_DESC1> amd_adapters;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x1002 &&
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
            d3dkmt.runs_gpu_work(desc.AdapterLuid)) {
            amd_adapters.push_back(desc);
        }
    }

    const DXGI_ADAPTER_DESC1* match = nullptr;
    bool unique_match = false;
    if (!pci_bus_id.empty()) {
        for (const auto& desc : amd_adapters) {
            D3DKMT_ADAPTERADDRESS address{};
            if (!d3dkmt.adapter_address(desc.AdapterLuid, address) ||
                system_info_detail::pci_bus_id(0, address.BusNumber, address.DeviceNumber,
                                               address.FunctionNumber) != pci_bus_id)
                continue;
            if (match) return false;
            match = &desc;
        }
        unique_match = (match != nullptr);
    } else {
        size_t name_matches = 0;
        for (const auto& desc : amd_adapters) {
            if (wmi::wstring_to_string(desc.Description) == name) {
                if (!match) match = &desc;
                ++name_matches;
            }
        }
        unique_match = (name_matches == 1);
        if (!match && amd_adapters.size() == 1) {
            match = &amd_adapters.front();
        }
    }
    if (!match) return false;

    if (hal_identity && unique_match) {
        ULONG phys_count = 0;
        if (d3dkmt.physical_adapter_count(match->AdapterLuid, phys_count) && phys_count == 1) {
            *hal_identity = system_info_detail::windows_adapter_assignment(
                static_cast<int32_t>(match->AdapterLuid.HighPart),
                static_cast<uint32_t>(match->AdapterLuid.LowPart), 0);
        }
    }

    dedicated_gb = static_cast<double>(match->DedicatedVideoMemory) / BYTES_PER_GIB;
    shared_gb = static_cast<double>(match->SharedSystemMemory) / BYTES_PER_GIB;

    const auto live = windows_adapter_detail::sample_live_metrics();
    const std::string luid = windows_adapter_detail::luid_token(match->AdapterLuid);
    if (const auto it = live.dedicated_used.find(luid); it != live.dedicated_used.end())
        dedicated_used_gb = it->second / BYTES_PER_GIB;
    if (const auto it = live.shared_used.find(luid); it != live.shared_used.end())
        shared_used_gb = it->second / BYTES_PER_GIB;
    return true;
}

std::vector<GPUInfo> WindowsSystemInfo::detect_amd_gpus(const std::string& gpu_type) {
    std::vector<GPUInfo> gpus;

    wmi::WMIConnection wmi;
    if (!wmi.is_valid()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "Failed to connect to WMI";
        gpus.push_back(gpu);
        return gpus;
    }

    wmi.query(L"SELECT * FROM Win32_VideoController", [&gpus, &gpu_type, this](IWbemClassObject* pObj) {
        std::string name = wmi::get_property_string(pObj, L"Name");

        // Check if this is an AMD Radeon GPU
        if (name.find("AMD") != std::string::npos && name.find("Radeon") != std::string::npos) {
            // Convert to lowercase for keyword matching
            std::string name_lower = name;
            std::transform(name_lower.begin(), name_lower.end(), name_lower.begin(), ::tolower);

            // Classify as discrete or integrated based on keywords
            bool is_discrete = false;
            for (const auto& keyword : AMD_DISCRETE_GPU_KEYWORDS) {
                if (name_lower.find(keyword) != std::string::npos) {
                    is_discrete = true;
                    break;
                }
            }
            bool is_integrated = !is_discrete;

            // Filter based on requested type
            if ((gpu_type == "integrated" && is_integrated) ||
                (gpu_type == "discrete" && is_discrete)) {

                GPUInfo gpu;
                gpu.name = name;
                gpu.available = true;
                gpu.pci_bus_id = wmi::pci_bus_id_for_pnp_device(
                    wmi::get_property_string(pObj, L"PNPDeviceID"));
                if (!gpu.pci_bus_id.empty()) {
                    gpu.hip_index = system_info_detail::hip_index_for_pci_bus_id(
                        hip_probe_devices(), gpu.pci_bus_id);
                }

                // Get driver version
                gpu.driver_version = get_driver_version("AMD-OpenCL User Mode Driver");
                if (gpu.driver_version.empty()) {
                    gpu.driver_version = "Unknown";
                }

                // Get VRAM for discrete GPUs
                if (is_discrete) {
                    // Same-name adapters can have different capacities. Match both values by PCI.
                    double vram_gb = 0.0, shared_gb, shared_used_gb;
                    if (gpu.pci_bus_id.empty() ||
                        !query_dxgi_amd_memory(name, vram_gb, shared_gb, gpu.vram_used_gb,
                                               shared_used_gb, gpu.pci_bus_id,
                                               &gpu.amd_hal_identity) ||
                        vram_gb <= 0.0) {
                        gpu.vram_used_gb = -1.0;
                        vram_gb = get_gpu_vram_dxdiag(name);
                    }

                    // Fallback to WMI if dxdiag fails
                    if (vram_gb == 0.0) {
                        uint64_t adapter_ram = wmi::get_property_uint64(pObj, L"AdapterRAM");
                        vram_gb = get_gpu_vram_wmi(adapter_ram);
                    }

                    if (vram_gb > 0.0) {
                        gpu.vram_gb = vram_gb;
                    }
                } else {
                    double dedicated_gb = 0.0;
                    double shared_gb = 0.0;
                    double dedicated_used_gb = -1.0;
                    double shared_used_gb = -1.0;
                    const bool matched =
                        (!gpu.pci_bus_id.empty() &&
                         query_dxgi_amd_memory(name, dedicated_gb, shared_gb, dedicated_used_gb,
                                               shared_used_gb, gpu.pci_bus_id,
                                               &gpu.amd_hal_identity)) ||
                        query_dxgi_amd_memory(name, dedicated_gb, shared_gb, dedicated_used_gb,
                                              shared_used_gb, {}, &gpu.amd_hal_identity);
                    if (matched) {
                        gpu.vram_gb = dedicated_gb;
                        gpu.virtual_gb = shared_gb;
                        gpu.vram_used_gb = dedicated_used_gb;
                        gpu.virtual_used_gb = shared_used_gb;
                    }
                }

                gpus.push_back(gpu);
            }
        }
    });

    if (gpus.empty()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "No AMD " + gpu_type + " GPU found";
        gpus.push_back(gpu);
    }

    return gpus;
}

std::string WindowsSystemInfo::get_driver_version(const std::string& device_name) {
    return wmi::get_driver_version_setupapi(device_name);
}


json WindowsSystemInfo::get_system_info_dict() {
    json info = SystemInfo::get_system_info_dict();  // Get base fields (includes OS Version)
    info["Processor"] = get_processor_name();
    info["Physical Memory"] = get_physical_memory();
    return info;
}

std::string WindowsSystemInfo::get_os_version() {
    // Read Windows version from registry — much faster than WMI Win32_OperatingSystem
    HKEY hkey = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                      0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return "Windows";
    }

    auto read_reg_str = [&](const wchar_t* name) -> std::string {
        wchar_t buf[256] = {};
        DWORD size = sizeof(buf);
        if (RegQueryValueExW(hkey, name, NULL, NULL, (LPBYTE)buf, &size) == ERROR_SUCCESS) {
            return wmi::wstring_to_string(buf);
        }
        return "";
    };

    // ProductName is stale on Windows 11 (reports "Windows 10"); detect via build number
    std::string product = read_reg_str(L"ProductName");
    std::string version = read_reg_str(L"CurrentVersion");    // e.g. "10.0"
    std::string build   = read_reg_str(L"CurrentBuildNumber");
    RegCloseKey(hkey);

    if (product.empty()) {
        return "Windows";
    }

    // Reconstruct a clean name: on Windows 11 the build number is >= 22000
    // and ProductName incorrectly says "Windows 10"
    std::string result = product;
    try {
        if (!build.empty() && std::stoi(build) >= 22000) {
            // Replace "Windows 10" with "Windows 11" in the product name
            std::string w10 = "Windows 10";
            auto pos = result.find(w10);
            if (pos != std::string::npos) {
                result.replace(pos, w10.size(), "Windows 11");
            }
        }
    } catch (...) {}

    if (!version.empty()) result += " " + version;
    if (!build.empty())   result += " (Build " + build + ")";
    return result;
}

std::string WindowsSystemInfo::get_processor_name() {
    auto hw = read_cpu_hardware();
    if (hw.brand.empty()) {
        return "Processor information not found.";
    }
    if (hw.physical > 0) {
        return hw.brand + " (" + std::to_string(hw.physical) + " cores, " +
               std::to_string(hw.logical) + " logical processors)";
    }
    return hw.brand;
}

std::string WindowsSystemInfo::get_physical_memory() {
    // Use WMI Win32_PhysicalMemory to get actual installed DIMM capacity.
    // GlobalMemoryStatusEx reports usable RAM (excludes hardware-reserved memory)
    // which can underreport by 20-30% on unified-memory systems, making it
    // unsuitable for model size calculations.
    wmi::WMIConnection wmi;
    if (!wmi.is_valid()) {
        return "Physical memory information not found.";
    }

    uint64_t total_capacity = 0;
    wmi.query(L"SELECT Capacity FROM Win32_PhysicalMemory", [&](IWbemClassObject* pObj) {
        total_capacity += wmi::get_property_uint64(pObj, L"Capacity");
    });

    if (total_capacity > 0) {
        double gb = total_capacity / (1024.0 * 1024.0 * 1024.0);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2) << gb << " GB";
        return oss.str();
    }

    return "Physical memory information not found.";
}


double WindowsSystemInfo::get_gpu_vram_wmi(uint64_t adapter_ram) {
    if (adapter_ram > 0) {
        return adapter_ram / (1024.0 * 1024.0 * 1024.0);
    }
    return 0.0;
}

double WindowsSystemInfo::get_nvidia_vram_smi() {
    std::string output;
    int rc = lemon::utils::ProcessManager::run_command(
        "nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits", output, 5);
    if (rc != 0) {
        return 0.0;
    }

    std::istringstream iss(output);
    std::string first_line;
    if (!std::getline(iss, first_line)) {
        return 0.0;
    }

    try {
        double vram_mb = std::stod(first_line);
        return std::round(vram_mb / 1024.0 * 10.0) / 10.0;
    } catch (...) {
        return 0.0;
    }
}

void WindowsSystemInfo::load_dxdiag_cache() {
    char temp_path[MAX_PATH];
    char temp_dir[MAX_PATH];
    GetTempPathA(MAX_PATH, temp_dir);
    if (GetTempFileNameA(temp_dir, "dxd", 0, temp_path) == 0) {
        return;
    }

    std::string command = "dxdiag /t \"" + std::string(temp_path) + "\"";
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(nullptr, const_cast<char*>(command.c_str()),
                        nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, nullptr, &si, &pi)) {
        DeleteFileA(temp_path);
        return;
    }
    WaitForSingleObject(pi.hProcess, 10000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    std::ifstream file(temp_path);
    if (!file.is_open()) {
        DeleteFileA(temp_path);
        return;
    }

    std::string line;
    std::string current_card_lower;
    std::regex memory_regex(R"((\d+(?:\.\d+)?)\s*MB)", std::regex::icase);

    while (std::getline(file, line)) {
        std::string line_lower = line;
        std::transform(line_lower.begin(), line_lower.end(), line_lower.begin(), ::tolower);

        auto card_pos = line_lower.find("card name:");
        if (card_pos != std::string::npos) {
            std::string card = line_lower.substr(card_pos + std::string("card name:").size());
            size_t start = card.find_first_not_of(" \t");
            size_t end   = card.find_last_not_of(" \t\r\n");
            current_card_lower = (start == std::string::npos)
                ? std::string()
                : card.substr(start, end - start + 1);
            continue;
        }

        if (!current_card_lower.empty() &&
            line_lower.find("dedicated memory:") != std::string::npos) {
            std::smatch match;
            if (std::regex_search(line, match, memory_regex)) {
                try {
                    double vram_mb = std::stod(match[1].str());
                    double vram_gb = std::round(vram_mb / 1024.0 * 10.0) / 10.0;
                    dxdiag_vram_cache_.emplace_back(current_card_lower, vram_gb);
                } catch (...) {
                }
            }
            current_card_lower.clear();
        }
    }

    file.close();
    DeleteFileA(temp_path);
}

double WindowsSystemInfo::get_gpu_vram_dxdiag(const std::string& gpu_name) {
    if (!dxdiag_cache_loaded_) {
        load_dxdiag_cache();
        dxdiag_cache_loaded_ = true;
    }

    std::string gpu_name_lower = gpu_name;
    std::transform(gpu_name_lower.begin(), gpu_name_lower.end(), gpu_name_lower.begin(), ::tolower);

    for (const auto& entry : dxdiag_vram_cache_) {
        if (entry.first.find(gpu_name_lower) != std::string::npos) {
            return entry.second;
        }
    }
    return 0.0;
}

#endif // _WIN32

// ============================================================================
// Linux implementation
// ============================================================================

#ifdef __linux__

CPUInfo LinuxSystemInfo::get_cpu_device() {
    CPUInfo cpu;
    cpu.available = false;

    // Execute lscpu command
    FILE* pipe = popen("lscpu 2>/dev/null", "r");
    if (!pipe) {
        cpu.error = "Failed to execute lscpu command";
        return cpu;
    }

    char buffer[256];
    std::string lscpu_output;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        lscpu_output += buffer;
    }
    pclose(pipe);

    // Parse lscpu output
    std::istringstream iss(lscpu_output);
    std::string line;
    int cores_per_socket = 0;
    int sockets = 1;  // Default to 1

    while (std::getline(iss, line)) {
        if (line.find("Model name:") != std::string::npos) {
            size_t pos = line.find(":");
            if (pos != std::string::npos) {
                cpu.name = line.substr(pos + 1);
                // Trim whitespace
                size_t start = cpu.name.find_first_not_of(" \t");
                size_t end = cpu.name.find_last_not_of(" \t");
                if (start != std::string::npos && end != std::string::npos) {
                    cpu.name = cpu.name.substr(start, end - start + 1);
                }
                cpu.available = true;
            }
        } else if (line.find("CPU(s):") != std::string::npos && line.find("NUMA") == std::string::npos) {
            size_t pos = line.find(":");
            if (pos != std::string::npos) {
                std::string threads_str = line.substr(pos + 1);
                cpu.threads = std::stoi(threads_str);
            }
        } else if (line.find("Core(s) per socket:") != std::string::npos) {
            size_t pos = line.find(":");
            if (pos != std::string::npos) {
                std::string cores_str = line.substr(pos + 1);
                cores_per_socket = std::stoi(cores_str);
            }
        } else if (line.find("Socket(s):") != std::string::npos) {
            size_t pos = line.find(":");
            if (pos != std::string::npos) {
                std::string sockets_str = line.substr(pos + 1);
                sockets = std::stoi(sockets_str);
            }
        }
    }

    // Calculate total cores
    if (cores_per_socket > 0) {
        cpu.cores = cores_per_socket * sockets;
    }

    if (!cpu.available) {
        cpu.error = "No CPU information found";
        return cpu;
    }

    return cpu;
}

GPUInfo LinuxSystemInfo::get_amd_igpu_device() {
    auto gpus = detect_amd_gpus("integrated");
    if (!gpus.empty() && gpus[0].available) {
        return gpus[0];
    }

    GPUInfo gpu;
    gpu.available = false;
    gpu.error = "No AMD integrated GPU found";
    return gpu;
}

std::vector<GPUInfo> LinuxSystemInfo::get_amd_dgpu_devices() {
    return detect_amd_gpus("discrete");
}

std::vector<GPUInfo> LinuxSystemInfo::get_nvidia_gpu_devices() {
    std::vector<GPUInfo> gpus;

    // Primary: nvidia-smi is always present when NVIDIA drivers are installed and
    // gives us compute capability directly — no marketing-name guessing needed.
    auto smi_gpus = query_nvidia_smi();
    if (!smi_gpus.empty()) {
        for (const auto& smi : smi_gpus) {
            GPUInfo gpu;
            gpu.index              = smi.index;
            gpu.uuid               = smi.uuid;
            gpu.pci_bus_id         = smi.pci_bus_id;
            gpu.name               = smi.name;
            gpu.available          = true;
            gpu.compute_capability = smi.compute_cap;
            gpu.driver_version     = smi.driver_version;
            gpu.vram_gb            = smi.vram_gb;
            gpu.vram_used_gb       = smi.vram_used_gb;
            gpus.push_back(gpu);
        }
        return gpus;
    }

    // Secondary: NVML via dlopen — libnvidia-ml.so.1 communicates with the NVIDIA
    // kernel module through /dev/nvidiactl (allowed by the snap opengl interface)
    // rather than /proc/driver/nvidia/, so it works under snap strict confinement.
    // Returns full name, compute capability, and per-GPU VRAM — same quality as nvidia-smi.
    {
        auto nvml_gpus = query_nvidia_nvml();
        if (!nvml_gpus.empty()) {
            LOG(WARNING, "SystemInfo") << "nvidia-smi detection failed; NVML library fallback succeeded" << std::endl;
            for (const auto& nvml : nvml_gpus) {
                GPUInfo gpu;
                gpu.index              = nvml.index;
                gpu.uuid               = nvml.uuid;
                gpu.pci_bus_id         = nvml.pci_bus_id;
                gpu.name               = nvml.name;
                gpu.available          = true;
                gpu.compute_capability = nvml.compute_cap;
                gpu.driver_version     = nvml.driver_version.empty()
                    ? get_nvidia_driver_version() : nvml.driver_version;
                if (gpu.driver_version.empty()) gpu.driver_version = "Unknown";
                gpu.vram_gb            = nvml.vram_gb;
                gpu.vram_used_gb       = nvml.vram_used_gb;
                gpus.push_back(gpu);
            }
            return gpus;
        }
    }

    // Tertiary: /proc/driver/nvidia/gpus/*/information — readable whenever the
    // nvidia kernel module is loaded, even when the GPU is in Optimus power-save
    // mode and NVML/nvidia-smi fail. Provides the full model name and GPU UUID,
    // which is enough for identify_cuda_arch_from_name() to determine the sm_XX
    // family. (No compute_capability here; family is resolved from the name.)
    {
        fs::path gpus_dir = "/proc/driver/nvidia/gpus";
        std::error_code ec;
        if (fs::exists(gpus_dir, ec) && fs::is_directory(gpus_dir, ec)) {
            LOG(WARNING, "SystemInfo") << "nvidia-smi/NVML detection failed; falling back to /proc/driver/nvidia/gpus" << std::endl;
            std::string driver_version = get_nvidia_driver_version();
            // VRAM is intentionally left unset here: get_nvidia_vram() reads a
            // single memory.total value, which would be wrong if applied to
            // every GPU on a multi-GPU system. /proc has no per-GPU memory.
            for (const auto& entry : fs::directory_iterator(gpus_dir, ec)) {
                fs::path info_path = entry.path() / "information";
                std::ifstream info_file(info_path);
                if (!info_file.is_open()) continue;

                std::string model;
                std::string uuid;
                std::string line;
                while (std::getline(info_file, line)) {
                    if (line.rfind("Model:", 0) == 0) {
                        model = trim_copy(line.substr(6));
                    } else if (line.rfind("GPU UUID:", 0) == 0) {
                        uuid = trim_copy(line.substr(9));
                    }
                }

                if (!model.empty()) {
                    GPUInfo gpu;
                    gpu.name           = model;
                    gpu.uuid           = uuid;
                    gpu.available      = true;
                    gpu.driver_version = driver_version;
                    gpus.push_back(gpu);
                }
            }
            if (!gpus.empty()) return gpus;
        }
    }

    // Fallback: /sys/class/drm — readable via hardware-observe; works in snap strict
    // confinement where /proc/driver/nvidia/ access is restricted.  Provides GPU
    // presence and device IDs but not human-readable names, so name defaults to a
    // placeholder that downstream callers can refine.
    {
        fs::path drm_path = "/sys/class/drm";
        std::error_code ec;
        if (fs::exists(drm_path, ec) && fs::is_directory(drm_path, ec)) {
            std::string driver_version = get_nvidia_driver_version();
            for (const auto& entry : fs::directory_iterator(drm_path, ec)) {
                std::string card_name = entry.path().filename().string();
                // Only top-level card* entries; skip connectors (contain '-').
                if (card_name.rfind("card", 0) != 0 || card_name.find('-') != std::string::npos)
                    continue;

                fs::path vendor_path = entry.path() / "device" / "vendor";
                std::ifstream vendor_file(vendor_path);
                if (!vendor_file.is_open()) continue;
                std::string vendor_str;
                std::getline(vendor_file, vendor_str);
                if (vendor_str != "0x10de") continue;  // NVIDIA PCI vendor ID

                std::string device_id;
                fs::path device_path = entry.path() / "device" / "device";
                std::ifstream device_file(device_path);
                if (device_file.is_open()) std::getline(device_file, device_id);

                // nouveau also exposes these card nodes; only the proprietary
                // driver provides the libcuda that CUDA backends load. When the
                // link is unreadable, a loaded nvidia module is the best evidence.
                std::error_code link_ec;
                fs::path driver_link = fs::read_symlink(entry.path() / "device" / "driver", link_ec);

                GPUInfo gpu;
                gpu.available      = true;
                gpu.driver_missing = link_ec
                    ? driver_version.empty()
                    : driver_link.filename().string() != "nvidia";
                gpu.driver_version = gpu.driver_missing || driver_version.empty()
                    ? "Unknown" : driver_version;
                gpu.name           = device_id.empty()
                    ? "NVIDIA GPU"
                    : "NVIDIA GPU [" + device_id + "]";
                // VRAM intentionally left unset: get_nvidia_vram() shells out to
                // nvidia-smi, which we already know is unavailable at this point.
                gpus.push_back(gpu);
            }
            if (!gpus.empty()) return gpus;
        }
    }

    // Fallback: lspci (for systems where nvidia-smi is unavailable)
    FILE* pipe = popen("lspci 2>/dev/null | grep -iE 'vga|3d|display'", "r");
    if (!pipe) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "Failed to execute lspci command";
        gpus.push_back(gpu);
        return gpus;
    }

    char buffer[512];
    std::vector<std::string> lspci_lines;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        lspci_lines.push_back(buffer);
    }
    pclose(pipe);

    for (const auto& line : lspci_lines) {
        if (line.find("NVIDIA") != std::string::npos || line.find("nvidia") != std::string::npos) {
            std::string name;
            size_t pos = line.find(": ");
            if (pos != std::string::npos) {
                name = line.substr(pos + 2);
                if (!name.empty() && name.back() == '\n') name.pop_back();
            } else {
                name = line;
            }

            GPUInfo gpu;
            gpu.name = name;
            gpu.available = true;
            gpu.driver_version = get_nvidia_driver_version();
            gpu.driver_missing = gpu.driver_version.empty();
            if (gpu.driver_version.empty()) gpu.driver_version = "Unknown";
            double vram = get_nvidia_vram();
            if (vram > 0.0) gpu.vram_gb = vram;
            gpus.push_back(gpu);
        }
    }

    if (gpus.empty()) {
        GPUInfo gpu;
        gpu.available = false;
        gpu.error = "No NVIDIA discrete GPU found";
        gpus.push_back(gpu);
    }

    return gpus;
}

NPUInfo LinuxSystemInfo::get_npu_device() {
    NPUInfo npu;
    npu.name = "AMD NPU";
    npu.available = false;

    fs::path accel_path = "/sys/class/accel";
    if (!fs::exists(accel_path) || !fs::is_directory(accel_path)) {
        npu.error = "No NPU device found";
        return npu;
    }

    for (const auto& entry : fs::directory_iterator(accel_path)) {
        if (!entry.is_directory() && !entry.is_symlink()) {
            continue;
        }
        fs::path driver_link = entry.path() / "device" / "driver";
        if (!fs::exists(driver_link)) {
            continue;
        }
        fs::path driver_path = fs::read_symlink(driver_link);
        std::string driver_name = driver_path.filename().string();

        if (driver_name != "amdxdna") {
            continue;
        }

        npu.available = true;

        fs::path vbnv_file = entry.path() / "device" / "vbnv";
        if (fs::exists(vbnv_file)) {
            std::ifstream vbnv_stream(vbnv_file);
            if (vbnv_stream.is_open()) {
                std::string vbnv_content;
                std::getline(vbnv_stream, vbnv_content);
                vbnv_stream.close();

                if (!vbnv_content.empty()) {
                    npu.name = "AMD NPU (" + vbnv_content + ")";
                }
            }
        }

                // Try to query TOPs and Power Mode via IOCTL
                std::string accel_dev = "/dev/accel/accel0";
                if (fs::exists(accel_dev)) {
                    int fd = open(accel_dev.c_str(), O_RDWR);
                    if (fd >= 0) {
                        // Query Resource Info (TOPs)
                        amdxdna_drm_get_resource_info res_info = {};
                        amdxdna_drm_get_info get_info = {};
                        get_info.param = DRM_AMDXDNA_QUERY_RESOURCE_INFO;
                        get_info.buffer_size = sizeof(res_info);
                        get_info.buffer = (uintptr_t)&res_info;

                        if (ioctl(fd, DRM_IOCTL_AMDXDNA_GET_INFO, &get_info) >= 0) {
                            npu.tops_max = res_info.npu_tops_max;
                            npu.tops_curr = res_info.npu_tops_curr;
                        }

                        // Query Sensors (Utilization)
                        amdxdna_drm_query_sensor sensors[16] = {};
                        get_info.param = DRM_AMDXDNA_QUERY_SENSORS;
                        get_info.buffer_size = sizeof(sensors);
                        get_info.buffer = (uintptr_t)sensors;

                        if (ioctl(fd, DRM_IOCTL_AMDXDNA_GET_INFO, &get_info) >= 0) {
                            int num_sensors = get_info.buffer_size / sizeof(amdxdna_drm_query_sensor);
                            double usage_sum = 0.0;
                            int usage_count = 0;
                            for (int i = 0; i < num_sensors; ++i) {
                                if (sensors[i].type == AMDXDNA_SENSOR_TYPE_COLUMN_UTILIZATION) {
                                    double val = (double)sensors[i].input * std::pow(10.0, sensors[i].unitm);
                                    usage_sum += val;
                                    usage_count++;
                                }
                            }
                            if (usage_count > 0) {
                                npu.utilization = (float)(usage_sum / usage_count);
                            }
                        }

                        // Query Power Mode
                        amdxdna_drm_get_power_mode pwr_info = {};
                        get_info.param = DRM_AMDXDNA_GET_POWER_MODE;
                        get_info.buffer_size = sizeof(pwr_info);
                        get_info.buffer = (uintptr_t)&pwr_info;

                        if (ioctl(fd, DRM_IOCTL_AMDXDNA_GET_INFO, &get_info) >= 0) {
                            static const std::map<int, std::string> POWER_MODE_MAP = {
                                {POWER_MODE_DEFAULT, "DEFAULT"},
                                {POWER_MODE_LOW, "LOW"},
                                {POWER_MODE_MEDIUM, "MEDIUM"},
                                {POWER_MODE_HIGH, "HIGH"},
                                {POWER_MODE_TURBO, "TURBO"}
                            };
                            auto it = POWER_MODE_MAP.find(pwr_info.power_mode);
                            if (it != POWER_MODE_MAP.end()) {
                                npu.power_mode = it->second;
                            } else {
                                npu.power_mode = "Unknown (" + std::to_string(pwr_info.power_mode) + ")";
                            }
                        }
                        close(fd);
                    }
                }
        break;
    }

    if (!npu.available) {
        npu.error = "No NPU device found with amdxdna driver";
    }

    return npu;
}

std::vector<GPUInfo> LinuxSystemInfo::detect_amd_gpus(const std::string& gpu_type) {
    std::vector<GPUInfo> gpus;
    std::string kfd_path = "/sys/class/kfd/kfd/topology/nodes";

    if (!fs::exists(kfd_path) || !fs::is_directory(kfd_path)) {
        auto dxg_gpus = query_dxg_amd_gpus(gpu_type);
        if (!dxg_gpus.empty()) {
            return dxg_gpus;
        }

        GPUInfo gpu;
        gpu.available = false;
        gpu.error = is_dxg_rocm_environment()
            ? "No AMD GPU detected through HSA runtime on /dev/dxg"
            : "No KFD nodes found (AMD GPU driver not loaded or no GPU present)";
        gpus.push_back(gpu);
        return gpus;
    }

    for (const auto& node : system_info_detail::kfd_gpu_nodes(kfd_path)) {
        const std::string& drm_render_minor = node.drm_render_minor;
        const std::string& gfx_target_version = node.gfx_target_version;
        if (drm_render_minor.empty() || drm_render_minor == "-1")
            continue;

        bool is_integrated = get_amd_is_igpu(drm_render_minor);
        if ((gpu_type == "integrated" && !is_integrated) || (gpu_type == "discrete" && is_integrated)) continue;

        GPUInfo gpu;
        gpu.hip_index = node.hip_index;
        gpu.uuid = system_info_detail::rocm_uuid(node.unique_id);
        gpu.pci_bus_id = system_info_detail::kfd_pci_bus_id(node);
        gpu.amd_hal_identity = system_info_detail::linux_drm_device_assignment(
            "/sys/class/drm", drm_render_minor);
        gpu.name = gfx_target_version;
        gpu.display_name = system_info_detail::gpu_display_name(
            query_amdgpu_marketing_name(drm_render_minor),
            system_info_detail::gfx_target_version_to_arch(gfx_target_version));
        gpu.available = true;

        // Get VRAM and GTT for GPUs
        gpu.vram_gb = get_amd_vram(drm_render_minor);
        gpu.virtual_gb = get_amd_gtt(drm_render_minor);
        bool read_used = false;
        const double vram_used_gb =
            parse_memory_sysfs(drm_render_minor, "mem_info_vram_used", &read_used);
        if (read_used) gpu.vram_used_gb = vram_used_gb;

        const double virtual_used_gb =
            parse_memory_sysfs(drm_render_minor, "mem_info_gtt_used", &read_used);
        if (read_used) gpu.virtual_used_gb = virtual_used_gb;

        gpus.push_back(gpu);
    }

    if (gpus.empty()) {
        // KFD topology can exist but provide no usable GPU nodes in some WSL/container setups.
        // Fall back to ROCm HSA agent probing via /dev/dxg before reporting failure.
        auto dxg_gpus = query_dxg_amd_gpus(gpu_type);
        if (!dxg_gpus.empty()) {
            return dxg_gpus;
        }

        GPUInfo gpu;
        gpu.available = false;
        gpu.error = is_dxg_rocm_environment()
            ? "No AMD " + gpu_type + " GPU found in KFD nodes or through HSA runtime on /dev/dxg"
            : "No AMD " + gpu_type + " GPU found in KFD nodes";
        gpus.push_back(gpu);
    }

    return gpus;
}

std::string LinuxSystemInfo::get_nvidia_driver_version() {
    // Try nvidia-smi first
    FILE* pipe = popen("nvidia-smi --query-gpu=driver_version --format=csv,noheader,nounits 2>/dev/null", "r");
    if (pipe) {
        char buffer[128];
        if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            std::string version = buffer;
            // Remove newline
            if (!version.empty() && version.back() == '\n') {
                version.pop_back();
            }
            pclose(pipe);
            if (!version.empty() && version != "N/A") {
                return version;
            }
        }
        pclose(pipe);
    }

    // Fallback: /sys/module/nvidia/version — accessible via hardware-observe interface
    // and does not require /proc/driver/nvidia/ access.
    {
        std::ifstream sysfile("/sys/module/nvidia/version");
        if (sysfile.is_open()) {
            std::string version;
            if (std::getline(sysfile, version) && !version.empty()) {
                return version;
            }
        }
    }

    // Fallback: Try /proc/driver/nvidia/version
    std::ifstream file("/proc/driver/nvidia/version");
    if (file.is_open()) {
        std::string line;
        while (std::getline(file, line)) {
            // Look for "Kernel Module  XXX.XX.XX"
            if (line.find("Kernel Module") != std::string::npos) {
                std::regex version_regex(R"(Kernel Module\s+(\d+\.\d+(?:\.\d+)?))");
                std::smatch match;
                if (std::regex_search(line, match, version_regex)) {
                    return match[1].str();
                }
            }
        }
    }

    return "";
}

double LinuxSystemInfo::get_nvidia_vram() {
    FILE* pipe = popen("nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits 2>/dev/null", "r");
    if (!pipe) {
        return 0.0;
    }

    char buffer[128];
    if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        std::string vram_str = buffer;
        pclose(pipe);

        try {
            // nvidia-smi returns MB
            double vram_mb = std::stod(vram_str);
            return std::round(vram_mb / 1024.0 * 10.0) / 10.0;  // Convert to GB, round to 1 decimal
        } catch (...) {
            return 0.0;
        }
    }
    pclose(pipe);

    return 0.0;
}

double LinuxSystemInfo::get_ttm_gb() {
    std::string ttm_path = "/sys/module/ttm/parameters/pages_limit";
    std::ifstream sysfs_file(ttm_path);

    if (!sysfs_file.is_open()) {
        return 0.0;
    }

    std::string page_limit_str;
    std::getline(sysfs_file, page_limit_str);
    sysfs_file.close();

    try {
        uint64_t page_limit = std::stoull(page_limit_str);
        return std::round(page_limit / ((1024.0 * 1024.0 * 1024.0) / 4096) * 10.0) / 10.0;
    } catch (...) {
        return 0.0;
    }
}

bool LinuxSystemInfo::get_amd_is_igpu(const std::string& drm_render_minor) {
    std::string device_path = "/sys/class/drm/renderD" + drm_render_minor + "/device/";
    std::string board_info_path = device_path + "board_info";
    return !(fs::exists(board_info_path) && fs::is_regular_file(board_info_path));
}

double LinuxSystemInfo::parse_memory_sysfs(const std::string& drm_render_minor,
                                           const std::string& fname,
                                           bool* success) {
    if (success) *success = false;

    // Try device-specific path first
    std::string sysfs_path = "/sys/class/drm/renderD" + drm_render_minor + "/device/" + fname;

    if (!fs::exists(sysfs_path))
        return 0.0;

    std::ifstream sysfs_file(sysfs_path);
    std::string memory_str;
    std::getline(sysfs_file, memory_str);
    sysfs_file.close();

    try {
        uint64_t memory_bytes = std::stoull(memory_str);
        if (success) *success = true;
        return std::round(memory_bytes / (1024.0 * 1024.0 * 1024.0) * 10.0) / 10.0;
    } catch (...) {
        return 0.0;
    }
}

double LinuxSystemInfo::get_amd_gtt(const std::string& drm_render_minor){
    return parse_memory_sysfs(drm_render_minor, "mem_info_gtt_total");
}

double LinuxSystemInfo::get_amd_vram(const std::string& drm_render_minor) {
    return parse_memory_sysfs(drm_render_minor, "mem_info_vram_total");
}

json LinuxSystemInfo::get_system_info_dict() {
    json info = SystemInfo::get_system_info_dict();  // Get base fields
    info["Processor"] = get_processor_name();
    info["Physical Memory"] = get_physical_memory();
    return info;
}

std::string LinuxSystemInfo::get_os_version() {
    // Get detailed Linux version (similar to Python's platform.platform())
    std::string result = "Linux";

    // Get kernel version from /proc/version
    std::string kernel = "unknown_kernel";

    std::ifstream file("/proc/version");
    if (file.is_open()){
        std::string line;
        std::getline(file, line);

        const std::string tag = "version ";
        size_t pos = line.find(tag);
        if (pos != std::string::npos){
            pos += tag.size();
            size_t end = line.find(' ', pos);
            kernel = line.substr(pos, end - pos);
        }
    }
    result += "-" + kernel;

    // Try to get distribution info from /etc/os-release
    std::ifstream os_release("/etc/os-release");
    if (os_release.is_open()) {
        std::string line;
        std::string distro_name, distro_version;
        while (std::getline(os_release, line)) {
            if (line.find("NAME=") == 0) {
                distro_name = line.substr(5);
                // Remove quotes
                distro_name.erase(std::remove(distro_name.begin(), distro_name.end(), '"'), distro_name.end());
            } else if (line.find("VERSION_ID=") == 0) {
                distro_version = line.substr(11);
                // Remove quotes
                distro_version.erase(std::remove(distro_version.begin(), distro_version.end(), '"'), distro_version.end());
            }
        }

        if (!distro_name.empty()) {
            result += " (" + distro_name;
            if (!distro_version.empty()) {
                result += " " + distro_version;
            }
            result += ")";
        }
    }

    return result;
}

std::string LinuxSystemInfo::get_processor_name() {
    FILE* pipe = popen("lscpu 2>/dev/null", "r");
    if (!pipe) {
        return "ERROR - Failed to execute lscpu";
    }

    char buffer[256];
    std::string output;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }
    pclose(pipe);

    std::istringstream iss(output);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.find("Model name:") != std::string::npos) {
            size_t pos = line.find(":");
            if (pos != std::string::npos) {
                std::string name = line.substr(pos + 1);
                // Trim whitespace
                size_t start = name.find_first_not_of(" \t");
                size_t end = name.find_last_not_of(" \t");
                if (start != std::string::npos && end != std::string::npos) {
                    return name.substr(start, end - start + 1);
                }
            }
        }
    }

    return "ERROR - Processor name not found";
}

std::string LinuxSystemInfo::get_physical_memory() {
    std::string token;
    std::ifstream file("/proc/meminfo");

    //Step through each token in the file
    while(file >> token) {
        if(token == "MemTotal:") {
            // Get the token after "MemTotal:"
            if(double mem; file >> mem) {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(2) << std::round(mem / 1024.0 / 1024.0 * 100.0) / 100.0 << " GB";
                return oss.str();
            }
            break;
        }
        // Skip the line if key/token isn't found.
        file.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return "ERROR - Physical memory not found";
}

#endif // __linux__

// ============================================================================
// macOS implementation
// ============================================================================

#ifdef __APPLE__

CPUInfo MacOSSystemInfo::get_cpu_device() {
    CPUInfo cpu;
    cpu.available = false;

    // Initialize numeric values to -1 to distinguish between "0" and "Failed to fetch"
    cpu.cores = -1;
    cpu.threads = -1;
    cpu.max_clock_speed_mhz = 0;

    size_t size;
    char buffer[256];

    size = sizeof(buffer);
    if (sysctlbyname("machdep.cpu.brand_string", buffer, &size, nullptr, 0) == 0) {
        cpu.name = buffer;
        cpu.available = true;
    } else {
        cpu.name = "Unknown Apple Processor";
        cpu.error = "sysctl failed for machdep.cpu.brand_string";
    }

    int cores = 0;
    size = sizeof(cores);
    if (sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0) == 0) {
        cpu.cores = cores;
    } else {
        cpu.error += " | Failed to get physical cores";
    }

    int threads = 0;
    size = sizeof(threads);
    if (sysctlbyname("hw.logicalcpu", &threads, &size, nullptr, 0) == 0) {
        cpu.threads = threads;
    } else {
        cpu.error += " | Failed to get logical threads";
    }

    // 4. Get Max Clock Speed
    uint64_t freq = 0;
    size = sizeof(freq);
    if (sysctlbyname("hw.cpufrequency_max", &freq, &size, nullptr, 0) == 0) {
        //Calculation of hz to mhz
        cpu.max_clock_speed_mhz = (freq > 0) ? (uint32_t)(freq / 1000000) : 0;
    } else {
        cpu.error += " | Failed to get maximum frequency";
    }

    return cpu;
}

GPUInfo MacOSSystemInfo::get_amd_igpu_device() {
    GPUInfo gpu;
    gpu.available = false;
    gpu.error = "AMD integrated GPUs not detected on macOS";
    return gpu;
}

std::vector<GPUInfo> MacOSSystemInfo::get_amd_dgpu_devices() {
    GPUInfo gpu;
    gpu.available = false;
    gpu.error = "AMD discrete GPUs not detected on macOS";
    return {gpu};
}

std::vector<GPUInfo> MacOSSystemInfo::get_nvidia_gpu_devices() {
    GPUInfo gpu;
    gpu.available = false;
    gpu.error = "NVIDIA GPUs not detected on macOS";
    return {gpu};
}

NPUInfo MacOSSystemInfo::get_npu_device() {
    NPUInfo npu;
    npu.name = "AMD NPU";
    npu.available = false;
    npu.error = "NPU not supported on macOS (Ryzen AI NPUs are Windows/Linux only)";
    return npu;
}

json MacOSSystemInfo::get_system_info_dict() {
    json info = SystemInfo::get_system_info_dict();  // Get base fields (includes OS Version)
    info["Processor"] = get_processor_name();
    info["Physical Memory"] = get_physical_memory();
    return info;
}

std::string MacOSSystemInfo::get_os_version() {
    std::string result = "macOS";

    // Get macOS product version (e.g., "14.3.1")
    FILE* pipe = popen("sw_vers -productVersion 2>/dev/null", "r");
    if (pipe) {
        char buffer[128];
        if (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            std::string version = buffer;
            // Trim trailing newline
            while (!version.empty() && (version.back() == '\n' || version.back() == '\r')) {
                version.pop_back();
            }
            if (!version.empty()) {
                result += " " + version;
            }
        }
        pclose(pipe);
    }

    // Append Darwin kernel version
    char kernel_buf[256];
    size_t size = sizeof(kernel_buf);
    if (sysctlbyname("kern.osrelease", kernel_buf, &size, nullptr, 0) == 0) {
        result += " Darwin Kernel Version " + std::string(kernel_buf);
    }

    return result;
}

std::string MacOSSystemInfo::get_processor_name() {
    char buffer[256];
    size_t size = sizeof(buffer);
    if (sysctlbyname("machdep.cpu.brand_string", buffer, &size, nullptr, 0) == 0) {
        return std::string(buffer);
    }
    return "Unknown Apple Processor";
}

std::string MacOSSystemInfo::get_physical_memory() {
    uint64_t mem_bytes = 0;
    size_t size = sizeof(mem_bytes);
    if (sysctlbyname("hw.memsize", &mem_bytes, &size, nullptr, 0) == 0) {
        double mem_gb = mem_bytes / (1024.0 * 1024.0 * 1024.0);
        // Round to nearest integer for clean display
        int rounded_gb = static_cast<int>(mem_gb + 0.5);
        return std::to_string(rounded_gb) + " GB";
    }
    return "Unknown";
}

#endif // __APPLE__

// ============================================================================
// Cache implementation
// ============================================================================

// Static state for in-memory system-info cache (hardware + recipes)
static std::mutex s_system_info_mutex;
static json s_cached_system_info;
static bool s_hardware_computed = false;
static bool s_recipes_computed = false;

// True while THIS thread is inside build_recipes_info(). That computation can
// call back into get_system_info_with_cache() on the same thread (e.g.
// SystemInfo::get_rocm_arch() while resolving a backend's install params).
// Because the outer call holds s_system_info_mutex, the nested call must not
// try to re-lock it. thread_local (not a shared atomic) is deliberate: only the
// recursing thread short-circuits — genuinely concurrent threads still block on
// the mutex and receive fully-populated data, never a recipe-less snapshot.
static thread_local bool s_building_recipes = false;

json SystemInfoCache::get_system_info_with_cache() {
    // Re-entrant call from within our own build_recipes_info(). The flag is set
    // only after hardware detection, so s_cached_system_info already holds
    // "devices" here, and the outer frame still owns the mutex — return that
    // snapshot (all the nested caller needs) instead of self-deadlocking on a
    // re-lock.
    if (s_building_recipes) {
        return s_cached_system_info;
    }

    std::lock_guard<std::mutex> lock(s_system_info_mutex);

    // Return fully cached result if both hardware and recipes are computed
    if (s_hardware_computed && s_recipes_computed) {
        return s_cached_system_info;
    }

    // Compute hardware if not cached
    if (!s_hardware_computed) {
        json system_info;

        // Top-level try-catch to ensure system info collection NEVER crashes Lemonade
        try {
            auto sys_info = create_system_info();

            // Get system info (OS, Processor, Memory, etc.)
            try {
                system_info = sys_info->get_system_info_dict();
            } catch (...) {
                system_info["OS Version"] = "Unknown";
            }

            // Get device information - handles its own exceptions internally
            system_info["devices"] = sys_info->get_device_dict();

            s_cached_system_info = system_info;

        } catch (const std::exception& e) {
            // Catastrophic failure - return minimal info but don't crash
            LOG(ERROR, "Server") << "System info failed: " << e.what() << std::endl;
            s_cached_system_info = {
                {"OS Version", "Unknown"},
                {"error", e.what()},
                {"devices", json::object()}
            };
        } catch (...) {
            LOG(ERROR, "Server") << "System info failed with unknown error" << std::endl;
            s_cached_system_info = {
                {"OS Version", "Unknown"},
                {"error", "Unknown error"},
                {"devices", json::object()}
            };
        }

        s_hardware_computed = true;
    }

    // Compute recipes if not cached (or invalidated)
    if (!s_recipes_computed) {
        // Mark this thread as building recipes so any re-entrant call (via
        // get_rocm_arch() etc.) short-circuits instead of re-locking. The guard
        // clears on every exit path, including exceptions.
        struct RecipeBuildGuard {
            ~RecipeBuildGuard() { s_building_recipes = false; }
        } recipe_build_guard;
        s_building_recipes = true;

        try {
            auto sys_info = create_system_info();
            json devices = s_cached_system_info.contains("devices")
                ? s_cached_system_info["devices"] : json::object();
            s_cached_system_info["recipes"] = sys_info->build_recipes_info(devices);
        } catch (const std::exception& e) {
            LOG(ERROR, "Server") << "Recipe detection failed: " << e.what() << std::endl;
        } catch (...) {
            LOG(ERROR, "Server") << "Recipe detection failed with unknown error" << std::endl;
        }
        s_recipes_computed = true;
    }

    return s_cached_system_info;
}

void SystemInfoCache::invalidate_recipes() {
    std::lock_guard<std::mutex> lock(s_system_info_mutex);
    s_recipes_computed = false;
}

FlmStatus SystemInfoCache::get_flm_status() {
    json info = get_system_info_with_cache();

    // Navigate to recipes.flm.backends.npu
    if (info.contains("recipes") &&
        info["recipes"].contains("flm") &&
        info["recipes"]["flm"].contains("backends") &&
        info["recipes"]["flm"]["backends"].contains("npu")) {
        const auto& npu = info["recipes"]["flm"]["backends"]["npu"];
        return {
            npu.value("state", "unsupported"),
            npu.value("version", ""),
            npu.value("message", ""),
            npu.value("action", "")
        };
    }

    return {"unsupported", "", "FLM recipe not found in system info", ""};
}


bool SystemInfo::is_running_under_systemd() {
#ifdef _WIN32
    return false;
#else
    const char* disable_journal = std::getenv("LEMONADE_DISABLE_SYSTEMD_JOURNAL");
    if (disable_journal && (std::string(disable_journal) == "1" || std::string(disable_journal) == "true")) {
        return false;
    }

#ifdef HAVE_SYSTEMD
    // Use systemd journal only when actually running as lemond.service.
    // sd_pid_get_unit() reads the process's cgroup assignment (not environment variables),
    // so it cannot give false positives from inherited env vars like JOURNAL_STREAM or
    // INVOCATION_ID, both of which are inherited by all child processes in a systemd session.
    char* unit_name = nullptr;
    if (sd_pid_get_unit(0, &unit_name) >= 0) {
        const char* service_name_env = std::getenv("LEMONADE_SYSTEMD_UNIT");
        const char* service_name = service_name_env ? service_name_env : LEMONADE_SYSTEMD_UNIT_NAME;
        bool is_service = (strcmp(unit_name, service_name) == 0);
        free(unit_name);
        return is_service;
    }
#endif

    const char* journal_stream = std::getenv("JOURNAL_STREAM");
    const char* invocation_id = std::getenv("INVOCATION_ID");
    return (journal_stream || invocation_id) && !isatty(STDOUT_FILENO);
#endif
}

#ifdef _WIN32
double get_windows_dxgi_vram_usage() {
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return -1.0;
    }

    ComPtr<IDXGIAdapter1> adapter;
    double highest_ratio = -1.0;
    bool found_discrete = false;
    std::vector<std::pair<DXGI_ADAPTER_DESC1, DXGI_QUERY_VIDEO_MEMORY_INFO>> candidates;

    for (UINT adapterIndex = 0;
         factory->EnumAdapters1(adapterIndex, &adapter) != DXGI_ERROR_NOT_FOUND;
         ++adapterIndex) {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) {
            continue;
        }

        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
            continue;
        }

        ComPtr<IDXGIAdapter3> adapter3;
        if (SUCCEEDED(adapter.As(&adapter3))) {
            DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};

            if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                    0,
                    DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                    &memInfo))) {
                candidates.push_back({desc, memInfo});

                if (desc.DedicatedVideoMemory > 0) {
                    found_discrete = true;
                }
            }
        }
    }

    for (const auto& pair : candidates) {
        const auto& desc = pair.first;
        const auto& memInfo = pair.second;

        bool is_discrete = desc.DedicatedVideoMemory > 0;
        if (found_discrete && !is_discrete) {
            continue;
        }

        double total_mem = is_discrete
            ? static_cast<double>(desc.DedicatedVideoMemory)
            : static_cast<double>(desc.SharedSystemMemory);

        if (total_mem > 0.0 && memInfo.Budget > 0) {
            double ratio = std::clamp(
                1.0 - static_cast<double>(memInfo.Budget) / total_mem,
                0.0,
                1.0);

            if (ratio > highest_ratio) {
                highest_ratio = ratio;
            }
        }
    }

    return highest_ratio;
}
#endif

double SystemInfo::get_global_vram_usage_pct() {
    auto usage_ratio = [](uint64_t used, uint64_t total) {
        if (total == 0) {
            return -1.0;
        }
        return std::min(
            1.0,
            static_cast<double>(used) / static_cast<double>(total));
    };

    double highest_ratio = -1.0;

    if (!find_executable_in_path("nvidia-smi").empty()) {
        std::string output;
        const int rc = lemon::utils::ProcessManager::run_command(
            "nvidia-smi --query-gpu=memory.used,memory.total --format=csv,noheader,nounits",
            output, 5);
        if (rc == 0 && !output.empty()) {
            std::istringstream iss(output);
            std::string line;
            while (std::getline(iss, line)) {
                const size_t comma = line.find(',');
                if (comma == std::string::npos) {
                    continue;
                }

                try {
                    const double used = std::stod(line.substr(0, comma));
                    const double total = std::stod(line.substr(comma + 1));
                    if (used >= 0.0 && total > 0.0) {
                        highest_ratio = std::max(
                            highest_ratio,
                            std::min(1.0, used / total));
                    }
                } catch (...) {
                }
            }
        }
    }

#ifdef __linux__
    // Free GTT must not hide discrete-GPU VRAM exhaustion.
    try {
        const fs::path drm_path = "/sys/class/drm";
        if (fs::exists(drm_path)) {
            auto read_sysfs_u64 = [](const fs::path& path, uint64_t& value) {
                std::ifstream file(path);
                return file.is_open() && static_cast<bool>(file >> value);
            };

            for (const auto& entry : fs::directory_iterator(drm_path)) {
                const std::string card_name = entry.path().filename().string();
                if (card_name.rfind("card", 0) != 0 ||
                    card_name.find('-') != std::string::npos) {
                    continue;
                }

                const fs::path device_path = entry.path() / "device";

                uint64_t vram_used = 0;
                uint64_t vram_total = 0;
                const bool have_vram =
                    read_sysfs_u64(device_path / "mem_info_vram_used", vram_used) &&
                    read_sysfs_u64(device_path / "mem_info_vram_total", vram_total) &&
                    vram_total > 0;

                const bool is_amd_apu = query_amdgpu_is_apu(entry.path());

                double ratio = -1.0;
                if (is_amd_apu) {
                    uint64_t gtt_used = 0;
                    uint64_t gtt_total = 0;
                    const bool have_gtt =
                        read_sysfs_u64(device_path / "mem_info_gtt_used", gtt_used) &&
                        read_sysfs_u64(device_path / "mem_info_gtt_total", gtt_total) &&
                        gtt_total > 0;

                    uint64_t combined_used = 0;
                    uint64_t combined_total = 0;
                    if (have_vram) {
                        combined_used += vram_used;
                        combined_total += vram_total;
                    }
                    if (have_gtt) {
                        combined_used += gtt_used;
                        combined_total += gtt_total;
                    }
                    const double vulkan_ratio =
                        usage_ratio(combined_used, combined_total);

                    // Use the stricter of Vulkan's combined budget and ROCm's
                    // preferred-pool pressure because this monitor is backend-agnostic.
                    double rocm_ratio = -1.0;
                    if (have_gtt && (!have_vram || gtt_total > vram_total)) {
                        rocm_ratio = usage_ratio(gtt_used, gtt_total);
                    } else if (have_vram) {
                        rocm_ratio = usage_ratio(vram_used, vram_total);
                    }

                    ratio = std::max(vulkan_ratio, rocm_ratio);
                } else if (have_vram) {
                    ratio = usage_ratio(vram_used, vram_total);
                }

                highest_ratio = std::max(highest_ratio, ratio);
            }
        }
    } catch (...) {}
#endif

#ifdef _WIN32
    if (highest_ratio < 0.0) {
        highest_ratio = get_windows_dxgi_vram_usage();
    }
#endif

    return highest_ratio;
}

bool SystemInfo::get_rocm_device_memory(const std::string& arch,
                                        uint64_t& free_bytes,
                                        uint64_t& total_bytes) {
    return system_info_detail::rocm_device_memory_from_sysfs(
        "/sys/class/kfd/kfd/topology/nodes", "/sys/class/drm",
        arch, free_bytes, total_bytes);
}

} // namespace lemon
