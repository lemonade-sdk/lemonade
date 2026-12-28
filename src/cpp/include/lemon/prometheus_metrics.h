#pragma once

#include <map>
#include <string>

#include "router.h"

namespace lemon {

struct SystemMetrics {
    double cpu_percent = -1.0;
    double gpu_percent = -1.0;
    double vram_gb = -1.0;
    double npu_percent = -1.0;
};

std::string build_prometheus_metrics(Router& router, const SystemMetrics& system_metrics);

// One sample line from a backend's /metrics, renamed lemonade_<prefix>_<name> and given
// Lemonade's labels. A backend label that Lemonade also sets is renamed exported_<name>, as
// Prometheus does, since a repeated label name makes Prometheus reject the whole scrape.
// Empty when the line is not a sample.
std::string rewrite_backend_metric_sample(const std::string& line,
                                          const std::map<std::string, std::string>& labels,
                                          const std::string& prefix);

} // namespace lemon
