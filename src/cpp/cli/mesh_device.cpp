#include "lemon_cli/mesh_device.h"

#include <lemon/utils/url_utils.h>

#include <algorithm>
#include <cctype>

namespace lemon_cli {

namespace {

constexpr const char* kLoopbackName = "localhost";
constexpr const char* kNexusHostsHeader = "Nexus hosts:\n";
constexpr const char* kEnableMeshHint = "Enable it in the Lemonade App under Settings > Accounts.";

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

std::string url_label(const std::string& url) {
    auto host = url;
    if (const auto scheme = host.find("://"); scheme != std::string::npos) host.erase(0, scheme + 3);
    return host.substr(0, host.find_first_of(".:/"));
}

std::string text(const nlohmann::json& value, const char* key) {
    const auto found = value.find(key);
    return found != value.end() && found->is_string() ? found->get<std::string>() : std::string();
}

bool mesh_enabled(const nlohmann::json& status) {
    return status.is_object() && status.value("enabled", false);
}

std::string mesh_port_error(const nlohmann::json& status) {
    const auto port = status.find("mesh_port");
    return port != status.end() && port->is_object() ? text(*port, "error") : std::string();
}

std::string quoted_if_spaced(const std::string& name) {
    return name.find(' ') == std::string::npos ? name : "\"" + name + "\"";
}

}  // namespace

std::vector<MeshDevice> mesh_devices(const nlohmann::json& status) {
    std::vector<MeshDevice> devices;
    if (!status.is_object()) return devices;
    const auto port = status.find("mesh_port");
    if (port == status.end() || !port->is_object() || !port->value("running", false)) return devices;
    const auto urls = port->find("urls");
    if (urls == port->end() || !urls->is_array()) return devices;
    for (const auto& entry : *urls) {
        if (!entry.is_object() || text(entry, "url").empty()) continue;
        devices.push_back({text(entry, "node_id"), text(entry, "device_name"), text(entry, "url"), entry.value("self", false)});
    }
    return devices;
}

MeshLookup resolve_mesh_device(const nlohmann::json& status, const std::string& wanted, MeshDevice& device,
                               std::string& error) {
    const auto name = lower(wanted);
    if (!mesh_enabled(status)) {
        error = "The mesh is off on this server. Turn on Lemonade Nexus there first.";
        return MeshLookup::MeshOff;
    }
    const auto devices = mesh_devices(status);
    if (devices.empty()) {
        error = "The mesh port is not running on this server, so no device can be reached through it.";
        return MeshLookup::PortNotRunning;
    }
    const auto& port = status.at("mesh_port");
    if (text(port, "local_domain").empty()) {
        error = "This server's mesh port has no group domain yet, so it cannot name other devices";
        const auto tls = port.find("tls");
        const auto reason = tls != port.end() && tls->is_object() ? text(*tls, "error") : std::string();
        error += reason.empty() ? "." : " (" + reason + ").";
        error += " Its selection (POST /v1/nexus/selection) is the only way to reach one through it.";
        return MeshLookup::NoGroupDomain;
    }
    for (const auto& candidate : devices) {
        if (lower(candidate.node_id) == name) {
            device = candidate;
            return MeshLookup::Found;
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
        error = "More than one device is named " + wanted + ":";
        for (const auto* candidate : named) {
            error += (candidate == named.front() ? " " : ", ") + candidate->device_name + " (" + candidate->node_id + ")";
        }
        error += ". Pass the node id of the one you want instead.";
        return MeshLookup::Ambiguous;
    }
    std::string available;
    for (const auto& candidate : devices) {
        if (candidate.self) continue;
        available += (available.empty() ? "" : ", ") + candidate.device_name + " (" + candidate.node_id + ")";
    }
    const auto listed = available.empty() ? std::string("No other device is online and reachable through the mesh right now.")
                                          : "Devices reachable through the mesh: " + available + ".";
    const auto members = status.find("members");
    if (members != status.end() && members->is_array()) {
        for (const auto& member : *members) {
            if (!member.is_object()) continue;
            if (lower(text(member, "device_name")) == name || lower(text(member, "node_id")) == name) {
                error = "The device " + text(member, "device_name") +
                        " is in your group but is offline, not a Lemonade server, or not one this device may connect to. " + listed;
                return MeshLookup::NotReachable;
            }
        }
    }
    error = "No device in your group is named " + wanted + ". " + listed;
    return MeshLookup::Unknown;
}

HostForm host_form(const std::string& host) {
    if (host.empty() || lower(host) == kLoopbackName) return HostForm::Address;
    if (host.find_first_of(".:") != std::string::npos) return HostForm::Address;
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
        message = device.device_name + " is this device; using its Lemonade server directly.";
        return HostResolution::Resolved;
    }
    target = {};
    lemon::utils::parse_target_url(device.url, target.host, target.port, target.is_ssl);
    message = "Using " + device.device_name + " through the mesh port: " + device.url;
    return HostResolution::Resolved;
}

std::string nexus_hosts_report(const nlohmann::json& status, const std::string& server_error) {
    std::string report = kNexusHostsHeader;
    if (!server_error.empty()) {
        return report + "  The local Lemonade server could not be read (" + server_error +
               "), so the mesh's Lemonade servers are not listed.\n";
    }
    if (!mesh_enabled(status)) {
        return report + "  The mesh is off on this device. " + kEnableMeshHint + "\n";
    }
    const auto devices = mesh_devices(status);
    if (devices.empty()) {
        const auto reason = mesh_port_error(status);
        return report + "  The mesh is on, but the mesh port is not running" + (reason.empty() ? "" : " (" + reason + ")") +
               ", so no device can be reached through it.\n";
    }
    const auto url_of = [&devices](const std::string& node_id) {
        const auto found = std::find_if(devices.begin(), devices.end(),
                                        [&node_id](const MeshDevice& device) { return device.node_id == node_id; });
        return found == devices.end() ? static_cast<const MeshDevice*>(nullptr) : &*found;
    };
    std::string example;
    const auto add_row = [&](const std::string& name, const std::string& node_id, bool self, bool online, const MeshDevice* device) {
        report += "  - " + name + " (" + node_id + "): ";
        if (self) report += "this device, ";
        report += online ? "online" : "offline";
        if (device != nullptr) report += ", " + device->url;
        else if (online && !self) report += ", not reachable from this device";
        report += "\n";
        if (example.empty() && device != nullptr && !self) example = quoted_if_spaced(name);
    };
    const auto members = status.find("members");
    const auto self_id = text(status, "node_id");
    bool listed = false;
    if (members != status.end() && members->is_array()) {
        for (const auto& member : *members) {
            if (!member.is_object() || !member.value("is_inference", false)) continue;
            const auto node_id = text(member, "node_id");
            const auto device = url_of(node_id);
            const bool self = node_id == self_id || (device != nullptr && device->self);
            add_row(text(member, "device_name"), node_id, self, member.value("is_online", false), device);
            listed = true;
        }
    }
    if (!listed) {
        for (const auto& device : devices) add_row(device.device_name, device.node_id, device.self, true, &device);
    }
    if (!example.empty()) report += "Target one with: lemonade --host " + example + " <command>\n";
    return report;
}

}  // namespace lemon_cli
