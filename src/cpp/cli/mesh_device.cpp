#include "lemon_cli/mesh_device.h"

#include <lemon/nexus_wire.h>
#include <lemon/utils/string_utils.h>
#include <lemon/utils/url_utils.h>

#include <algorithm>
#include <cctype>

namespace lemon_cli {

namespace {

namespace field = lemon::nexus_access::field;
using lemon::nexus_access::Operation;
using lemon::utils::fill;

constexpr const char* kLoopbackName = "localhost";
constexpr const char* kMsgMeshOff = "The mesh is off on this server. Turn on Lemonade Nexus there first.";
constexpr const char* kMsgPortNotRunning =
    "The mesh port is not running on this server, so no device can be reached through it.";
constexpr const char* kMsgNoGroupDomain = "This server's mesh port has no group domain yet, so it cannot name other devices";
const std::string kMsgSelectionOnly = fill(". Its selection (POST {}) is the only way to reach one through it.",
                                           {lemon::nexus_access::nexus_route(Operation::Selection)});
constexpr const char* kMsgAmbiguous = "More than one device is named {}:";
constexpr const char* kMsgPassNodeId = ". Pass the node id of the one you want instead.";
constexpr const char* kMsgNoneReachable = "No other device is online and reachable through the mesh right now.";
constexpr const char* kMsgReachable = "Devices reachable through the mesh: {}.";
constexpr const char* kMsgMemberUnreachable =
    "The device {} is in your group but is offline, not a Lemonade server, or not one this device may connect to. {}";
constexpr const char* kMsgUnknownDevice = "No device in your group is named {}. {}";
constexpr const char* kMsgSelfDevice = "{} is this device; using its Lemonade server directly.";
constexpr const char* kMsgViaMeshPort = "Using {} through the mesh port: {}";

constexpr const char* kNexusHostsHeader = "Nexus hosts:\n";
constexpr const char* kReportServerUnread =
    "  The local Lemonade server could not be read ({}), so the mesh's Lemonade servers are not listed.\n";
constexpr const char* kReportMeshOff =
    "  The mesh is off on this device. Enable it in the Lemonade App under Settings > Accounts.\n";
constexpr const char* kReportPortNotRunning =
    "  The mesh is on, but the mesh port is not running{}, so no device can be reached through it.\n";
constexpr const char* kRowBullet = "  - ";
constexpr const char* kRowThisDevice = "this device, ";
constexpr const char* kRowNotReachable = ", not reachable from this device";
constexpr const char* kReportExample = "Target one with: lemonade --host {} <command>\n";

enum class Presence { Online, Offline };
constexpr const char* name(Presence presence) {
    switch (presence) {
    case Presence::Online: return "online";
    case Presence::Offline: return "offline";
    }
    return "";
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string url_label(const std::string& url) {
    std::string host;
    int port = 0;
    bool is_ssl = false;
    lemon::utils::parse_target_url(url, host, port, is_ssl);
    return host.substr(0, host.find('.'));
}

std::string text(const nlohmann::json& value, const char* key) {
    const auto found = value.find(key);
    return found != value.end() && found->is_string() ? found->get<std::string>() : std::string();
}

bool mesh_enabled(const nlohmann::json& status) {
    return status.is_object() && status.value(field::enabled, false);
}

std::string mesh_port_error(const nlohmann::json& status) {
    const auto port = status.find(field::mesh_port);
    return port != status.end() && port->is_object() ? text(*port, field::error) : std::string();
}

std::string quoted_if_spaced(const std::string& name) {
    return name.find(' ') == std::string::npos ? name : "\"" + name + "\"";
}

std::string parenthesized(const std::string& reason) {
    return reason.empty() ? std::string() : " (" + reason + ")";
}

std::string named_id(const std::string& name, const std::string& node_id) {
    return name + " (" + node_id + ")";
}

}  // namespace

std::vector<MeshDevice> mesh_devices(const nlohmann::json& status) {
    std::vector<MeshDevice> devices;
    if (!status.is_object()) return devices;
    const auto port = status.find(field::mesh_port);
    if (port == status.end() || !port->is_object() || !port->value(field::running, false)) return devices;
    const auto urls = port->find(field::urls);
    if (urls == port->end() || !urls->is_array()) return devices;
    for (const auto& entry : *urls) {
        if (!entry.is_object() || text(entry, field::url).empty()) continue;
        devices.push_back({text(entry, field::node_id), text(entry, field::device_name), text(entry, field::url),
                           entry.value(field::self, false)});
    }
    return devices;
}

MeshLookup resolve_mesh_device(const nlohmann::json& status, const std::string& wanted, MeshDevice& device,
                               std::string& error) {
    const auto name = lower(wanted);
    if (!mesh_enabled(status)) {
        error = kMsgMeshOff;
        return MeshLookup::MeshOff;
    }
    const auto devices = mesh_devices(status);
    if (devices.empty()) {
        error = kMsgPortNotRunning;
        return MeshLookup::PortNotRunning;
    }
    const auto& port = status.at(field::mesh_port);
    if (text(port, field::local_domain).empty()) {
        const auto tls = port.find(field::tls);
        const auto reason = tls != port.end() && tls->is_object() ? text(*tls, field::error) : std::string();
        error = kMsgNoGroupDomain + parenthesized(reason) + kMsgSelectionOnly;
        return MeshLookup::NoGroupDomain;
    }
    std::string available;
    for (const auto& candidate : devices) {
        if (candidate.self) continue;
        available += (available.empty() ? "" : ", ") + named_id(candidate.device_name, candidate.node_id);
    }
    const auto listed = available.empty() ? std::string(kMsgNoneReachable) : fill(kMsgReachable, {available});
    for (const auto& candidate : devices) {
        if (lower(candidate.node_id) == name) {
            device = candidate;
            return MeshLookup::Found;
        }
    }
    // Check exact node IDs against all known members before matching names, so an
    // offline member's node ID never resolves to another device named after that ID.
    const auto members = status.find(field::members);
    if (members != status.end() && members->is_array()) {
        for (const auto& member : *members) {
            if (!member.is_object()) continue;
            if (lower(text(member, field::node_id)) == name) {
                const auto label = text(member, field::device_name);
                error = fill(kMsgMemberUnreachable, {label.empty() ? wanted : label, listed});
                return MeshLookup::NotReachable;
            }
        }
    }
    std::vector<const MeshDevice*> named;
    for (const auto& candidate : devices) {
        if (lower(candidate.device_name) == name || url_label(candidate.url) == name) named.push_back(&candidate);
    }
    if (named.size() == 1) {
        device = *named.front();
        return MeshLookup::Found;
    }
    if (named.size() > 1) {
        error = fill(kMsgAmbiguous, {wanted});
        for (const auto* candidate : named) {
            error += (candidate == named.front() ? " " : ", ") + named_id(candidate->device_name, candidate->node_id);
        }
        error += kMsgPassNodeId;
        return MeshLookup::Ambiguous;
    }
    if (members != status.end() && members->is_array()) {
        for (const auto& member : *members) {
            if (!member.is_object()) continue;
            if (lower(text(member, field::device_name)) == name) {
                error = fill(kMsgMemberUnreachable, {text(member, field::device_name), listed});
                return MeshLookup::NotReachable;
            }
        }
    }
    error = fill(kMsgUnknownDevice, {wanted, listed});
    return MeshLookup::Unknown;
}

HostForm host_form(const std::string& host) {
    if (host.empty() || lower(host) == kLoopbackName) return HostForm::Address;
    if (host.find('.') != std::string::npos || host.find(':') != std::string::npos) return HostForm::Address;
    return HostForm::Name;
}

HostResolution resolve_host_target(const nlohmann::json& status, const std::string& wanted, const ServerTarget& local,
                                   ServerTarget& target, std::string& message) {
    if (status.is_null()) return HostResolution::PlainHost;
    MeshDevice device;
    switch (resolve_mesh_device(status, wanted, device, message)) {
    case MeshLookup::Found:
        break;
    case MeshLookup::Ambiguous:
    case MeshLookup::NotReachable:
        return HostResolution::Failed;
    case MeshLookup::MeshOff:
    case MeshLookup::PortNotRunning:
    case MeshLookup::NoGroupDomain:
    case MeshLookup::Unknown:
        return HostResolution::PlainHost;
    }
    if (device.self) {
        target = local;
        message = fill(kMsgSelfDevice, {device.device_name});
        return HostResolution::Resolved;
    }
    target = {};
    lemon::utils::parse_target_url(device.url, target.host, target.port, target.is_ssl);
    message = fill(kMsgViaMeshPort, {device.device_name, device.url});
    return HostResolution::Resolved;
}

std::string nexus_hosts_report(const nlohmann::json& status, const std::string& server_error) {
    std::string report = kNexusHostsHeader;
    if (!server_error.empty()) return report + fill(kReportServerUnread, {server_error});
    if (!mesh_enabled(status)) return report + kReportMeshOff;
    const auto devices = mesh_devices(status);
    if (devices.empty()) return report + fill(kReportPortNotRunning, {parenthesized(mesh_port_error(status))});
    const auto url_of = [&devices](const std::string& node_id) {
        const auto found = std::find_if(devices.begin(), devices.end(),
                                        [&node_id](const MeshDevice& device) { return device.node_id == node_id; });
        return found == devices.end() ? static_cast<const MeshDevice*>(nullptr) : &*found;
    };
    std::string example;
    const auto add_row = [&](const std::string& device_name, const std::string& node_id, bool self, Presence presence,
                             const MeshDevice* device) {
        report += kRowBullet + named_id(device_name, node_id) + ": ";
        if (self) report += kRowThisDevice;
        report += name(presence);
        if (device != nullptr) report += ", " + device->url;
        else if (presence == Presence::Online && !self) report += kRowNotReachable;
        report += "\n";
        if (example.empty() && device != nullptr && !self) example = quoted_if_spaced(device_name);
    };
    const auto members = status.find(field::members);
    const auto self_id = text(status, field::node_id);
    bool listed = false;
    if (members != status.end() && members->is_array()) {
        for (const auto& member : *members) {
            if (!member.is_object() || !member.value(field::is_inference, false)) continue;
            const auto node_id = text(member, field::node_id);
            const auto device = url_of(node_id);
            const bool self = node_id == self_id || (device != nullptr && device->self);
            add_row(text(member, field::device_name), node_id, self,
                    member.value(field::is_online, false) ? Presence::Online : Presence::Offline, device);
            listed = true;
        }
    }
    if (!listed) {
        for (const auto& device : devices) add_row(device.device_name, device.node_id, device.self, Presence::Online, &device);
    }
    if (!example.empty()) report += fill(kReportExample, {example});
    return report;
}

}  // namespace lemon_cli
