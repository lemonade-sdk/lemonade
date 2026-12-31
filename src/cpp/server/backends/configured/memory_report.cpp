#include "lemon/backends/configured/memory_report.h"

#include <cctype>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace lemon::backends {
namespace {

using json = nlohmann::json;

std::string ascii_lower(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::uint64_t require_non_negative_u64(const json& value, const char* field) {
    if (value.is_number_unsigned()) {
        return value.get<std::uint64_t>();
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value >= 0) {
            return static_cast<std::uint64_t>(signed_value);
        }
    }
    throw std::invalid_argument(std::string(field) + " must be a non-negative integer");
}

std::uint64_t saturating_add(std::uint64_t lhs, std::uint64_t rhs) {
    const auto max_u64 = (std::numeric_limits<std::uint64_t>::max)();
    return rhs > max_u64 - lhs ? max_u64 : lhs + rhs;
}

} // namespace

MemoryReport parse_memory_report(const json& body) {
    if (!body.is_object()) {
        throw std::invalid_argument("memory report body must be an object");
    }

    MemoryReport report;

    if (body.contains("devices")) {
        const auto& devices_json = body.at("devices");
        if (!devices_json.is_null() && !devices_json.is_array()) {
            throw std::invalid_argument("devices must be an array");
        }
        if (devices_json.is_array()) {
            std::unordered_set<std::string> seen_uuids;
            for (const auto& dev : devices_json) {
                if (!dev.is_object()) {
                    throw std::invalid_argument("device entry must be an object");
                }
                if (!dev.contains("uuid") || !dev.at("uuid").is_string() ||
                    dev.at("uuid").get<std::string>().empty()) {
                    throw std::invalid_argument("device uuid missing or empty");
                }
                const std::string uuid = dev.at("uuid").get<std::string>();
                if (!seen_uuids.insert(ascii_lower(uuid)).second) {
                    throw std::invalid_argument("duplicate device uuid: " + uuid);
                }
                if (!dev.contains("bytes")) {
                    throw std::invalid_argument("device bytes missing");
                }
                const std::uint64_t bytes = require_non_negative_u64(dev.at("bytes"), "device bytes");

                bool evictable = false;
                if (dev.contains("evictable") && !dev.at("evictable").is_null()) {
                    if (!dev.at("evictable").is_boolean()) {
                        throw std::invalid_argument("device evictable must be a boolean");
                    }
                    evictable = dev.at("evictable").get<bool>();
                }

                report.devices.push_back({uuid, bytes, evictable});
            }
        }
    }

    if (body.contains("pinned_host")) {
        report.pinned_host = require_non_negative_u64(body.at("pinned_host"), "pinned_host");
    }
    if (body.contains("remote")) {
        report.remote = require_non_negative_u64(body.at("remote"), "remote");
    }
    if (body.contains("disk")) {
        report.disk = require_non_negative_u64(body.at("disk"), "disk");
    }

    return report;
}

std::uint64_t local_bytes(const MemoryReport& report) {
    std::uint64_t sum = report.pinned_host;
    for (const auto& dev : report.devices) {
        sum = saturating_add(sum, dev.bytes);
    }
    return sum;
}

std::uint64_t device_bytes(const MemoryReport& report, const std::string& uuid) {
    const std::string target = ascii_lower(uuid);
    for (const auto& dev : report.devices) {
        if (ascii_lower(dev.uuid) == target) {
            return dev.bytes;
        }
    }
    return 0;
}

json memory_telemetry(const json& body) {
    try {
        const MemoryReport report = parse_memory_report(body);
        json devices = json::array();
        for (const auto& dev : report.devices) {
            devices.push_back({{"uuid", dev.uuid}, {"bytes", dev.bytes}, {"evictable", dev.evictable}});
        }
        return {
            {"devices", std::move(devices)},
            {"pinned_host", report.pinned_host},
            {"remote", report.remote},
            {"disk", report.disk},
            {"local_bytes", local_bytes(report)}
        };
    } catch (const std::exception& e) {
        return {{"error", e.what()}};
    }
}

json budget_request(const std::string& uuid, std::int64_t mib) {
    if (uuid.empty()) {
        throw std::invalid_argument("budget request device uuid must not be empty");
    }
    if (mib < 0) {
        throw std::invalid_argument("budget request mib must be non-negative");
    }
    return {{"device", uuid}, {"mib", mib}};
}

BudgetResult parse_budget_reply(const json& body) {
    if (!body.is_object()) {
        throw std::invalid_argument("budget reply must be an object");
    }
    if (!body.contains("accepted") || !body.at("accepted").is_boolean()) {
        throw std::invalid_argument("budget reply accepted must be a boolean");
    }
    const bool accepted = body.at("accepted").get<bool>();
    if (accepted) {
        if (!body.contains("now_bytes")) {
            throw std::invalid_argument("accepted budget reply missing now_bytes");
        }
        return {true, require_non_negative_u64(body.at("now_bytes"), "now_bytes"), ""};
    }
    std::string reason;
    if (body.contains("reason") && body.at("reason").is_string()) {
        reason = body.at("reason").get<std::string>();
    }
    return {false, 0, std::move(reason)};
}

} // namespace lemon::backends
