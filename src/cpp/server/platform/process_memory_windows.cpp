#include <lemon/process_memory.h>

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <psapi.h>

#include <cstdint>
#include <vector>

namespace lemon {
namespace {

// The kernel graphics statistics behind Task Manager's per-process "Dedicated
// GPU memory" and "Shared GPU memory" columns, for GPUs and NPUs alike. gdi32 exports them; they are
// resolved at runtime because the import library omits some on older SDKs.
class GraphicsStatistics {
public:
    GraphicsStatistics() {
        HMODULE gdi = GetModuleHandleA("gdi32.dll");
        if (!gdi) gdi = LoadLibraryExA("gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!gdi) return;
        enum2_ = reinterpret_cast<Enum2Fn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTEnumAdapters2")));
        enum3_ = reinterpret_cast<Enum3Fn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTEnumAdapters3")));
        query_ = reinterpret_cast<QueryFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTQueryStatistics")));
        close_ = reinterpret_cast<CloseFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
    }

    struct Committed {
        uint64_t dedicated = 0;  // device-local segments
        uint64_t shared = 0;     // system-memory aperture segments
    };

    // Bytes the process has committed in the GPU memory segments of every adapter.
    std::optional<Committed> process_committed(HANDLE process) const {
        if (!query_ || !close_) return std::nullopt;
        const std::optional<std::vector<D3DKMT_ADAPTERINFO>> infos = enumerate();
        if (!infos) return std::nullopt;

        std::optional<Committed> total = Committed{};
        for (const auto& info : *infos) {
            if (total && !add_adapter_committed(info.AdapterLuid, process, *total)) {
                total.reset();
            }
            D3DKMT_CLOSEADAPTER close{};
            close.hAdapter = info.hAdapter;
            close_(&close);
        }
        return total;
    }

private:
    using Enum2Fn = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS2*);
    using Enum3Fn = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS3*);

    // EnumAdapters2 lists only graphics adapters; EnumAdapters3 can include
    // compute-only adapters such as the NPU, on Windows versions that have it.
    std::optional<std::vector<D3DKMT_ADAPTERINFO>> enumerate() const {
        if (enum3_) {
            D3DKMT_ENUMADAPTERS3 adapters{};
            adapters.Filter.IncludeComputeOnly = 1;
            if (NT_SUCCESS(enum3_(&adapters))) {
                std::vector<D3DKMT_ADAPTERINFO> infos(adapters.NumAdapters);
                adapters.pAdapters = infos.data();
                if (!NT_SUCCESS(enum3_(&adapters))) return std::nullopt;
                infos.resize(adapters.NumAdapters);
                return infos;
            }
        }
        if (!enum2_) return std::nullopt;
        D3DKMT_ENUMADAPTERS2 adapters{};
        if (!NT_SUCCESS(enum2_(&adapters))) return std::nullopt;
        std::vector<D3DKMT_ADAPTERINFO> infos(adapters.NumAdapters);
        adapters.pAdapters = infos.data();
        if (!NT_SUCCESS(enum2_(&adapters))) return std::nullopt;
        infos.resize(adapters.NumAdapters);
        return infos;
    }
    using QueryFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
    using CloseFn = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);

    bool add_adapter_committed(const LUID& luid, HANDLE process, Committed& total) const {
        // Fails for an adapter the process has never opened: it holds nothing there.
        D3DKMT_QUERYSTATISTICS uses{};
        uses.Type = D3DKMT_QUERYSTATISTICS_PROCESS_ADAPTER;
        uses.AdapterLuid = luid;
        uses.hProcess = process;
        if (!NT_SUCCESS(query_(&uses))) return true;

        D3DKMT_QUERYSTATISTICS adapter{};
        adapter.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
        adapter.AdapterLuid = luid;
        if (!NT_SUCCESS(query_(&adapter))) return false;

        const ULONG segments = adapter.QueryResult.AdapterInformation.NbSegments;
        for (ULONG segment = 0; segment < segments; ++segment) {
            D3DKMT_QUERYSTATISTICS info{};
            info.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
            info.AdapterLuid = luid;
            info.QuerySegment.SegmentId = segment;
            D3DKMT_QUERYSTATISTICS stats{};
            stats.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT;
            stats.AdapterLuid = luid;
            stats.hProcess = process;
            stats.QueryProcessSegment.SegmentId = segment;
            if (!NT_SUCCESS(query_(&info)) || !NT_SUCCESS(query_(&stats))) return false;
            const uint64_t bytes = stats.QueryResult.ProcessSegmentInformation.BytesCommitted;
            if (info.QueryResult.SegmentInformation.Aperture) {
                total.shared += bytes;
            } else {
                total.dedicated += bytes;
            }
        }
        return true;
    }

    Enum2Fn enum2_ = nullptr;
    Enum3Fn enum3_ = nullptr;
    QueryFn query_ = nullptr;
    CloseFn close_ = nullptr;
};

} // namespace

std::optional<uint64_t> sample_process_memory_bytes(int pid) {
    if (pid <= 0) return std::nullopt;
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE,
                                 static_cast<DWORD>(pid));
    if (!process) return std::nullopt;

    static const GraphicsStatistics graphics;
    std::optional<uint64_t> result;
    PROCESS_MEMORY_COUNTERS counters{};
    DWORD exit_code = 0;
    const auto gpu = graphics.process_committed(process);
    if (gpu && GetProcessMemoryInfo(process, &counters, sizeof(counters)) &&
        GetExitCodeProcess(process, &exit_code) && exit_code == STILL_ACTIVE) {
        // Shared GPU memory is system RAM, and the pages the process maps are in
        // its working set too: on a Radeon 8060S, Vulkan's 5.8 GB of shared
        // memory raised the working set by the same amount, while HIP mapped
        // only part of its 6.0 GB. Dedicated memory is outside the working set.
        const uint64_t working_set = counters.WorkingSetSize;
        result = (working_set > gpu->shared ? working_set : gpu->shared) + gpu->dedicated;
    }
    CloseHandle(process);
    return result;
}

} // namespace lemon
