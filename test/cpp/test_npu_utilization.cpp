#include "lemon/adapter_live_metrics.h"

#include <cstdio>
#include <optional>
#include <string>

using lemon::AdapterLiveMetrics;
using lemon::npu_percent_from_sample;

namespace {

int failures = 0;

void check(const char* name, bool condition) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
    if (!condition) {
        ++failures;
    }
}

const std::string kNpu = "0x00000000_0x00066381";
const std::string kGpu = "0x00000000_0x00064159";

AdapterLiveMetrics good_sample() {
    AdapterLiveMetrics live;
    live.utilization_ok = true;
    return live;
}

} // namespace

int main() {
    {
        AdapterLiveMetrics live = good_sample();
        live.utilization[kGpu] = 40.0;
        check("no NPU found reports unavailable",
              npu_percent_from_sample(std::nullopt, live) == -1.0);
    }
    {
        AdapterLiveMetrics live;
        live.utilization[kNpu] = 90.0;
        check("NPU with an uncollected engine counter reports unavailable",
              npu_percent_from_sample(kNpu, live) == -1.0);
    }
    {
        AdapterLiveMetrics live = good_sample();
        live.utilization[kGpu] = 40.0;
        check("NPU missing from a good sample reports idle",
              npu_percent_from_sample(kNpu, live) == 0.0);
    }
    {
        AdapterLiveMetrics live = good_sample();
        live.utilization[kNpu] = 93.5;
        live.utilization[kGpu] = 12.0;
        check("busy NPU reports its own adapter's load",
              npu_percent_from_sample(kNpu, live) == 93.5);
    }
    {
        AdapterLiveMetrics live = good_sample();
        live.utilization[kNpu] = 0.0;
        check("NPU at zero reports zero, not unavailable",
              npu_percent_from_sample(kNpu, live) == 0.0);
    }

    if (failures != 0) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("All NPU utilization checks passed\n");
    return 0;
}
