#include <lemon/process_memory.h>

#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace lemon {
namespace {

struct GpuMemory {
    uint64_t dedicated = 0;
    uint64_t shared = 0;
    uint64_t committed = 0;
};

// Sums a counter over the process's instances, one per adapter it opened.
std::optional<uint64_t> sum_instances(PDH_HCOUNTER counter) {
    DWORD size = 0;
    DWORD count = 0;
    const PDH_STATUS status =
        PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, nullptr);
    if (status == ERROR_SUCCESS || status == PDH_NO_DATA || status == PDH_CSTATUS_NO_INSTANCE) {
        return 0;
    }
    if (status != PDH_MORE_DATA) return std::nullopt;
    std::vector<unsigned char> buffer(size);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_LARGE, &size, &count, items) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    uint64_t total = 0;
    for (DWORD i = 0; i < count; ++i) {
        const DWORD item_status = items[i].FmtValue.CStatus;
        if (item_status != PDH_CSTATUS_VALID_DATA && item_status != PDH_CSTATUS_NEW_DATA) {
            return std::nullopt;
        }
        total += static_cast<uint64_t>(items[i].FmtValue.largeValue);
    }
    return total;
}

// The counters behind Task Manager's per-process GPU memory, for GPUs and NPUs alike.
std::optional<GpuMemory> read_gpu_memory(int pid) {
    PDH_HQUERY query = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return std::nullopt;
    const std::wstring prefix = L"\\GPU Process Memory(pid_" + std::to_wstring(pid) + L"_*)\\";
    PDH_HCOUNTER dedicated = nullptr;
    PDH_HCOUNTER shared = nullptr;
    PDH_HCOUNTER committed = nullptr;
    std::optional<GpuMemory> result;
    if (PdhAddEnglishCounterW(query, (prefix + L"Dedicated Usage").c_str(), 0, &dedicated) ==
            ERROR_SUCCESS &&
        PdhAddEnglishCounterW(query, (prefix + L"Shared Usage").c_str(), 0, &shared) ==
            ERROR_SUCCESS &&
        PdhAddEnglishCounterW(query, (prefix + L"Total Committed").c_str(), 0, &committed) ==
            ERROR_SUCCESS &&
        PdhCollectQueryData(query) == ERROR_SUCCESS) {
        const std::optional<uint64_t> d = sum_instances(dedicated);
        const std::optional<uint64_t> s = sum_instances(shared);
        const std::optional<uint64_t> c = sum_instances(committed);
        if (d && s && c) result = GpuMemory{*d, *s, *c};
    }
    PdhCloseQuery(query);
    return result;
}

} // namespace

std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    if (pid <= 0) return std::nullopt;
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE,
                                 static_cast<DWORD>(pid));
    if (!process) return std::nullopt;

    std::optional<uint64_t> result;
    PROCESS_MEMORY_COUNTERS counters{};
    DWORD exit_code = 0;
    const std::optional<GpuMemory> gpu = read_gpu_memory(pid);
    if (gpu && GetProcessMemoryInfo(process, &counters, sizeof(counters)) &&
        GetExitCodeProcess(process, &exit_code) && exit_code == STILL_ACTIVE) {
        // The working set includes whatever part of shared GPU memory the process
        // maps: all of it for Vulkan, only some for HIP. Committed memory that is
        // resident in neither segment still takes RAM: on a Strix Halo with a large
        // carve-out, Vulkan's weights and KV cache are committed but not resident.
        const uint64_t not_shared = gpu->committed > gpu->shared ? gpu->committed - gpu->shared : 0;
        result = std::max<uint64_t>(counters.WorkingSetSize, gpu->shared) +
                 std::max(gpu->dedicated, not_shared);
    }
    CloseHandle(process);
    return result;
}

} // namespace lemon
