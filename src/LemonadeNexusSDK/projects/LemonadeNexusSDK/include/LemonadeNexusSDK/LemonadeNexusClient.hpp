#pragma once

#include <LemonadeNexusSDK/CertRenewal.hpp>
#include <LemonadeNexusSDK/Error.hpp>
#include <LemonadeNexusSDK/Identity.hpp>
#include <LemonadeNexusSDK/LatencyMonitor.hpp>
#include <LemonadeNexusSDK/RoutingTypes.hpp>
#include <LemonadeNexusSDK/ServerDiscovery.hpp>
#include <LemonadeNexusSDK/ServiceIngress.hpp>
#include <LemonadeNexusSDK/Tier1Directory.hpp>
#include <LemonadeNexusSDK/Types.hpp>
#include <LemonadeNexusSDK/BoringtunMesh.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lnsdk {

/// Why `invite` is neither an invite code nor a link token, or nullopt when
/// it is one of the two. An invite code is exactly 8 decimal digits; a link
/// token is "lnk_" followed by 64 hex digits. Both name the same single-use
/// invite and are accepted wherever a link token is. The SDK runs this check
/// before it sends anything (set_link_token, accept_invite,
/// check_device_name, and the C ABI), so a mistyped invite costs no request.
[[nodiscard]] std::optional<std::string> invite_format_error(std::string_view invite);

/// The root certificates every TLS client the SDK opens verifies servers
/// against: a PEM bundle at `path`. Process-wide; it applies to clients
/// opened after the call. An empty path returns to the platform's default
/// trust (OpenSSL's default paths, the keychain on macOS).
///
/// A host whose process has no default trust needs this: iOS and Android
/// ship no OpenSSL certificate directory, and on Android the process runs
/// with AT_SECURE set, so OpenSSL also ignores SSL_CERT_FILE there.
void set_ca_bundle_path(std::string path);

/// The bundle set with set_ca_bundle_path(), or empty for the default trust.
[[nodiscard]] std::string ca_bundle_path();

/// Standalone C++ client for the Lemonade-Nexus server.
///
/// Uses PIMPL to hide httplib and internal state from the public API.
/// Thread-safe for concurrent calls from multiple threads.
class LemonadeNexusClient {
public:
    explicit LemonadeNexusClient(const ServerConfig& config);
    ~LemonadeNexusClient();

    // Non-copyable, movable
    LemonadeNexusClient(const LemonadeNexusClient&) = delete;
    LemonadeNexusClient& operator=(const LemonadeNexusClient&) = delete;
    LemonadeNexusClient(LemonadeNexusClient&&) noexcept;
    LemonadeNexusClient& operator=(LemonadeNexusClient&&) noexcept;

    // -----------------------------------------------------------------
    // Identity management
    // -----------------------------------------------------------------

    /// Set the client identity (Ed25519 keypair) used for delta signing.
    void set_identity(const Identity& identity);

    /// Get the current identity (may be invalid if not set).
    /// Returns by value to avoid data races with concurrent set_identity().
    [[nodiscard]] Identity identity() const;

    // -----------------------------------------------------------------
    // Tier 1 servers (tree traffic)
    // -----------------------------------------------------------------

    /// Pin the network's Genesis public key (base64 Ed25519, the server
    /// config's `genesis_pubkey`) and the lowest epoch to accept. Every tree
    /// read and write, every session request (/api/auth...), and every
    /// private-API call goes only to a Tier 1 server the client verified from
    /// this key (see Tier1Directory). Without it the SDK sends none of them
    /// and those calls fail with an error that names the missing key.
    /// `min_epoch` lets an application that stored the last verified epoch
    /// refuse an older membership after a restart. Errors: a malformed key.
    [[nodiscard]] StatusResult set_genesis_key(const std::string& genesis_pubkey_b64,
                                               uint64_t min_epoch = 0);

    /// The lowest epoch to accept for one chain instance: `chain` and
    /// `min_epoch` are the `chain` and `epoch` of a membership this
    /// application stored (tier1_membership()). See
    /// Tier1Directory::set_epoch_floor. Errors: `chain` is not 64 hex digits.
    [[nodiscard]] StatusResult set_epoch_floor(const std::string& chain, uint64_t min_epoch);

    /// True after a Tier 1 refresh found the servers serving another chain
    /// under the pinned Genesis key: the network was founded again. The user
    /// leaves the network and joins it again; see Tier1Directory.
    [[nodiscard]] bool network_refounded() const;

    /// First-connect discovery of the Genesis key, for a client with no
    /// pinned key. Asks `hosts` (for example, servers the application found
    /// through DNS discovery), then the configured servers and the servers
    /// they list in /api/servers (when `auto_discover` is set), for
    /// GET /api/onboard/info over verified HTTPS. When those are fewer than
    /// kGenesisDiscoveryMinHosts distinct hosts, it also asks the servers the
    /// region's SEIP records name (the region of set_discovery_target() or
    /// ServerConfig, else a known server's SEIP FQDN; see refresh_tier1());
    /// they are candidates only, and the agreement rules still decide. On
    /// success the key is pinned as with set_genesis_key(), the region's
    /// servers join the pool, and the application stores the returned key
    /// for set_genesis_key() on later runs. It never replaces a pinned key.
    /// See Tier1Directory::discover_genesis_key for the agreement rules and
    /// the trust limit (trust on first use). Errors: a key is already pinned,
    /// the servers disagree or send a malformed key, or too few servers
    /// agree (the error names each host asked and what it answered). Blocks
    /// on network I/O.
    [[nodiscard]] Result<GenesisKeyDiscovery> discover_genesis_key(
        const std::vector<ServerEndpoint>& hosts = {});

    /// Name the region that fallback discovery and discover_genesis_key()
    /// resolve (`<region>.seip.<domain>`): ServerConfig::discovery_domain
    /// and discovery_region for a client created without them. Errors, and
    /// nothing stored: `domain` is not a hostname or `region` is not one
    /// hostname label (valid_discovery_target()). Thread-safe.
    [[nodiscard]] StatusResult set_discovery_target(const std::string& domain,
                                                    const std::string& region);

    /// Verify the Tier 1 membership now, from the current server pool. Tree
    /// calls also refresh it on their own when it is older than five minutes
    /// or a server refused a tree route. When no known server answers, the
    /// SDK resolves the region's SEIP records (ServerConfig::discovery_domain
    /// and discovery_region, or the session server's SEIP FQDN) and verifies
    /// the servers they name, at most once a minute; the records only supply
    /// candidates. Errors: no pinned key, a chain that does not verify, a
    /// stale epoch, or no verified server reachable (the error names every
    /// server asked).
    [[nodiscard]] Result<Tier1Membership> refresh_tier1();

    /// The DNS step of that fallback: lnsdk::discover_servers by default.
    /// Called with the discovery domain and region and the port of the
    /// current server. Its answer supplies candidate endpoints only; each is
    /// verified like any other server. A stand-in network in a test replaces
    /// it. Thread-safe.
    using RegionDiscovery = std::function<Result<std::vector<DiscoveredServer>>(
        const std::string& domain, const std::string& region, uint16_t port)>;
    void set_region_discovery(RegionDiscovery discovery);

    /// The servers the client knows, in pool order: the configured seeds, the
    /// servers /api/servers listed, and the servers fallback discovery found
    /// and verified. After a join the session server is first. Candidates
    /// for the public API only; tree traffic goes to verified Tier 1 servers.
    [[nodiscard]] std::vector<ServerEndpoint> known_servers() const;

    /// The last verified membership (empty when none is verified).
    [[nodiscard]] Tier1Membership tier1_membership() const;

    /// Time since the membership was last verified, by any caller (a tree
    /// call, refresh_tier1(), or the private transport); nullopt when none
    /// is verified or a server refused a tree route since. Never blocks.
    /// MeshOrchestrator reads it so one resume costs one chain walk.
    [[nodiscard]] std::optional<std::chrono::milliseconds> tier1_verified_age() const;

    /// Progress of the Tier 1 authority chain walk running now (for display
    /// while a join or sign-in waits on it). Never blocks. Thread-safe.
    [[nodiscard]] Tier1WalkProgress tier1_walk_progress() const;

    // -----------------------------------------------------------------
    // Health
    // -----------------------------------------------------------------

    /// GET /api/health. With a session, it also fails once when the session's
    /// server is no longer a verified Tier 1 server. The SDK then moves the
    /// session by itself when it holds an identity (see
    /// set_session_moved_callback); otherwise it drops the session (see
    /// MeshTunnelStatus::needs_rejoin) so the caller joins again.
    [[nodiscard]] Result<HealthStatus> check_health();

    // -----------------------------------------------------------------
    // Authentication
    // -----------------------------------------------------------------

    /// POST /api/auth — Ed25519 identity authentication (primary method).
    /// Performs two-phase challenge-response using the client's Ed25519 keypair.
    /// Requires a valid identity (call set_identity() first).
    /// Auto-registers new pubkeys on first use.
    [[nodiscard]] Result<AuthResponse> authenticate_ed25519();

    /// POST /api/auth — password authentication (deprecated, stub on server).
    [[nodiscard]] Result<AuthResponse> authenticate(const std::string& username,
                                                     const std::string& password);

    /// POST /api/auth — passkey/FIDO2 authentication (backup method).
    [[nodiscard]] Result<AuthResponse> authenticate_passkey(const nlohmann::json& passkey_data);

    /// POST /api/auth/challenge — issue the WebAuthn assertion challenge bound
    /// to `user_id`. The assertion's clientDataJSON must carry the returned
    /// challenge; it expires server-side and is single-use.
    [[nodiscard]] Result<std::string> issue_passkey_challenge(const std::string& user_id);

    /// POST /api/auth — token-link authentication.
    [[nodiscard]] Result<AuthResponse> authenticate_token(const std::string& token);

    /// POST /api/auth — passkey registration flow (legacy).
    [[nodiscard]] Result<AuthResponse> register_passkey(const PasskeyRegistration& reg);

    /// POST /api/auth/register — register a passkey credential.
    [[nodiscard]] Result<AuthResponse> register_passkey_credential(const std::string& user_id,
                                                                     const PasskeyCredential& cred);

    // -----------------------------------------------------------------
    // Tree operations
    // -----------------------------------------------------------------

    /// GET /api/tree/node/{id}
    [[nodiscard]] Result<TreeNode> get_tree_node(const std::string& node_id);

    /// POST /api/tree/delta — submit a raw (signed) delta.
    [[nodiscard]] Result<DeltaResult> submit_delta(const TreeDelta& delta);

    /// Convenience: create_node delta under parent_id.
    [[nodiscard]] Result<DeltaResult> create_child_node(const std::string& parent_id,
                                                         const TreeNode& child);

    /// Convenience: update_node delta.
    [[nodiscard]] Result<DeltaResult> update_node(const std::string& node_id,
                                                    const nlohmann::json& updates);

    /// Convenience: delete_node delta.
    [[nodiscard]] Result<DeltaResult> delete_node(const std::string& node_id);

    /// GET /api/tree/children/{parent_id}
    [[nodiscard]] Result<std::vector<TreeNode>> get_children(const std::string& parent_id);

    // -----------------------------------------------------------------
    // IPAM
    // -----------------------------------------------------------------

    /// POST /api/ipam/allocate
    [[nodiscard]] Result<AllocationResponse> allocate_ip(const AllocationRequest& req);

    /// Convenience: allocate a tunnel IP for node_id.
    [[nodiscard]] Result<AllocationResponse> allocate_tunnel_ip(const std::string& node_id);

    // -----------------------------------------------------------------
    // Relay
    // -----------------------------------------------------------------

    /// GET /api/relay/list
    [[nodiscard]] Result<std::vector<RelayNodeInfo>> list_relays();

    /// POST /api/relay/ticket
    [[nodiscard]] Result<RelayTicket> request_relay_ticket(const std::string& peer_id,
                                                            const std::string& relay_id);

    /// POST /api/relay/register
    [[nodiscard]] Result<RelayRegisterResult> register_relay(const RelayRegistration& reg);

    // -----------------------------------------------------------------
    // Certificates
    // -----------------------------------------------------------------

    /// GET /api/certs/{domain} — check if a certificate exists.
    [[nodiscard]] Result<CertStatus> get_cert_status(const std::string& domain);

    /// POST /api/certs/issue — request a TLS certificate for this client.
    /// Server obtains the cert via ACME and returns it encrypted with our key.
    /// @param hostname The client hostname (e.g. "my-laptop")
    /// @return Encrypted certificate bundle (call decrypt_certificate to use)
    [[nodiscard]] Result<IssuedCertBundle> request_certificate(const std::string& hostname);

    /// Decrypt an issued certificate bundle using our Ed25519 identity.
    /// Performs X25519 DH with the server's ephemeral pubkey, derives the AEAD
    /// key via HKDF, and decrypts the private key.
    /// @param bundle The encrypted bundle from request_certificate()
    /// @return Decrypted certificate (fullchain PEM + private key PEM)
    [[nodiscard]] Result<DecryptedCert> decrypt_certificate(const IssuedCertBundle& bundle);

    /// POST /api/certs/issue with scope "group_loopback" — request the
    /// wildcard certificate "*.<group-label>.lo.<base_domain>" of this
    /// device's group. Every device of the group receives the same key. The
    /// server requires a session of a joined endpoint of the group.
    /// @return Encrypted certificate bundle (call decrypt_certificate to use)
    [[nodiscard]] Result<IssuedCertBundle> request_group_loopback_certificate();

    /// Callback type for certificate renewals.
    using CertRenewedCallback = CertRenewer::RenewedCallback;

    /// Set the callback that runs once after each certificate renewal, when
    /// both files are replaced (empty clears it). It runs on the thread that
    /// renewed: the mesh orchestrator's renewal thread, or the caller of
    /// renew_certificate_if_needed(). When this returns, the previous callback
    /// is not running and is not called again. Do not call this method from
    /// the callback.
    void set_cert_renewed_callback(CertRenewedCallback cb);

    /// Keep the certificate of `target` in `cert_dir` current: request and
    /// decrypt a new one when the stored one is missing or less than one third
    /// of its lifetime remains, then replace `fullchain.pem` and `privkey.pem`
    /// (mode 0600) through temporary files. `target` is a node hostname or
    /// kGroupLoopbackCertTarget. The target is then also renewed in the
    /// background while the mesh is enabled. Blocks on the network when due.
    CertRenewalResult renew_certificate_if_needed(const std::string& target,
                                                  const std::string& cert_dir);

    /// True when a certificate registered with renew_certificate_if_needed()
    /// is due and outside its backoff delay. Reads only local files.
    [[nodiscard]] bool certificate_renewal_pending() const;

    /// Renew the registered certificates that are due and outside their
    /// backoff delay. Used by MeshOrchestrator; blocks on the network.
    void renew_managed_certificates();

    // -----------------------------------------------------------------
    // High-level composite operations
    // -----------------------------------------------------------------

    /// Authenticate → create endpoint node → allocate tunnel IP.
    ///
    /// With an invite (set_link_token), a verified Tier 1 server that answers
    /// 403 "invalid or expired link token" may only lack the mint, which
    /// replicates over the backbone. The join then waits (see
    /// set_invite_hop_delay) and joins through another verified server that
    /// has not refused it, up to three attempts in all, each server at most
    /// once. Each refusal counts against the server's wrong-code limit for
    /// this device's address. When no other server remains, the last refusal
    /// is returned. Blocks on network I/O and on these waits.
    [[nodiscard]] Result<JoinResult> join_network(const std::string& username,
                                                    const std::string& password);

    /// Leave the network: delete this device's own node through the private
    /// API (POST /api/tree/node/delete/{node_id}), which is reachable only
    /// over the mesh. The server lets a device delete the node its key joined
    /// as, including a device that joined through an invite and holds no
    /// delete_node there. On success the mesh stops and the node id and the
    /// session token (with its server binding) are cleared. The device key
    /// stays valid, so the device can join again later, for example with a
    /// new invite. On failure nothing changes and the mesh stays up for a
    /// retry; the error names the node, the HTTP status (or that the server
    /// was not reached), and the server's reason. Fails without a node id.
    /// Blocks on network I/O. Do not call it from a mesh state callback.
    [[nodiscard]] StatusResult leave_network();

    // -----------------------------------------------------------------
    // Group membership management
    // -----------------------------------------------------------------

    /// Set exactly the permissions `pubkey` holds on `node_id`, replacing its
    /// entry; an empty list removes it. The caller must be an admin of the node
    /// or an ancestor, and `pubkey` must have joined inside that admin's group.
    /// The server refuses an admin's change to its own entry on the node that
    /// grants its admin. Errors: 403 not allowed, 400 unknown permission, 404
    /// no such node.
    [[nodiscard]] Result<DeltaResult> set_member_permissions(
            const std::string& node_id, const std::string& pubkey,
            const std::vector<std::string>& permissions);

    /// Give a member the listed permissions on a node (replaces its entry).
    /// Same rules as set_member_permissions.
    [[nodiscard]] Result<DeltaResult> add_group_member(const std::string& node_id,
                                                         const GroupMember& member);

    /// Remove a member's entry from a node. Same rules as set_member_permissions.
    [[nodiscard]] Result<DeltaResult> remove_group_member(const std::string& node_id,
                                                            const std::string& pubkey);

    /// Get the members (assignments) of a group node.
    [[nodiscard]] Result<std::vector<GroupMember>> get_group_members(const std::string& node_id);

    /// The devices of group `group_id` this identity may see
    /// (GET /api/tree/devices/{id}): the devices placed in it, and the devices
    /// of identities that joined it with an invite from their own networks.
    /// A member device is listed to the group's administrators and editors,
    /// to devices that may connect to it, and to its own identity. A server
    /// without the route (404) answers from the group's children instead,
    /// with member, can_connect, and admin left false.
    [[nodiscard]] Result<std::vector<NetworkDevice>> get_group_devices(const std::string& group_id);

    /// Every device of this identity's networks: get_group_devices for each
    /// group of list_memberships, home groups first. A device listed under
    /// several groups appears once, with the first group's entry.
    [[nodiscard]] Result<std::vector<NetworkDevice>> list_network_devices();

    /// Join an existing group: create endpoint child under parent_node_id + allocate tunnel IP.
    [[nodiscard]] Result<GroupJoinResult> join_group(const std::string& parent_node_id);

    // -----------------------------------------------------------------
    // Routing layer (connect-by-identifier control plane)
    // -----------------------------------------------------------------

    /// GET /api/routing/profile — identity + authorized endpoint identifiers.
    [[nodiscard]] Result<RoutingProfile> get_routing_profile(int page = 0,
                                                             int page_size = 200);

    /// POST /api/routing/request — request a connection to an endpoint by id.
    /// conn_nonce_b64 is a client-chosen 16-byte nonce (base64).
    [[nodiscard]] Result<ConnectionRequestResult> request_endpoint(
        const std::string& identifier, const std::string& conn_nonce_b64,
        const std::string& client_mesh_pubkey = "",
        const std::vector<std::string>& candidates = {});

    /// POST /api/routing/connect — fetch the directive once the endpoint is ready.
    [[nodiscard]] Result<ConnectionDirective> routing_connect(
        const std::string& connection_id);

    /// GET /api/routing/session/{id} — current connection state.
    [[nodiscard]] Result<ConnectionStatus> connection_status(
        const std::string& connection_id);

    // Endpoint-role calls (for a node that exposes an inference endpoint).

    /// POST /api/routing/endpoint/register — returns any pending connection ids.
    [[nodiscard]] Result<nlohmann::json> routing_register_endpoint(
        const std::string& cpu_id, const std::string& net_mac,
        const std::string& mesh_pubkey, const std::string& stun_endpoint = "");

    /// POST /api/routing/endpoint/ready — signal readiness for a connection.
    [[nodiscard]] Result<nlohmann::json> routing_endpoint_ready(
        const std::string& connection_id, const std::string& cpu_id,
        const std::string& net_mac, const std::string& endpoint_mesh_pubkey = "",
        const std::vector<std::string>& candidates = {});

    // -----------------------------------------------------------------
    // Server discovery & health
    // -----------------------------------------------------------------

    /// Fetch /api/servers to discover additional servers in the pool.
    void discover_servers();

    /// Check health of all servers in the pool and update their status.
    void refresh_health();

    // -----------------------------------------------------------------
    // Stats & server listing
    // -----------------------------------------------------------------

    /// GET /api/stats
    [[nodiscard]] Result<StatsResponse> get_stats();

    /// GET /api/servers
    [[nodiscard]] Result<std::vector<ServerEntry>> get_servers();

    // -----------------------------------------------------------------
    // Private-API transport
    // -----------------------------------------------------------------

    /// Generic authenticated call to a private-API route over the mesh. `method`
    /// is "GET" or "POST"; `body` is JSON (ignored for GET). Returns the raw
    /// response body as a JSON string. The session JWT and TLS are applied by
    /// the private transport, so any authenticated private route is reachable.
    [[nodiscard]] Result<std::string> call_private_api(const std::string& method,
                                                       const std::string& path,
                                                       const std::string& body);

    // -----------------------------------------------------------------
    // DDNS status
    // -----------------------------------------------------------------

    /// GET /api/ddns/status
    [[nodiscard]] Result<DdnsStatus> get_ddns_status();

    // -----------------------------------------------------------------
    // Attestation manifests
    // -----------------------------------------------------------------

    /// GET /api/attestation/manifests
    [[nodiscard]] Result<AttestationManifests> get_attestation_manifests();

    // -----------------------------------------------------------------
    // Latency-based auto-switching
    // -----------------------------------------------------------------

    /// Enable automatic server switching based on latency monitoring.
    void enable_auto_switching(const LatencyConfig& config = {});

    /// Disable automatic server switching and stop the background monitor.
    void disable_auto_switching();

    /// Get the smoothed RTT (ms) to the current server. Returns 0.0 if monitoring is off.
    [[nodiscard]] double current_latency_ms() const;

    /// Get latency stats for all monitored servers.
    [[nodiscard]] std::vector<ServerLatency> server_latencies() const;

    // -----------------------------------------------------------------
    // Mesh P2P networking
    // -----------------------------------------------------------------

    /// Whether the userspace mesh dataplane is up (started at join).
    [[nodiscard]] bool is_mesh_active() const;

    /// Enable mesh networking. Starts background peer discovery, NAT traversal,
    /// and dataplane peer sync. Requires a joined node (node_id + dataplane).
    /// A `config.listen_port` other than the dataplane's current one restarts
    /// the dataplane on that port before the orchestrator starts; when that
    /// port cannot be bound the dataplane stays down and the mesh is not
    /// enabled (join_network() or another enable_mesh() brings it back). The
    /// config is kept: a later join binds its listen_port too.
    void enable_mesh(const MeshConfig& config = {});

    /// Disable mesh networking and remove all mesh peers from the tunnel.
    /// Waits for the orchestrator thread to stop, without holding the client
    /// lock, so a mesh state callback may call other client methods. Do not
    /// call it, enable_mesh(), or leave_network() from a mesh state callback.
    void disable_mesh();

    /// Get mesh tunnel status including all peers with live stats. Its
    /// `needs_rejoin` is true after the SDK dropped a session whose Tier 1
    /// server left the verified membership and could not move it by itself
    /// (no identity, or the silent join failed): call join_network() again,
    /// which authenticates through a current member and clears it. Its
    /// `dataplane_port` is the dataplane socket's bound UDP port, read live
    /// (0 while the dataplane is down), also while the mesh is disabled.
    [[nodiscard]] MeshTunnelStatus mesh_status() const;

    /// Get the current list of known mesh peers.
    [[nodiscard]] std::vector<MeshPeer> get_mesh_peers() const;

    /// Check the mesh paths now (see MeshOrchestrator::refresh_now): peer
    /// refresh, STUN, a new punch burst, and relay fallback in one pass.
    /// Returns at once. No effect while the mesh is disabled.
    void refresh_mesh_peers();

    /// The host process came back from a suspension (an iOS app returned to
    /// the foreground, a laptop woke). Safe at any time, also before a join
    /// or while the mesh is disabled; never blocks on the network. In order:
    /// sends a fresh handshake initiation to every dataplane peer
    /// (BoringtunMesh::rehandshake_all) so the next private request has a
    /// live tunnel; resets the private transport (reset_private_transport);
    /// and asks the mesh orchestrator for its resume pass
    /// (MeshOrchestrator::resume: peer refresh, STUN, heartbeat, punch
    /// burst, relay fallback with its backoff forgotten, device list
    /// notice). The orchestrator runs the same pass by itself when it finds
    /// a wall-clock gap, so a host that never calls this still recovers,
    /// only later: the gap is seen when the loop thread next runs, and a
    /// request already waiting on a dead connection holds the others until
    /// its timeout.
    void resume();

    /// The host process is about to be suspended (an iOS app left the
    /// foreground and its grace period ended, Android stopped the app).
    /// Closes the dataplane's UDP socket (BoringtunMesh::suspend) and drops
    /// every private-API connection, so the OS finds nothing to defunct and
    /// the server sees clean closes instead of a dead peer. The mesh stays
    /// enabled with its peers; resume() opens a new socket, re-keys every
    /// peer, and runs the resume pass. Safe at any time; no-op while the
    /// mesh is disabled.
    void suspend();

    /// Drop every connection and failure record of the private transport
    /// from before a suspension: the pooled private-API connection (a
    /// request waiting on it fails at once and dials again), the peer list
    /// long-poll connection, the event socket (run_mesh_events returns and
    /// the orchestrator opens it again), the mesh breaker, the unanswered
    /// window of the forced session move, and the pooled public-API
    /// connections. Takes no lock that a request in flight holds, so it
    /// never waits on the network. Used by MeshOrchestrator and resume().
    void reset_private_transport();

    /// Callback type for mesh state changes.
    using MeshStateCallback = std::function<void(const MeshTunnelStatus&)>;

    /// Callback type for device list changes (set_mesh_devices_callback).
    using MeshDevicesCallback = std::function<void()>;

    /// Set the callback for a possible change of the device list
    /// (list_network_devices): the event socket reported a new
    /// devices_revision or opened again, the mesh resumed after a
    /// suspension, or, from a server without the event socket, the peer list
    /// changed. It runs on a mesh orchestrator thread. The C API sets it to
    /// reload the mesh port's devices and to report a "devices" mesh event,
    /// so a C API client must not replace it.
    void set_mesh_devices_callback(MeshDevicesCallback cb);

    /// Set a callback to be notified on mesh state changes: the dataplane went
    /// up or down, or a peer was added or removed or changed its is_online,
    /// path or relay_endpoint (MeshOrchestrator::set_callback). It runs on the
    /// mesh orchestrator thread. The C API sets it to update the mesh port
    /// (MeshPort::peers_changed), so a C API client must not replace it.
    void set_mesh_callback(MeshStateCallback cb);

    /// Callback type for session moves.
    using SessionMovedCallback = std::function<void(const SessionMoveEvent&)>;

    /// Set the callback that runs once after each session move (empty
    /// clears it). The session's Tier 1 server leaves the membership at an
    /// epoch boundary: it says so in its heartbeat answers before the
    /// handoff, and it refuses tree routes after it. On either sign, and
    /// when a membership refresh finds the server gone, the SDK verifies the
    /// Tier 1 membership again from the pinned Genesis key and, when the
    /// server is no longer a verified member (or leaves at a later epoch and
    /// another verified server exists), authenticates with the device
    /// identity through another verified Tier 1 server, joins again, and
    /// restarts the mesh orchestrator as it was. The notice never chooses the
    /// server: the SDK picks it from the membership it verified. The SDK also
    /// moves a session whose server stays a verified member but stops
    /// answering private requests over the mesh for 30 s (a server that
    /// restarted in place forgot this client's dataplane peer) while its
    /// public API still answers: it joins again through a verified member,
    /// the same one included, which adds the peer back. Without an
    /// identity, or when that join fails, the session is dropped and
    /// `needs_rejoin` is set (`silent` false). Runs on an SDK background
    /// thread, or on the thread whose call found the server gone, outside
    /// the client's locks. When this returns, the previous callback is not
    /// running and is not called again. Do not call this method, or destroy
    /// the client, from the callback.
    void set_session_moved_callback(SessionMovedCallback cb);

    /// Fetch mesh peers from the server for a given node_id.
    /// Used internally by MeshOrchestrator; also available for direct use.
    [[nodiscard]] Result<std::vector<MeshPeer>> fetch_mesh_peers(const std::string& node_id);

    /// Long-poll the session server for a change to this node's peer list:
    /// GET /api/mesh/peers/{node_id}?wait_revision=<revision>&timeout=<s> on
    /// the private API, over its own connection so other private requests do
    /// not wait behind it. The server answers when the node's peers_revision
    /// differs from `revision`, or after `timeout_sec` (1 to 30) with the
    /// same value. On success, `value` is the answer's peers_revision. It
    /// fails with an empty value when the server sends no peers_revision
    /// (an older server, which answers at once), with http_status 429 when
    /// the server holds too many waits, and with http_status 0 when no
    /// answer came. Blocks up to `timeout_sec` plus about 10 s;
    /// cancel_mesh_peer_wait() ends a wait in flight. Thread-safe with
    /// respect to the other client calls; one wait at a time.
    [[nodiscard]] Result<std::string> wait_mesh_peers(const std::string& node_id,
                                                      const std::string& revision,
                                                      uint32_t timeout_sec);

    /// End a wait_mesh_peers() call or a run_mesh_events() socket in flight
    /// by closing its connection, and make both fail at once until
    /// begin_mesh_peer_waits(). Thread-safe.
    void cancel_mesh_peer_wait();

    /// Allow wait_mesh_peers() and run_mesh_events() again after
    /// cancel_mesh_peer_wait(). Thread-safe.
    void begin_mesh_peer_waits();

    /// The revisions the private event socket reports (GET /api/events).
    struct MeshRevisions {
        std::string peers;    ///< peers_revision, as GET /api/mesh/peers answers it
        std::string devices;  ///< devices_revision: changes with the device list
    };

    /// True when this build of the SDK can open the event socket. The socket
    /// dials the private FQDN through the loopback egress with the
    /// certificate verified against the FQDN, which needs the hostname map
    /// of the cpp-httplib WebSocket client (v0.47.0 and newer). A build on
    /// an older system library (Ubuntu ships 0.26.0, Debian 13 backports
    /// 0.41.0) has no event socket: run_mesh_events() fails at once, the
    /// peer list long-poll (wait_mesh_peers) serves instead, and the
    /// heartbeat answer's devices_revision reports device list changes.
    [[nodiscard]] static bool event_socket_supported() noexcept;

    /// Holds the private event socket for `node_id` (this device's node) open
    /// over the mesh and calls `on_revisions` on the calling thread with each
    /// message: once when the socket opens and again on every change. The
    /// socket uses the session and the TLS checks of the other private
    /// calls. Returns when the socket closes, the mesh path stops answering
    /// its pings (about 45 s), or cancel_mesh_peer_wait() runs; ok is true
    /// when the socket opened. Before it opens, it fails with the server's
    /// answer in http_status: 404 from a server without the event socket,
    /// 401 or 403 for a refused session, 0 when no answer came (and for
    /// every refusal with cpp-httplib before v0.58.0, whose connect()
    /// reports no status). A malformed message ends the socket with `error`
    /// set. Thread-safe with respect to the other client calls; one socket
    /// at a time.
    [[nodiscard]] Result<bool> run_mesh_events(
        const std::string& node_id,
        const std::function<void(const MeshRevisions&)>& on_revisions);

    /// Send a heartbeat to the server reporting our current endpoint (empty:
    /// keep the stored one). With `local_endpoints`, the heartbeat also
    /// reports this device's LAN endpoints ("a.b.c.d:port", private
    /// addresses, at most kMaxLocalEndpoints; see LanPaths.hpp); an empty
    /// list removes the ones reported before, and nullopt leaves them as they
    /// are. The server lists them only to peers that already list this node.
    /// On success, `value.peers` is the server's `peers_revision`, an opaque
    /// string that changes when this node's peer list changes (see POST
    /// /api/mesh/heartbeat), and `value.devices` its `devices_revision`,
    /// which changes with the device list of the node's groups. Either is
    /// empty when the server sends none (older servers) or a malformed one.
    /// Compare them only for equality; they carry no data.
    [[nodiscard]] Result<MeshRevisions> mesh_heartbeat(
        const std::string& node_id, const std::string& endpoint,
        const std::optional<std::vector<std::string>>& local_endpoints = std::nullopt);

    // -----------------------------------------------------------------
    // Session state
    // -----------------------------------------------------------------

    /// Set the session token obtained from authentication. A session belongs
    /// to the Tier 1 server that issued it, and a token set here names no
    /// server: private-API calls stay refused until authenticate_*() or
    /// join_network() binds a session to a verified Tier 1 server.
    void set_session_token(const std::string& token);

    /// Get the current session token.
    /// Returns by value to avoid data races with concurrent set_session_token().
    [[nodiscard]] std::string session_token() const;

    /// Get the assigned node ID (set after join_network or set manually).
    /// Returns by value to avoid data races with concurrent set_node_id().
    [[nodiscard]] std::string node_id() const;

    /// Set the node ID manually.
    void set_node_id(const std::string& id);

    /// Set the single-use invite to include in the next join_network call
    /// (obtained out-of-band from an already-joined device): the 8-digit
    /// invite code or the full link token (invite_format_error). An empty
    /// string clears it. Returns false, and stores nothing, for any other
    /// value.
    bool set_link_token(const std::string& token);

    /// Join as a Lemonade server (Tier 3) instead of a client (Tier 4). Sent
    /// with the next join_network; the server records it when it creates the
    /// endpoint and derives the routing identifier from it ("infer-..." vs
    /// "client-..."). Default false.
    void set_inference_node(bool inference);

    /// Set the wait before join_network() asks another Tier 1 server after
    /// one refused the invite as unknown. The second such hop waits twice as
    /// long. The default, 1.5 s, gives a fresh mint time to replicate; keep
    /// it outside tests. A negative value counts as zero. Thread-safe; takes
    /// effect at the next join_network().
    void set_invite_hop_delay(std::chrono::milliseconds first_hop);

    /// Set the port a server is dialed on when its advertised port gets no
    /// response. The default, 443, is the port every server also serves its
    /// public API on; keep it outside tests. Forgets the hosts dialed on the
    /// previous fallback port. Thread-safe; takes effect at the next request.
    void set_fallback_port(uint16_t port);

    /// Name this device's endpoint on the next join_network that creates it
    /// (a join of a device that already has its node keeps the stored name;
    /// rename it with update_node). An empty string clears it, and the server
    /// then names the device "endpoint-<8 hex digits>". When the name folds to
    /// a mesh-port label that another device of the target group holds, the
    /// join still succeeds under the server's default name and reports
    /// JoinResult::device_name_refused with a suggestion. Returns false, and
    /// stores nothing, for a name longer than 64 bytes, with a control
    /// character or one of ;|&$`(){}<>'"\, or without a letter or digit.
    bool set_device_name(const std::string& name);

    /// Mint a single-use link token (an invite) for a target group (requires
    /// an established mesh session; calls the private API). An empty
    /// `target_node_id` targets this account's own group. An empty
    /// `permissions` list lets the server choose the default ("read",
    /// "connect_private", reduced to what the caller holds). A new device
    /// joins under the target with the token (set_link_token + join_network);
    /// an account that already joined becomes a member (accept_invite). The
    /// server refuses a target where the caller lacks add_child, and any
    /// permission the caller does not hold or an invite cannot grant.
    /// Response JSON: {link_token, code, group_node_id, target_node_id,
    /// permissions, expires_at, code_expires_at}. `code` is the 8-digit
    /// invite code that names the same invite; it works for at most 10
    /// minutes (code_expires_at), the token until expires_at. Both are
    /// returned once and never again.
    [[nodiscard]] Result<nlohmann::json> create_link_token(
            uint32_t ttl_sec = 600, const std::string& target_node_id = {},
            const std::vector<std::string>& permissions = {});

    /// Accept an invite as an account that already joined: this identity
    /// becomes a member of the invite's target group with the invite's
    /// permissions. Nothing this account owns moves. The invite is single
    /// use. `link_token` is the 8-digit invite code or the full link token;
    /// any other value fails before a request is sent. Response JSON:
    /// {success, node_id, permissions, status: "member" | "pending", op_id?}.
    /// A refusal carries the server's "error".
    [[nodiscard]] Result<nlohmann::json> accept_invite(const std::string& link_token);

    /// The groups this identity belongs to. Response JSON:
    /// {memberships: [{node_id, hostname, parent_id, owner_pubkey,
    /// role: "home" | "member", permissions}]}.
    [[nodiscard]] Result<nlohmann::json> list_memberships();

    /// Leave a group this identity entered through an invite: removes this
    /// identity's own entry on `group_node_id`. The server refuses it for a
    /// home group (a group this identity joined or administers).
    [[nodiscard]] Result<DeltaResult> leave_membership(const std::string& group_node_id);

    /// Move a device or a subgroup under another group. Needs delete_node on
    /// the device (or admin above it), admin above a subgroup, and add_child
    /// on the new parent. A top-level group never moves. The node keeps its
    /// id, tunnel address, and own assignments. Response JSON: {success,
    /// node_id, parent_id}, or the server's "error".
    [[nodiscard]] Result<nlohmann::json> move_node(const std::string& node_id,
                                                   const std::string& new_parent_id);

    /// Ask a Tier 1 server whether a device could take `name` in a group now
    /// (POST /api/tree/device-name/check). Device names fold to one mesh-port
    /// label ("Work PC" and "work-pc" are both "work-pc"), and the tree
    /// refuses a join or a rename whose label another device of the same
    /// group holds, with HTTP 409. Give `group_node_id` (needs read on the
    /// group) or `link_token` (an invite, as its 8-digit code or full token:
    /// its target group is checked and the invite is not spent); one of the
    /// two, not both empty. Advisory: a name
    /// reported available can still be taken before it is used. Needs a
    /// session; works before a join, so a new device can check the name it
    /// will use with an invite.
    [[nodiscard]] Result<DeviceNameCheck> check_device_name(const std::string& name,
                                                            const std::string& group_node_id,
                                                            const std::string& link_token);

    /// Permanently delete this identity's account. Irreversible. Requests a
    /// challenge from the session's server (POST /api/account/delete/challenge),
    /// signs the account deletion proof with this identity's key, and sends
    /// it (POST /api/account/delete). The server removes the account's groups,
    /// devices, and everything beneath them (other users' devices placed
    /// there lose access to this network), this identity's memberships and
    /// grants, its key envelopes, chat blobs, link tokens, passkey
    /// credentials, certificates, and DNS names, and revokes its key. The
    /// root node is never removed. On success the client stops the mesh and
    /// clears its session and node id. Local files (the identity key file,
    /// account image cache, certificate directory) stay; the caller deletes
    /// them (see Client SDK documentation). Response JSON: {success, status:
    /// "deleted" | "pending", account_id, removed_nodes?, op_id?}, or the
    /// server's "error". Requires an identity and an established mesh session.
    [[nodiscard]] Result<nlohmann::json> delete_account();

    /// Publish a local service to mesh peers: our mesh IP:vport bridges to
    /// `target` ("tcp:127.0.0.1:PORT"). Requires an active mesh (join first);
    /// exposures are remembered and re-applied on re-join. A port with a
    /// service catalog (set_service_catalog) is served through the SDK's
    /// ingress front end, which enforces the catalog's route policy; its
    /// target must be "tcp:<host>:<port>". Other ports bridge raw bytes.
    [[nodiscard]] StatusResult expose_service(uint16_t vport, const std::string& target);

    /// Exposures registered via expose_service ({vport, target} pairs).
    [[nodiscard]] std::vector<std::pair<uint16_t, std::string>> exposed_services() const;

    /// Register the route catalog of the service exposed on `vport`
    /// (service_ingress::parse_catalog gives the format and the rules),
    /// replacing any previous catalog of that port. From then on the SDK
    /// terminates HTTP at that port's ingress: it attributes each connection
    /// to the mesh peer it came from, matches method and path to a family,
    /// and forwards the request to the local service with the trusted
    /// X-Nexus-* headers only when the peer's listed permissions hold `admin`
    /// or `svc:<family>`. Every refusal answers 403 with a JSON body and is
    /// reported to the callback of set_ingress_denied_callback. Works before
    /// a join; an exposure already in force moves behind the front end at
    /// once. Errors: a validation failure (http_status 400, the message
    /// names the rule), or the forward could not be installed (503).
    [[nodiscard]] StatusResult set_service_catalog(uint16_t vport, const nlohmann::json& catalog);

    /// The catalog registered for `vport`, as given, or {} when none.
    [[nodiscard]] nlohmann::json service_catalog(uint16_t vport) const;

    /// Set a per-process secret sent in `X-Nexus-Bridge-Token` on every allowed
    /// request forwarded by the ingress front end of `vport` (empty clears it).
    /// Rejects vport 0, tokens longer than 256 bytes, or tokens with whitespace
    /// or control characters (http_status 400). Never logged.
    [[nodiscard]] StatusResult set_service_bridge_token(uint16_t vport, const std::string& token);

    /// Callback type for ingress refusals.
    using IngressDeniedCallback = ServiceIngress::DeniedCallback;

    /// Set the callback that runs for every request an ingress front end
    /// refuses (empty clears it): an unregistered route, a peer without the
    /// family permission, or a connection no listed peer accounts for. It
    /// runs on an SDK thread while the refused request waits, so it must
    /// return promptly. When this returns, the previous callback is not
    /// running and is not called again. Do not call this method, or destroy
    /// the client, from the callback. The event never carries a request body.
    void set_ingress_denied_callback(IngressDeniedCallback cb);

    /// Open (or reuse) a loopback bridge to a mesh peer's dst_ip:dst_port.
    /// Returns the bound 127.0.0.1 port, or 0 when the mesh is inactive.
    [[nodiscard]] uint16_t open_egress(const std::string& dst_ip, uint16_t dst_port);

    /// Close the loopback bridge to dst_ip:dst_port and abort its connections.
    void close_egress(const std::string& dst_ip, uint16_t dst_port);

private:
    /// POST /api/certs/issue with this identity's key and `fields` added to
    /// the request body.
    [[nodiscard]] Result<IssuedCertBundle> issue_certificate(const nlohmann::json& fields);

    /// Request and decrypt one certificate for a renewal target.
    [[nodiscard]] Result<DecryptedCert> fetch_certificate(const std::string& target);

    /// One session move, on the SDK's move thread: verify the membership
    /// again, then authenticate and join through another verified Tier 1
    /// server, or drop the session when that is impossible. `hint_epoch` is
    /// the next epoch a departure notice named (0 when none did). A `forced`
    /// move (the session's server stopped answering over the mesh) joins
    /// again even when that server is still a verified member reachable
    /// over the public API, through any verified member including the same
    /// one. When nothing can be verified, the session stays.
    void run_session_move(const std::string& reason, uint64_t hint_epoch, bool forced);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lnsdk
