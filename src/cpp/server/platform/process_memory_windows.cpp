#include <lemon/process_memory.h>

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <psapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#pragma comment(lib, "pdh.lib")

#include <algorithm>
#include <cstdio>
#include <string>
#include <cstdint>
#include <vector>

namespace lemon {
namespace {

// Resolved at runtime because older SDK import libraries omit some of these exports.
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
        uint64_t dedicated = 0;
        uint64_t shared = 0;
    };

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
    using QueryFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
    using CloseFn = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);

    // Only EnumAdapters3 lists compute-only adapters such as the NPU.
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

    bool add_adapter_committed(const LUID& luid, HANDLE process, Committed& total) const {
        // Fails for an adapter the process never opened, which holds nothing.
        D3DKMT_QUERYSTATISTICS uses{};
        uses.Type = D3DKMT_QUERYSTATISTICS_PROCESS_ADAPTER;
        uses.AdapterLuid = luid;
        uses.hProcess = process;
        if (!NT_SUCCESS(query_(&uses))) return true;
        {  // DEBUG: temporary
            const auto& c = uses.QueryResult.ProcessAdapterInformation.CommitmentData;
            unsigned long long pref = 0;
            for (ULONG64 b : c.BytesBySegmentPreference) pref += b;
            std::fprintf(stderr, "MEMDEBUG luid=%lx:%lx commit_by_pref=%llu evicted=%llu vmusage=%lu\n",
                         luid.HighPart, luid.LowPart, pref,
                         (unsigned long long)c.TotalBytesEvictedFromProcess,
                         uses.QueryResult.ProcessAdapterInformation.VirtualMemoryUsage);
        }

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
            std::fprintf(stderr, "MEMDEBUG  seg=%lu aperture=%lu proc_committed=%llu seg_commit_limit=%llu seg_committed=%llu seg_resident=%llu\n",
                         segment, info.QueryResult.SegmentInformation.Aperture,
                         (unsigned long long)bytes,
                         (unsigned long long)info.QueryResult.SegmentInformation.CommitLimit,
                         (unsigned long long)info.QueryResult.SegmentInformation.BytesCommitted,
                         (unsigned long long)info.QueryResult.SegmentInformation.BytesResident);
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
    {  // DEBUG: temporary
        static HMODULE gdi = GetModuleHandleA("gdi32.dll");
        using QueryFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYSTATISTICS*);
        static auto query = reinterpret_cast<QueryFn>(
            reinterpret_cast<void*>(GetProcAddress(gdi, "D3DKMTQueryStatistics")));
        D3DKMT_QUERYSTATISTICS q{};
        q.Type = D3DKMT_QUERYSTATISTICS_PROCESS;
        q.hProcess = process;
        const NTSTATUS st = query ? query(&q) : -1;
        const auto& m = q.QueryResult.ProcessInformation.SystemMemory;
        std::fprintf(stderr,
                     "MEMDEBUG process st=%ld alloc=%llu reserved=%llu wc_alloc=%llu cached_alloc=%llu section_alloc=%llu\n",
                     (long)st, (unsigned long long)m.BytesAllocated, (unsigned long long)m.BytesReserved,
                     (unsigned long long)m.WriteCombinedBytesAllocated,
                     (unsigned long long)m.CachedBytesAllocated, (unsigned long long)m.SectionBytesAllocated);
        LARGE_INTEGER f, t0, t1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        PDH_HQUERY pq = nullptr;
        unsigned long long committed = 0;
        PDH_STATUS ps = PdhOpenQueryW(nullptr, 0, &pq);
        if (ps == ERROR_SUCCESS) {
            PDH_HCOUNTER c = nullptr;
            const std::wstring path = L"\\GPU Process Memory(pid_" + std::to_wstring(pid) + L"_*)\\Total Committed";
            ps = PdhAddEnglishCounterW(pq, path.c_str(), 0, &c);
            if (ps == ERROR_SUCCESS) ps = PdhCollectQueryData(pq);
            if (ps == ERROR_SUCCESS) {
                DWORD size = 0, count = 0;
                ps = PdhGetFormattedCounterArrayW(c, PDH_FMT_LARGE, &size, &count, nullptr);
                if (ps == PDH_MORE_DATA) {
                    std::vector<unsigned char> buf(size);
                    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
                    ps = PdhGetFormattedCounterArrayW(c, PDH_FMT_LARGE, &size, &count, items);
                    for (DWORD i = 0; ps == ERROR_SUCCESS && i < count; ++i) committed += items[i].FmtValue.largeValue;
                }
            }
            PdhCloseQuery(pq);
        }
        QueryPerformanceCounter(&t1);
        std::fprintf(stderr, "MEMDEBUG pdh status=0x%lx total_committed=%llu ms=%.2f\n", (unsigned long)ps, committed,
                     1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart);
        std::fflush(stderr);
    }
    if (gpu && GetProcessMemoryInfo(process, &counters, sizeof(counters)) &&
        GetExitCodeProcess(process, &exit_code) && exit_code == STILL_ACTIVE) {
        // The working set includes whatever part of shared GPU memory the process
        // maps: all of it for Vulkan, only some for HIP.
        result = std::max<uint64_t>(counters.WorkingSetSize, gpu->shared) + gpu->dedicated;
        std::fprintf(stderr, "MEMDEBUG pid=%d ws=%llu shared=%llu dedicated=%llu\n", pid,
                     (unsigned long long)counters.WorkingSetSize,
                     (unsigned long long)gpu->shared, (unsigned long long)gpu->dedicated);
        std::fflush(stderr);
    }
    CloseHandle(process);
    return result;
}

} // namespace lemon
