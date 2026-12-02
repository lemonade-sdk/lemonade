#pragma once

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace lemon_cli {

/// One device the mesh port names: this device itself, or an online Lemonade server
/// of the group that this device may connect to. `url` is the mesh port URL
/// "https://<device>.<group>.lo.<base>:13306" (http before the port has its
/// certificate); the mesh port forwards a request to that name over the mesh to that
/// device.
struct MeshDevice {
    std::string node_id;
    std::string device_name;
    std::string url;
    bool self{false};
};

/// The devices in `status` (lemond's GET /v1/nexus/status), from `mesh_port.urls`.
/// Empty when the mesh is off or the mesh port is not running.
std::vector<MeshDevice> mesh_devices(const nlohmann::json& status);

/// Why a device lookup did or did not find a device.
enum class MeshLookup {
    Found,
    MeshOff,         ///< The mesh is off on the local server.
    PortNotRunning,  ///< The mesh is on, but the mesh port is not running.
    NoGroupDomain,   ///< The mesh port runs without a group certificate, so it names no device.
    Ambiguous,       ///< Several devices share the wanted name.
    NotReachable,    ///< The name is a group member that is offline, a client, or not connectable.
    Unknown,         ///< No group member has the wanted name or node id.
};

/// Finds the device `wanted` names. A `wanted` equal to a node id (case-insensitive)
/// wins over every name. Otherwise `wanted` is matched, case-insensitively, against
/// each device name and the host label of its mesh port URL, and the match must be
/// unique: when several devices share the name, the result is Ambiguous and `error`
/// lists them with their node ids. `device` is set only for Found; `error` describes
/// every other result.
MeshLookup resolve_mesh_device(const nlohmann::json& status, const std::string& wanted, MeshDevice& device,
                               std::string& error);

/// How the CLI reads a --host value.
enum class HostForm {
    Address,  ///< An IP literal, a value with a dot or a colon, or a loopback name: always a plain host.
    Name,     ///< A bare label that may be a mesh device's name or node id.
};

/// Classifies the --host value as the user typed it, before any URL parsing.
HostForm host_form(const std::string& host);

/// The server the CLI sends its requests to.
struct ServerTarget {
    std::string host;
    int port{0};
    bool is_ssl{false};
};

/// The outcome of applying the --host precedence to a Name-form value.
enum class HostResolution {
    PlainHost,  ///< Use the value as a hostname: the local server is unreachable, its mesh is off, or no member has that name.
    Resolved,   ///< `target` names the device's mesh port URL, or the local server itself when the name is this device.
    Failed,     ///< The name is ambiguous or names a member that cannot be reached; `message` says so.
};

/// Applies the --host precedence for a Name-form `wanted`. `status` is the local
/// server's GET /v1/nexus/status, or null when it could not be read; `local` is that
/// server. On Resolved, `target` is set and `message` tells the user which server is
/// used. On Failed, `message` is the error.
HostResolution resolve_host_target(const nlohmann::json& status, const std::string& wanted, const ServerTarget& local,
                                   ServerTarget& target, std::string& message);

/// The "Nexus hosts:" section of `lemonade scan`, with one line per Lemonade server
/// of the group: name, node id, whether it is this device, online or offline, and the
/// mesh port URL when this device can reach it. `status` is the local server's
/// GET /v1/nexus/status; when `server_error` is not empty the server could not be
/// read and the section says so instead. Ends with a newline.
std::string nexus_hosts_report(const nlohmann::json& status, const std::string& server_error);

}  // namespace lemon_cli
