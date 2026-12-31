#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace lemon::backends {

struct DeviceMemory {
    std::string uuid;
    std::uint64_t bytes = 0;
    bool evictable = false;
};

struct MemoryReport {
    std::vector<DeviceMemory> devices;
    std::uint64_t pinned_host = 0;
    std::uint64_t remote = 0;
    std::uint64_t disk = 0;
};

struct BudgetResult {
    bool accepted = false;
    std::uint64_t now_bytes = 0;
    std::string reason;
};

MemoryReport parse_memory_report(const nlohmann::json& body);
std::uint64_t local_bytes(const MemoryReport& report);
std::uint64_t device_bytes(const MemoryReport& report, const std::string& uuid);
nlohmann::json memory_telemetry(const nlohmann::json& body);
nlohmann::json budget_request(const std::string& uuid, std::int64_t mib);
BudgetResult parse_budget_reply(const nlohmann::json& body);

} // namespace lemon::backends
