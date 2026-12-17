#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// The wire names of lemond's Nexus API, shared by lemond, the tray and the tests.
// Header-only: the tray does not link lemonade-server-core.
namespace lemon {
namespace nexus_access {

/// The prefix of every Nexus route. The `/api/v1` prefix of the older routes is legacy
/// and new routes do not take it, so there is no alias.
inline constexpr const char* kNexusPrefix = "/v1/nexus/";

/// The Nexus virtual port behind which the SDK reaches lemond's API on a peer.
inline constexpr uint16_t kMeshServicePort = 13305;
/// The local mesh port: the SDK listener that forwards to the selected mesh device.
inline constexpr int kMeshPort = 13306;

/// One value per Nexus route; `Relay` is the `peers/{node_id}/...` route. `name` is the
/// operation id, the route path without its `{node_id}/` segment.
enum class Operation { Status, PasskeyChallenge, KeyHandoff, Devices, Members, JoinStatus, Events, Tree, Account,
    Selection, Memberships, RoutePermissions, Enable, Disable, PasskeyRegister, PasskeyUnlock, KeyUnlock, Invites,
    InvitesCancel, Join, Egress, Lock, Device, DeviceCheck, AccountAvatar, InvitesAccept, AccountDelete, Forget,
    DevicesRemove, DevicesAccess, MembersRole, MembersPermissions, MembershipsLeave, TreeChildren, TreeGroups,
    TreeRename, TreePermissions, TreeInvites, TreeMove, Relay };
constexpr std::string_view name(Operation operation) {
    switch (operation) {
    case Operation::Status: return "status";
    case Operation::PasskeyChallenge: return "passkey/challenge";
    case Operation::KeyHandoff: return "key/handoff";
    case Operation::Devices: return "devices";
    case Operation::Members: return "members";
    case Operation::JoinStatus: return "join/status";
    case Operation::Events: return "events";
    case Operation::Tree: return "tree";
    case Operation::Account: return "account";
    case Operation::Selection: return "selection";
    case Operation::Memberships: return "memberships";
    case Operation::RoutePermissions: return "route-permissions";
    case Operation::Enable: return "enable";
    case Operation::Disable: return "disable";
    case Operation::PasskeyRegister: return "passkey/register";
    case Operation::PasskeyUnlock: return "passkey/unlock";
    case Operation::KeyUnlock: return "key/unlock";
    case Operation::Invites: return "invites";
    case Operation::InvitesCancel: return "invites/cancel";
    case Operation::Join: return "join";
    case Operation::Egress: return "egress";
    case Operation::Lock: return "lock";
    case Operation::Device: return "device";
    case Operation::DeviceCheck: return "device/check";
    case Operation::AccountAvatar: return "account/avatar";
    case Operation::InvitesAccept: return "invites/accept";
    case Operation::AccountDelete: return "account/delete";
    case Operation::Forget: return "forget";
    case Operation::DevicesRemove: return "devices/remove";
    case Operation::DevicesAccess: return "devices/access";
    case Operation::MembersRole: return "members/role";
    case Operation::MembersPermissions: return "members/permissions";
    case Operation::MembershipsLeave: return "memberships/leave";
    case Operation::TreeChildren: return "tree/children";
    case Operation::TreeGroups: return "tree/groups";
    case Operation::TreeRename: return "tree/rename";
    case Operation::TreePermissions: return "tree/permissions";
    case Operation::TreeInvites: return "tree/invites";
    case Operation::TreeMove: return "tree/move";
    case Operation::Relay: return "relay";
    }
    return {};
}

/// The path of a route without a `{node_id}` parameter: `kNexusPrefix` + `name(operation)`.
inline std::string nexus_route(Operation operation) { return std::string(kNexusPrefix) + std::string(name(operation)); }

/// The characters of a decimal number, for `find_first_not_of` checks.
inline constexpr const char* kDecimalDigits = "0123456789";

/// JSON field names on the Nexus routes, in `nexus/account.json`, and in the SDK and
/// federation replies lemond reads. Each spelling is a wire contract with the GUI,
/// the tray, the SDK or the federation, so a name here changes only with the protocol.
namespace field {
inline constexpr const char* access = "access";
inline constexpr const char* access_known = "access_known";
inline constexpr const char* account_id = "account_id";
inline constexpr const char* active = "active";
inline constexpr const char* active_invite = "active_invite";
inline constexpr const char* admin = "admin";
inline constexpr const char* app = "app";
inline constexpr const char* assertion = "assertion";
inline constexpr const char* assignments = "assignments";
inline constexpr const char* authenticator_data = "authenticator_data";
inline constexpr const char* available = "available";
inline constexpr const char* avatar = "avatar";
inline constexpr const char* backend = "backend";
inline constexpr const char* can_add_group = "can_add_group";
inline constexpr const char* can_connect = "can_connect";
inline constexpr const char* can_connect_known = "can_connect_known";
inline constexpr const char* can_manage = "can_manage";
inline constexpr const char* can_remove = "can_remove";
inline constexpr const char* can_rename = "can_rename";
inline constexpr const char* can_write = "can_write";
inline constexpr const char* cancelled = "cancelled";
inline constexpr const char* catalog_error = "catalog_error";
inline constexpr const char* catalog_version = "catalog_version";
inline constexpr const char* chain = "chain";
inline constexpr const char* challenge = "challenge";
inline constexpr const char* children = "children";
inline constexpr const char* code = "code";
inline constexpr const char* confirm = "confirm";
inline constexpr const char* connect = "connect";
inline constexpr const char* connection_type = "connection_type";
inline constexpr const char* controller_url = "controller_url";
inline constexpr const char* credential_id = "credential_id";
inline constexpr const char* data = "data";
inline constexpr const char* dataplane_port = "dataplane_port";
inline constexpr const char* defer_join = "defer_join";
inline constexpr const char* detail = "detail";
inline constexpr const char* device_name = "device_name";
inline constexpr const char* device_node_id = "device_node_id";
inline constexpr const char* devices = "devices";
inline constexpr const char* editable = "editable";
inline constexpr const char* enabled = "enabled";
inline constexpr const char* endpoint = "endpoint";
inline constexpr const char* epoch = "epoch";
inline constexpr const char* error = "error";
inline constexpr const char* error_retryable = "error_retryable";
inline constexpr const char* event_sequence = "event_sequence";
inline constexpr const char* expires_at = "expires_at";
inline constexpr const char* exposed = "exposed";
inline constexpr const char* families = "families";
inline constexpr const char* family = "family";
inline constexpr const char* forgotten = "forgotten";
inline constexpr const char* genesis_key_set = "genesis_key_set";
inline constexpr const char* genesis_pubkey = "genesis_pubkey";
inline constexpr const char* group_id = "group_id";
inline constexpr const char* group_node_id = "group_node_id";
inline constexpr const char* group_role = "group_role";
inline constexpr const char* has_network = "has_network";
inline constexpr const char* host = "host";
inline constexpr const char* hostname = "hostname";
inline constexpr const char* id = "id";
inline constexpr const char* identity_envelope = "identity_envelope";
inline constexpr const char* identity_revoked = "identity_revoked";
inline constexpr const char* identity_source = "identity_source";
inline constexpr const char* identity_store = "identity_store";
inline constexpr const char* image = "image";
inline constexpr const char* is_admin = "is_admin";
inline constexpr const char* is_inference = "is_inference";
inline constexpr const char* is_online = "is_online";
inline constexpr const char* is_owner = "is_owner";
inline constexpr const char* join_membership = "join_membership";
inline constexpr const char* joined = "joined";
inline constexpr const char* key_check = "key_check";
inline constexpr const char* kind = "kind";
inline constexpr const char* last_handshake = "last_handshake";
inline constexpr const char* last_rx = "last_rx";
inline constexpr const char* latency_ms = "latency_ms";
inline constexpr const char* left = "left";
inline constexpr const char* listen_port = "listen_port";
inline constexpr const char* local_domain = "local_domain";
inline constexpr const char* local_port = "local_port";
inline constexpr const char* locked = "locked";
inline constexpr const char* loopback_port = "loopback_port";
inline constexpr const char* management_pubkey = "management_pubkey";
inline constexpr const char* mapped_endpoint = "mapped_endpoint";
inline constexpr const char* mapping_protocol = "mapping_protocol";
inline constexpr const char* member = "member";
inline constexpr const char* member_id = "member_id";
inline constexpr const char* member_node_id = "member_node_id";
inline constexpr const char* members = "members";
inline constexpr const char* membership = "membership";
inline constexpr const char* memberships = "memberships";
inline constexpr const char* mesh_port = "mesh_port";
inline constexpr const char* mesh_udp_port = "mesh_udp_port";
inline constexpr const char* mesh_up = "mesh_up";
inline constexpr const char* method = "method";
inline constexpr const char* methods = "methods";
inline constexpr const char* mgmt_pubkey = "mgmt_pubkey";
inline constexpr const char* name = "name";
inline constexpr const char* needs_rejoin = "needs_rejoin";
inline constexpr const char* needs_user_key = "needs_user_key";
inline constexpr const char* node_id = "node_id";
inline constexpr const char* node_type = "node_type";
inline constexpr const char* page = "page";
inline constexpr const char* pages = "pages";
inline constexpr const char* pages_done = "pages_done";
inline constexpr const char* pages_total = "pages_total";
inline constexpr const char* parent = "parent";
inline constexpr const char* parent_id = "parent_id";
inline constexpr const char* passkey_assertion = "passkey_assertion";
inline constexpr const char* path = "path";
inline constexpr const char* paths = "paths";
inline constexpr const char* peer_count = "peer_count";
inline constexpr const char* peer_key = "peer_key";
inline constexpr const char* peer_node_id = "peer_node_id";
inline constexpr const char* peers = "peers";
inline constexpr const char* pending = "pending";
inline constexpr const char* permissions = "permissions";
inline constexpr const char* permissions_known = "permissions_known";
inline constexpr const char* pinned = "pinned";
inline constexpr const char* port = "port";
inline constexpr const char* prefix = "prefix";
inline constexpr const char* prefixes = "prefixes";
inline constexpr const char* public_key = "public_key";
inline constexpr const char* public_key_x = "public_key_x";
inline constexpr const char* public_key_y = "public_key_y";
inline constexpr const char* refounded = "refounded";
inline constexpr const char* registered = "registered";
inline constexpr const char* registration = "registration";
inline constexpr const char* relay_endpoint = "relay_endpoint";
inline constexpr const char* remote_management = "remote_management";
inline constexpr const char* removed = "removed";
inline constexpr const char* replace_passkey = "replace_passkey";
inline constexpr const char* required = "required";
inline constexpr const char* retryable = "retryable";
inline constexpr const char* revision = "revision";
inline constexpr const char* revoked = "revoked";
inline constexpr const char* revoked_public_key = "revoked_public_key";
inline constexpr const char* role = "role";
inline constexpr const char* roles = "roles";
inline constexpr const char* route_policy = "route_policy";
inline constexpr const char* routes = "routes";
inline constexpr const char* rp_id = "rp_id";
inline constexpr const char* running = "running";
inline constexpr const char* see = "see";
inline constexpr const char* selection = "selection";
inline constexpr const char* self = "self";
inline constexpr const char* sequence = "sequence";
inline constexpr const char* server = "server";
inline constexpr const char* servers = "servers";
inline constexpr const char* setup_code = "setup_code";
inline constexpr const char* setup_code_file = "setup_code_file";
inline constexpr const char* setup_code_required = "setup_code_required";
inline constexpr const char* state = "state";
inline constexpr const char* status = "status";
inline constexpr const char* status_code = "status_code";
inline constexpr const char* stream = "stream";
inline constexpr const char* success = "success";
inline constexpr const char* target = "target";
inline constexpr const char* target_epoch = "target_epoch";
inline constexpr const char* tier1_chain = "tier1_chain";
inline constexpr const char* tier1_epoch = "tier1_epoch";
inline constexpr const char* tls = "tls";
inline constexpr const char* ttl_sec = "ttl_sec";
inline constexpr const char* tunnel_ip = "tunnel_ip";
inline constexpr const char* tunnel_mtu = "tunnel_mtu";
inline constexpr const char* type = "type";
inline constexpr const char* unlock = "unlock";
inline constexpr const char* url = "url";
inline constexpr const char* urls = "urls";
inline constexpr const char* user_id = "user_id";
inline constexpr const char* version = "version";
inline constexpr const char* vport = "vport";
}  // namespace field

/// Query parameters of the Nexus routes.
namespace query {
inline constexpr const char* after = "after";
inline constexpr const char* once = "once";
/// `register` is a C++ keyword, so this name differs from its spelling.
inline constexpr const char* registration = "register";
}  // namespace query

}  // namespace nexus_access
}  // namespace lemon
