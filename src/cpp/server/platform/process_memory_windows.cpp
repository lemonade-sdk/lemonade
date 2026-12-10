#include <lemon/process_memory.h>

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <psapi.h>

#include <vector>

namespace lemon {
namespace {

// The kernel graphics statistics behind Task Manager's per-process "Dedicated
// GPU memory" and "Shared GPU memory" columns. gdi32 exports them; they are
// resolved at runtime because the import library omits some on older SDKs.
class GraphicsStatistics {
public:
    GraphicsStatistics() {
        HMODULE gdi = GetModuleHandleA("gdi32.dll");
        if (!gdi) gdi = LoadLibraryExA("gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!gdi) return;
        enum_ = reinterpret_cast<EnumFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTEnumAdapters2")));
        query_ = reinterpret_cast<QueryFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTQueryStatistics")));
        close_ = reinterpret_cast<CloseFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTCloseAdapter")));
    }

    // Bytes the process has committed in every GPU memory segment of every
    // adapter: device-local segments and the system-memory aperture segments.
    std::optional<uint64_t> process_committed_bytes(HANDLE process) const {
        if (!enum_ || !query_ || !close_) return std::nullopt;

        D3DKMT_ENUMADAPTERS2 adapters{};
        if (!NT_SUCCESS(enum_(&adapters))) return std::nullopt;
        std::vector<D3DKMT_ADAPTERINFO> infos(adapters.NumAdapters);
        adapters.pAdapters = infos.data();
        if (!NT_SUCCESS(enum_(&adapters))) return std::nullopt;
        infos.resize(adapters.NumAdapters);

        std::optional<uint64_t> total = 0;
        for (const auto& info : infos) {
            if (total) {
                const auto bytes = adapter_committed_bytes(info.AdapterLuid, process);
                total = bytes ? std::optional<uint64_t>(*total + *bytes) : std::nullopt;
            }
            D3DKMT_CLOSEADAPTER close{};
            close.hAdapter = info.hAdapter;
            close_(&close);
        }
        return total;
    }

private:
    using EnumFn = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS2*);
    using QueryFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
    using CloseFn = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);

    std::optional<uint64_t> adapter_committed_bytes(const LUID& luid, HANDLE process) const {
        D3DKMT_QUERYSTATISTICS adapter{};
        adapter.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
        adapter.AdapterLuid = luid;
        if (!NT_SUCCESS(query_(&adapter))) return std::nullopt;

        uint64_t total = 0;
        const ULONG segments = adapter.QueryResult.AdapterInformation.NbSegments;
        for (ULONG segment = 0; segment < segments; ++segment) {
            D3DKMT_QUERYSTATISTICS stats{};
            stats.Type = D3DKMT_QUERYSTATISTICS_PROCESS_SEGMENT;
            stats.AdapterLuid = luid;
            stats.hProcess = process;
            stats.QueryProcessSegment.SegmentId = segment;
            if (!NT_SUCCESS(query_(&stats))) return std::nullopt;
            total += stats.QueryResult.ProcessSegmentInformation.BytesCommitted;
        }
        return total;
    }

    EnumFn enum_ = nullptr;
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
    const std::optional<uint64_t> gpu = graphics.process_committed_bytes(process);
    if (gpu && GetProcessMemoryInfo(process, &counters, sizeof(counters)) &&
        GetExitCodeProcess(process, &exit_code) && exit_code == STILL_ACTIVE) {
        result = static_cast<uint64_t>(counters.WorkingSetSize) + *gpu;
    }
    CloseHandle(process);
    return result;
}

} // namespace lemon
