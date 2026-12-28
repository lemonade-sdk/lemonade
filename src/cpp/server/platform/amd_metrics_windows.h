#pragma once

// AMD GPU telemetry for Windows system-stats, via DXGI, on top of the
// vendor-neutral D3DKMT, DXCore and PDH helpers in windows_adapter_metrics.h.
// Libraries are loaded dynamically so the build needs no vendor SDK.

#ifdef _WIN32

#include "windows_adapter_metrics.h"

#include <lemon/system_metrics_platform.h>

#include <windows.h>
#include <dxgi.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace lemon {

namespace amd_metrics_detail {

using windows_adapter_detail::D3dkmtLibrary;
using windows_adapter_detail::DxCoreLibrary;
using windows_adapter_detail::LibraryHandle;
using windows_adapter_detail::luid_token;
using windows_adapter_detail::narrow;
using windows_adapter_detail::sample_live_metrics;

constexpr unsigned int kAmdVendorId = 0x1002;

struct AmdAdapter {
    std::string id;          // "amd:<luid>"
    std::string name;
    std::string luid;        // matches PDH instance-name LUIDs
    double memory_total_gb = -1.0;
    std::optional<bool> integrated;  // nullopt when DXCore can't classify it
};

// ---- DXGI: adapter identity and memory capacity -----------------------------

class DxgiLibrary {
public:
    DxgiLibrary() {
        char system_dir[MAX_PATH] = {};
        const UINT len = GetSystemDirectoryA(system_dir, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const std::string path = std::string(system_dir) + "\\dxgi.dll";
            library_ = LoadLibraryExA(path.c_str(), nullptr,
                                      LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (library_) {
            create_ = reinterpret_cast<CreateFactory1Fn>(
                reinterpret_cast<void*>(
                    GetProcAddress(library_, "CreateDXGIFactory1")));
        }
    }

    ~DxgiLibrary() {
        if (library_) FreeLibrary(library_);
    }

    DxgiLibrary(const DxgiLibrary&) = delete;
    DxgiLibrary& operator=(const DxgiLibrary&) = delete;

    bool ready() const { return create_ != nullptr; }

    std::vector<AmdAdapter> query_adapters(const DxCoreLibrary& dxcore,
                                           const D3dkmtLibrary& d3dkmt) const {
        std::vector<AmdAdapter> adapters;
        if (!create_) return adapters;

        IDXGIFactory1* factory = nullptr;
        if (FAILED(create_(__uuidof(IDXGIFactory1),
                           reinterpret_cast<void**>(&factory))) ||
            !factory) {
            return adapters;
        }

        IDXGIAdapter1* adapter1 = nullptr;
        for (UINT i = 0;
             factory->EnumAdapters1(i, &adapter1) != DXGI_ERROR_NOT_FOUND; ++i) {
            if (!adapter1) continue;

            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter1->GetDesc1(&desc)) &&
                desc.VendorId == kAmdVendorId &&
                (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                d3dkmt.runs_gpu_work(desc.AdapterLuid)) {
                adapters.push_back(
                    make_adapter(desc, dxcore.is_integrated(desc.AdapterLuid)));
            }
            adapter1->Release();
            adapter1 = nullptr;
        }
        factory->Release();
        return adapters;
    }

private:
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);

    static AmdAdapter make_adapter(const DXGI_ADAPTER_DESC1& desc,
                                   std::optional<bool> integrated) {
        AmdAdapter entry;
        entry.luid = luid_token(desc.AdapterLuid);
        entry.id = "amd:" + entry.luid;
        entry.name = narrow(desc.Description);
        entry.integrated = integrated;

        if (!integrated) return entry;  // unclassified: no reliable capacity
        // A UMA adapter's capacity is both pools, matching its combined usage.
        const uint64_t total = *integrated
            ? desc.DedicatedVideoMemory + desc.SharedSystemMemory
            : desc.DedicatedVideoMemory;
        if (total > 0) entry.memory_total_gb = total / BYTES_PER_GIB;
        return entry;
    }

    LibraryHandle library_ = nullptr;
    CreateFactory1Fn create_ = nullptr;
};

}  // namespace amd_metrics_detail

inline std::vector<GpuDeviceMetrics> query_amd_gpu_metrics() {
    using namespace amd_metrics_detail;

    DxgiLibrary dxgi;
    if (!dxgi.ready()) return {};
    DxCoreLibrary dxcore;
    D3dkmtLibrary d3dkmt;
    const auto adapters = dxgi.query_adapters(dxcore, d3dkmt);
    if (adapters.empty()) return {};

    const AdapterLiveMetrics live = sample_live_metrics();

    std::vector<GpuDeviceMetrics> result;
    result.reserve(adapters.size());
    for (const auto& adapter : adapters) {
        const bool integrated = adapter.integrated.value_or(false);

        GpuDeviceMetrics gpu;
        gpu.id = adapter.id;
        gpu.vendor = "amd";
        gpu.name = adapter.name.empty() ? "AMD GPU" : adapter.name;
        gpu.memory_type = !adapter.integrated ? "unknown"
                        : integrated          ? "shared"
                                              : "dedicated";
        gpu.memory_total_gb = adapter.memory_total_gb;

        if (const auto it = live.utilization.find(adapter.luid);
            it != live.utilization.end()) {
            gpu.gpu_percent = it->second;
        }

        // Counter selection needs a known memory pool. A UMA adapter spans both
        // pools, so report usage only when both readings are present.
        if (adapter.integrated) {
            const auto ded = live.dedicated_used.find(adapter.luid);
            const auto shr = live.shared_used.find(adapter.luid);
            const bool has_ded = ded != live.dedicated_used.end();
            const bool has_shr = shr != live.shared_used.end();
            if (integrated && has_ded && has_shr) {
                gpu.memory_used_gb = (ded->second + shr->second) / BYTES_PER_GIB;
            } else if (!integrated && has_ded) {
                gpu.memory_used_gb = ded->second / BYTES_PER_GIB;
            }
        }

        result.push_back(std::move(gpu));
    }
    return result;
}

}  // namespace lemon

#endif  // _WIN32
