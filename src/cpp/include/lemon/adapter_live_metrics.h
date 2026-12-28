#pragma once

#include <map>
#include <optional>
#include <string>

namespace lemon {

// One PDH sample of the Windows GPU counters, keyed by adapter LUID token.
struct AdapterLiveMetrics {
    bool utilization_ok = false;                    // engine counter collected
    std::map<std::string, double> utilization;      // luid -> busiest-engine %
    std::map<std::string, double> dedicated_used;   // luid -> dedicated bytes
    std::map<std::string, double> shared_used;      // luid -> shared bytes
};

// PDH lists an engine instance only while some process holds a context on the
// adapter, so an NPU missing from a good sample is idle, not unmeasurable.
inline double npu_percent_from_sample(const std::optional<std::string>& npu_luid,
                                      const AdapterLiveMetrics& live) {
    if (!npu_luid || !live.utilization_ok) return -1.0;
    const auto it = live.utilization.find(*npu_luid);
    return it != live.utilization.end() ? it->second : 0.0;
}

}  // namespace lemon
