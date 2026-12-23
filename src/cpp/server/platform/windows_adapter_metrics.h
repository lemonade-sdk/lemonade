#pragma once

// Vendor-neutral Windows adapter telemetry: adapter identity through D3DKMT and
// DXCore, and live per-adapter utilization and memory through the PDH GPU
// counters.
// Libraries are loaded dynamically so the build needs no vendor SDK.

#ifdef _WIN32

#include <lemon/adapter_live_metrics.h>

#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <dxcore.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace lemon {

namespace windows_adapter_detail {

using LibraryHandle = HMODULE;

inline std::string narrow(const wchar_t* wide) {
    if (!wide) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0,
                                        nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), len, nullptr, nullptr);
    return out;
}

// Canonical adapter key. DXGI LUIDs and PDH "\GPU Engine(..._luid_H_L_...)"
// instance names both route through this, so the two always agree byte-for-byte.
inline std::string luid_token(unsigned long high, unsigned long low) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "0x%08lX_0x%08lX", high, low);
    return buf;
}

inline std::string luid_token(const LUID& luid) {
    return luid_token(static_cast<unsigned long>(luid.HighPart),
                      static_cast<unsigned long>(luid.LowPart));
}

// ---- D3DKMT: kernel adapter capabilities ------------------------------------

class D3dkmtLibrary {
public:
    D3dkmtLibrary() {
        library_ = LoadLibraryExA("gdi32.dll", nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library_) return;
        open_ = sym<OpenFromLuidFn>("D3DKMTOpenAdapterFromLuid");
        query_ = sym<QueryInfoFn>("D3DKMTQueryAdapterInfo");
        close_ = sym<CloseFn>("D3DKMTCloseAdapter");
        enum_ = sym<EnumAdapters3Fn>("D3DKMTEnumAdapters3");
    }

    ~D3dkmtLibrary() {
        if (library_) FreeLibrary(library_);
    }

    D3dkmtLibrary(const D3dkmtLibrary&) = delete;
    D3dkmtLibrary& operator=(const D3dkmtLibrary&) = delete;

    // The Remote Desktop indirect display adapter copies its render GPU's
    // DXGI description (vendor, device, memory), so only the kernel adapter
    // type tells it apart. Unknown types count as GPUs to keep the adapter.
    bool runs_gpu_work(const LUID& luid) const {
        D3DKMT_ADAPTERTYPE type{};
        return !query_adapter(luid, KMTQAITYPE_ADAPTERTYPE, type) ||
               type.RenderSupported || type.ComputeOnly;
    }

    bool adapter_address(const LUID& luid, D3DKMT_ADAPTERADDRESS& address) const {
        return query_adapter(luid, KMTQAITYPE_ADAPTERADDRESS, address);
    }

    bool physical_adapter_count(const LUID& luid, ULONG& count) const {
        D3DKMT_PHYSICAL_ADAPTER_COUNT info{};
        if (!query_adapter(luid, KMTQAITYPE_PHYSICALADAPTERCOUNT, info)) return false;
        count = info.Count;
        return true;
    }

    // NPUs are MCDM compute-only adapters, which neither DXGI nor
    // D3DKMTEnumAdapters2 enumerates.
    std::vector<LUID> compute_only_hardware_adapters() const {
        std::vector<LUID> luids;
        if (!enum_ || !query_ || !close_) return luids;

        // The count can grow between the sizing call and the fill call when an
        // adapter arrives (an RDP session, a driver restart), so retry.
        std::vector<D3DKMT_ADAPTERINFO> infos;
        D3DKMT_ENUMADAPTERS3 enum_args{};
        bool filled = false;
        for (int attempt = 0; attempt < 3 && !filled; ++attempt) {
            enum_args = {};
            enum_args.Filter.IncludeComputeOnly = 1;
            if (!NT_SUCCESS(enum_(&enum_args))) return luids;
            if (enum_args.NumAdapters == 0) return luids;
            infos.assign(enum_args.NumAdapters, D3DKMT_ADAPTERINFO{});
            enum_args.pAdapters = infos.data();
            filled = NT_SUCCESS(enum_(&enum_args));
        }
        if (!filled) return luids;

        for (ULONG i = 0; i < enum_args.NumAdapters; ++i) {
            const D3DKMT_ADAPTERINFO& adapter = infos[i];
            D3DKMT_ADAPTERTYPE type{};
            D3DKMT_QUERYADAPTERINFO info{};
            info.hAdapter = adapter.hAdapter;
            info.Type = KMTQAITYPE_ADAPTERTYPE;
            info.pPrivateDriverData = &type;
            info.PrivateDriverDataSize = sizeof(type);
            if (NT_SUCCESS(query_(&info)) && type.ComputeOnly &&
                !type.SoftwareDevice) {
                luids.push_back(adapter.AdapterLuid);
            }
            D3DKMT_CLOSEADAPTER close{};
            close.hAdapter = adapter.hAdapter;
            close_(&close);
        }
        return luids;
    }

private:
    template <typename T>
    bool query_adapter(const LUID& luid, KMTQUERYADAPTERINFOTYPE kind, T& data) const {
        if (!open_ || !query_ || !close_) return false;
        D3DKMT_OPENADAPTERFROMLUID open{};
        open.AdapterLuid = luid;
        if (!NT_SUCCESS(open_(&open))) return false;

        D3DKMT_QUERYADAPTERINFO info{};
        info.hAdapter = open.hAdapter;
        info.Type = kind;
        info.pPrivateDriverData = &data;
        info.PrivateDriverDataSize = sizeof(data);
        const bool known = NT_SUCCESS(query_(&info));

        D3DKMT_CLOSEADAPTER close{};
        close.hAdapter = open.hAdapter;
        close_(&close);

        return known;
    }

    using OpenFromLuidFn = NTSTATUS(APIENTRY*)(D3DKMT_OPENADAPTERFROMLUID*);
    using QueryInfoFn = NTSTATUS(APIENTRY*)(const D3DKMT_QUERYADAPTERINFO*);
    using CloseFn = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
    using EnumAdapters3Fn = NTSTATUS(APIENTRY*)(D3DKMT_ENUMADAPTERS3*);

    template <typename T>
    T sym(const char* name) const {
        return reinterpret_cast<T>(
            reinterpret_cast<void*>(GetProcAddress(library_, name)));
    }

    LibraryHandle library_ = nullptr;
    OpenFromLuidFn open_ = nullptr;
    QueryInfoFn query_ = nullptr;
    CloseFn close_ = nullptr;
    EnumAdapters3Fn enum_ = nullptr;
};

// ---- DXCore: adapter classification -----------------------------------------

class DxCoreLibrary {
public:
    DxCoreLibrary() {
        library_ = LoadLibraryExA("dxcore.dll", nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (library_) {
            create_ = reinterpret_cast<CreateFactoryFn>(reinterpret_cast<void*>(
                GetProcAddress(library_, "DXCoreCreateAdapterFactory")));
        }
        if (create_) {
            create_(IID_PPV_ARGS(&factory_));
        }
    }

    ~DxCoreLibrary() {
        if (factory_) factory_->Release();
        if (library_) FreeLibrary(library_);
    }

    DxCoreLibrary(const DxCoreLibrary&) = delete;
    DxCoreLibrary& operator=(const DxCoreLibrary&) = delete;

    std::optional<bool> is_integrated(const LUID& luid) const {
        if (!factory_) return std::nullopt;
        IDXCoreAdapter* adapter = nullptr;
        if (FAILED(factory_->GetAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
            !adapter) {
            return std::nullopt;
        }
        std::optional<bool> result;
        bool value = false;
        if (adapter->IsPropertySupported(DXCoreAdapterProperty::IsIntegrated) &&
            SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::IsIntegrated,
                                           &value))) {
            result = value;
        }
        adapter->Release();
        return result;
    }

    // Windows builds with DXCore hardware types report exactly one per adapter,
    // and NPUs declare the NPU type with or without compute shader support.
    // Older builds report none; there, an NPU is told apart from a GPU in MCDM
    // (compute-only) mode by running neither D3D12 graphics nor compute shaders.
    bool is_npu_like(const LUID& luid) const {
        if (!factory_) return false;
        IDXCoreAdapter* adapter = nullptr;
        if (FAILED(factory_->GetAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
            !adapter) {
            return false;
        }
        bool hardware = false;
        const bool known_hardware =
            adapter->IsPropertySupported(DXCoreAdapterProperty::IsHardware) &&
            SUCCEEDED(adapter->GetProperty(DXCoreAdapterProperty::IsHardware,
                                           &hardware));
        bool result = false;
        if (known_hardware && hardware) {
            const bool is_npu = adapter->IsAttributeSupported(kHardwareTypeNpu);
            const bool typed =
                is_npu || adapter->IsAttributeSupported(kHardwareTypeGpu) ||
                adapter->IsAttributeSupported(kHardwareTypeComputeAccelerator) ||
                adapter->IsAttributeSupported(kHardwareTypeMediaAccelerator);
            result = typed ? is_npu
                           : !adapter->IsAttributeSupported(kD3d12Graphics) &&
                                 !adapter->IsAttributeSupported(kD3d12CoreCompute);
        }
        adapter->Release();
        return result;
    }

private:
    // DXCore attribute GUIDs from dxcore_interface.h, spelled out because
    // dxcore.dll is loaded at runtime and its GUIDs are not linked.
    static constexpr GUID kD3d12Graphics = {
        0x0c9ece4d, 0x2f6e, 0x4f01, {0x8c, 0x96, 0xe8, 0x9e, 0x33, 0x1b, 0x47, 0xb1}};
    static constexpr GUID kD3d12CoreCompute = {
        0x248e2800, 0xa793, 0x4724, {0xab, 0xaa, 0x23, 0xa6, 0xde, 0x1b, 0xe0, 0x90}};
    static constexpr GUID kHardwareTypeGpu = {
        0xb69eb219, 0x3ded, 0x4464, {0x97, 0x9f, 0xa0, 0x0b, 0xd4, 0x68, 0x70, 0x06}};
    static constexpr GUID kHardwareTypeComputeAccelerator = {
        0xe0b195da, 0x58ef, 0x4a22, {0x90, 0xf1, 0x1f, 0x28, 0x16, 0x9c, 0xab, 0x8d}};
    static constexpr GUID kHardwareTypeNpu = {
        0xd46140c4, 0xadd7, 0x451b, {0x9e, 0x56, 0x06, 0xfe, 0x8c, 0x3b, 0x58, 0xed}};
    static constexpr GUID kHardwareTypeMediaAccelerator = {
        0x66bdb96a, 0x050b, 0x44c7, {0xa4, 0xfd, 0xd1, 0x44, 0xce, 0x0a, 0xb4, 0x43}};

    using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
    LibraryHandle library_ = nullptr;
    CreateFactoryFn create_ = nullptr;
    IDXCoreAdapterFactory* factory_ = nullptr;
};

// ---- PDH: live utilization and memory usage ---------------------------------

class PdhGpuCounters {
public:
    PdhGpuCounters() {
        library_ = LoadLibraryExA("pdh.dll", nullptr,
                                  LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library_) return;
        open_ = sym<OpenQueryFn>("PdhOpenQueryA");
        add_ = sym<AddCounterFn>("PdhAddEnglishCounterA");
        collect_ = sym<CollectFn>("PdhCollectQueryData");
        format_array_ = sym<FormatArrayFn>("PdhGetFormattedCounterArrayA");
        close_ = sym<CloseQueryFn>("PdhCloseQuery");
        if (!open_ || !add_ || !collect_ || !format_array_ || !close_ ||
            open_(nullptr, 0, &query_) != ERROR_SUCCESS) {
            return;
        }
        const bool util_ok =
            add_(query_, "\\GPU Engine(*)\\Utilization Percentage", 0,
                 &util_counter_) == ERROR_SUCCESS;
        const bool ded_ok =
            add_(query_, "\\GPU Adapter Memory(*)\\Dedicated Usage", 0,
                 &dedicated_counter_) == ERROR_SUCCESS;
        const bool shr_ok =
            add_(query_, "\\GPU Adapter Memory(*)\\Shared Usage", 0,
                 &shared_counter_) == ERROR_SUCCESS;
        if (util_ok || ded_ok || shr_ok) {
            collect_(query_);  // prime: the first collect has no delta to format
            ready_ = true;
        }
    }

    ~PdhGpuCounters() {
        if (query_ && close_) close_(query_);
        if (library_) FreeLibrary(library_);
    }

    PdhGpuCounters(const PdhGpuCounters&) = delete;
    PdhGpuCounters& operator=(const PdhGpuCounters&) = delete;

    bool ready() const { return ready_; }

    AdapterLiveMetrics sample() {
        AdapterLiveMetrics out;
        if (!ready_ || collect_(query_) != ERROR_SUCCESS) return out;

        // GPU Engine instances are per-process-per-engine. Sum each engine's
        // load across processes, then take the busiest engine, so concurrent
        // processes on one engine are not undercounted.
        std::map<std::string, double> per_engine;  // "luid|eng" -> summed %
        out.utilization_ok = for_each_item(
            util_counter_, [&](const std::string& name, double v) {
                const std::string luid = extract_luid(name);
                if (luid.empty()) return;
                per_engine[luid + "|" + extract_engine(name)] += v;
            });
        for (const auto& [key, load] : per_engine) {
            const std::string luid = key.substr(0, key.find('|'));
            const double clamped = load > 100.0 ? 100.0 : load;
            double& slot = out.utilization[luid];
            if (clamped > slot) slot = clamped;
        }

        accumulate_by_luid(dedicated_counter_, out.dedicated_used);
        accumulate_by_luid(shared_counter_, out.shared_used);
        return out;
    }

private:
    using OpenQueryFn = PDH_STATUS(WINAPI*)(LPCSTR, DWORD_PTR, PDH_HQUERY*);
    using AddCounterFn =
        PDH_STATUS(WINAPI*)(PDH_HQUERY, LPCSTR, DWORD_PTR, PDH_HCOUNTER*);
    using CollectFn = PDH_STATUS(WINAPI*)(PDH_HQUERY);
    using FormatArrayFn = PDH_STATUS(WINAPI*)(PDH_HCOUNTER, DWORD, LPDWORD,
                                              LPDWORD,
                                              PDH_FMT_COUNTERVALUE_ITEM_A*);
    using CloseQueryFn = PDH_STATUS(WINAPI*)(PDH_HQUERY);

    template <typename T>
    T sym(const char* name) const {
        return library_ ? reinterpret_cast<T>(reinterpret_cast<void*>(
                              GetProcAddress(library_, name)))
                        : nullptr;
    }

    // Instance names look like "pid_1234_luid_0x00000000_0x0002AEB3_phys_0_...".
    static std::string extract_luid(const std::string& name) {
        const size_t tag = name.find("luid_");
        if (tag == std::string::npos) return {};
        unsigned long high = 0, low = 0;
        if (std::sscanf(name.c_str() + tag, "luid_%lx_%lx", &high, &low) != 2)
            return {};
        return luid_token(high, low);
    }

    // The "phys_N_eng_M" tail identifies a physical engine on the adapter.
    static std::string extract_engine(const std::string& name) {
        const size_t phys = name.find("phys_");
        return phys == std::string::npos ? std::string() : name.substr(phys);
    }

    void accumulate_by_luid(PDH_HCOUNTER counter,
                            std::map<std::string, double>& out) {
        for_each_item(counter, [&](const std::string& name, double v) {
            const std::string luid = extract_luid(name);
            if (!luid.empty()) out[luid] += v;
        });
    }

    // Returns whether the counter's values could be read, so a caller can tell
    // a read that found no instances apart from one that failed.
    template <typename Fn>
    bool for_each_item(PDH_HCOUNTER counter, Fn&& fn) {
        if (!counter) return false;
        DWORD buffer_size = 0;
        DWORD item_count = 0;
        const PDH_STATUS sized = format_array_(counter, PDH_FMT_DOUBLE,
                                               &buffer_size, &item_count, nullptr);
        if (sized == ERROR_SUCCESS && item_count == 0) return true;
        if (sized != PDH_MORE_DATA || buffer_size == 0) return false;
        std::vector<unsigned char> buffer(buffer_size);
        auto* items =
            reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_A*>(buffer.data());
        if (format_array_(counter, PDH_FMT_DOUBLE, &buffer_size, &item_count,
                          items) != ERROR_SUCCESS) {
            return false;
        }
        for (DWORD i = 0; i < item_count; ++i) {
            const auto& item = items[i];
            if (item.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                item.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA) {
                continue;
            }
            if (item.szName && item.FmtValue.doubleValue >= 0.0)
                fn(std::string(item.szName), item.FmtValue.doubleValue);
        }
        return true;
    }

    LibraryHandle library_ = nullptr;
    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER util_counter_ = nullptr;
    PDH_HCOUNTER dedicated_counter_ = nullptr;
    PDH_HCOUNTER shared_counter_ = nullptr;
    OpenQueryFn open_ = nullptr;
    AddCounterFn add_ = nullptr;
    CollectFn collect_ = nullptr;
    FormatArrayFn format_array_ = nullptr;
    CloseQueryFn close_ = nullptr;
    bool ready_ = false;
};

// Kept alive for the process so utilization has a delta between polls. Leaked
// intentionally: the OS reclaims the handles at exit, avoiding a static-dtor
// race against an in-flight sample().
inline PdhGpuCounters& pdh_counters() {
    static auto* instance = new PdhGpuCounters();
    return *instance;
}

inline std::mutex& pdh_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

// Utilization is a rate over the interval between collects, so GPU and NPU
// readings taken back to back in one poll share a sample rather than the
// second one measuring only the few milliseconds since the first.
inline AdapterLiveMetrics sample_live_metrics() {
    constexpr auto kReuseWindow = std::chrono::milliseconds(250);
    static auto* last = new AdapterLiveMetrics();
    static std::chrono::steady_clock::time_point last_time{};

    std::lock_guard<std::mutex> lock(pdh_mutex());
    auto& pdh = pdh_counters();
    if (!pdh.ready()) return AdapterLiveMetrics{};
    const auto now = std::chrono::steady_clock::now();
    if (last_time != std::chrono::steady_clock::time_point{} &&
        now - last_time < kReuseWindow) {
        return *last;
    }
    *last = pdh.sample();
    last_time = now;
    return *last;
}

inline std::optional<std::string> find_npu_luid() {
    const D3dkmtLibrary d3dkmt;
    const std::vector<LUID> candidates = d3dkmt.compute_only_hardware_adapters();
    if (candidates.empty()) return std::nullopt;
    const DxCoreLibrary dxcore;
    for (const LUID& luid : candidates) {
        if (dxcore.is_npu_like(luid)) return luid_token(luid);
    }
    return std::nullopt;
}

// Enumerating adapters opens a kernel handle to each one, so the NPU's LUID is
// looked up again only after the cache expires, not on every poll.
inline std::optional<std::string> cached_npu_luid() {
    constexpr auto kRefresh = std::chrono::seconds(30);
    static auto* m = new std::mutex();
    static auto* cached = new std::optional<std::string>();
    static std::chrono::steady_clock::time_point checked_at{};

    std::lock_guard<std::mutex> lock(*m);
    const auto now = std::chrono::steady_clock::now();
    if (checked_at == std::chrono::steady_clock::time_point{} ||
        now - checked_at >= kRefresh) {
        *cached = find_npu_luid();
        checked_at = now;
    }
    return *cached;
}

}  // namespace windows_adapter_detail

inline double query_npu_utilization() {
    const std::optional<std::string> npu = windows_adapter_detail::cached_npu_luid();
    if (!npu) return -1.0;
    return npu_percent_from_sample(npu, windows_adapter_detail::sample_live_metrics());
}

}  // namespace lemon

#endif  // _WIN32
