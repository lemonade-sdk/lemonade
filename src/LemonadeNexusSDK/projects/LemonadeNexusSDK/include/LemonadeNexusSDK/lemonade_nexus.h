#ifndef LEMONADE_NEXUS_SDK_H
#define LEMONADE_NEXUS_SDK_H

/**
 * @file lemonade_nexus.h
 * @brief C API for the Lemonade Nexus Client SDK.
 *
 * Opaque-handle API suitable for FFI from Python, Go, Rust, Swift, etc.
 * All complex outputs are returned as JSON strings via char** out_json.
 * Use ln_free() to release any string returned by the API.
 */

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

/* Shared FFI build is compiled with hidden visibility; mark the ln_* C API
 * default-visible so only it is exported (MSVC uses WINDOWS_EXPORT_ALL_SYMBOLS). */
#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC visibility push(default)
#endif

/* ------------------------------------------------------------------ */
/* Error codes                                                         */
/* ------------------------------------------------------------------ */

typedef enum {
    LN_OK             =  0,
    LN_ERR_NULL_ARG   = -1,
    LN_ERR_CONNECT    = -2,
    LN_ERR_AUTH       = -3,
    LN_ERR_NOT_FOUND  = -4,
    LN_ERR_REJECTED   = -5,
    LN_ERR_NO_IDENTITY = -6,
    LN_ERR_PARSE      = -7, ///< Malformed response: HTTP 2xx with a body that did not
    LN_ERR_UNSUPPORTED = -8, ///< Retired operation: no server endpoint exists; kept
                            ///< exported so existing bindings fail explicitly.
                            ///< deserialize (e.g. a node endpoint returned 200 with a
                            ///< body that is not a valid TreeNode). Distinct from
                            ///< LN_ERR_NOT_FOUND (404), LN_ERR_AUTH (401/403) and
                            ///< LN_ERR_CONNECT (no transport / network error).
    LN_ERR_PORT_IN_USE = -9, ///< Another socket already owns the requested loopback
                             ///< port. Returned by ln_mesh_port_start.
    LN_ERR_INTERNAL   = -99
} ln_error_t;

/* ------------------------------------------------------------------ */
/* Opaque handles                                                      */
/* ------------------------------------------------------------------ */

typedef struct ln_client_s  ln_client_t;
typedef struct ln_identity_s ln_identity_t;

/* ------------------------------------------------------------------ */
/* Memory management                                                   */
/* ------------------------------------------------------------------ */

/** Free a string returned by any ln_* function. */
void ln_free(char* ptr);

/* ------------------------------------------------------------------ */
/* Client lifecycle                                                    */
/* ------------------------------------------------------------------ */

/** Receives one SDK log line. See ln_set_log_callback. */
typedef void (*ln_log_fn)(int level, const char* logger, const char* message, void* user);

/** Route the SDK's log lines to the application instead of stdout, for a
 *  host whose stdout is lost (a Windows service, a mobile app).
 *
 *  The SDK logs through one process-wide default logger. This call replaces
 *  it with one that hands every line to `callback`, and a NULL `callback`
 *  puts the stdout logger back. The level in force stays as it is: the
 *  default (info), or debug when LN_DEBUG was set in the environment at the
 *  first ln_create / ln_create_tls. Process-wide, not per client.
 *
 *  Contract for `callback`:
 *  - It runs on SDK threads, while the SDK holds internal locks. It must
 *    return quickly, must not throw (no C++ exception may cross it), and must
 *    not call any ln_* function.
 *  - `logger` and `message` are NUL-terminated UTF-8, valid only during the
 *    call; copy them to keep them. `message` is the line's text without a
 *    timestamp or level prefix. `logger` is "lemonade-nexus-sdk".
 *  - `level` is spdlog's numeric level: 0 trace, 1 debug, 2 info, 3 warn,
 *    4 error, 5 critical. Lines below the level in force are not delivered.
 *  - `callback` and `user` must stay valid until a later ln_set_log_callback
 *    call returns.
 *
 *  Make the call before the first ln_create, or while no SDK thread runs
 *  (no client exists): the logger swap is not synchronized against a log
 *  line in progress on another thread. Returns LN_OK, or LN_ERR_INTERNAL
 *  when the logger could not be installed (nothing changed). */
ln_error_t ln_set_log_callback(ln_log_fn callback, void* user);

/** The root certificates every TLS client the SDK opens verifies servers
 *  against: `path` is a PEM bundle (UTF-8 file path). Process-wide, not per
 *  client; it applies to clients opened after the call, so make it before
 *  the first ln_create_tls. An empty `path` returns to the platform's
 *  default trust (OpenSSL's default paths, the keychain on macOS).
 *
 *  A host whose process has no default trust needs this: iOS and Android
 *  ship no OpenSSL certificate directory, and on Android the process runs
 *  with AT_SECURE set, so OpenSSL also ignores SSL_CERT_FILE there. The
 *  file is read when a client connects, so it must stay in place while
 *  clients exist. Returns LN_OK, LN_ERR_NULL_ARG for a NULL `path`. */
ln_error_t ln_set_ca_bundle_path(const char* path);

/** Create a client connecting to host:port (plaintext HTTP). */
ln_client_t* ln_create(const char* host, uint16_t port);

/** Create a client connecting to host:port (TLS). */
ln_client_t* ln_create_tls(const char* host, uint16_t port);

/** Destroy a client and release resources. */
void ln_destroy(ln_client_t* client);

/* ------------------------------------------------------------------ */
/* Identity management                                                 */
/* ------------------------------------------------------------------ */

/** Generate a new Ed25519 identity keypair. */
ln_identity_t* ln_identity_generate(void);

/** Load an identity from a JSON file. */
ln_identity_t* ln_identity_load(const char* path);

/** Save an identity to a JSON file. */
ln_error_t ln_identity_save(const ln_identity_t* identity, const char* path);

/** Get the public key string ("ed25519:<base64>"). Caller must ln_free(). */
char* ln_identity_pubkey(const ln_identity_t* identity);

/** Destroy an identity and release resources. */
void ln_identity_destroy(ln_identity_t* identity);

/** Configure device-hosted account images after ln_set_identity.
 * cache_root is an absolute UTF-8 directory on this device, scoped to its identity.
 * The client owns the image service and a copy of the identity until destruction.
 * Do not configure concurrently with other avatar calls. No mesh connection is
 * needed until get/put. No image bytes are uploaded to the Nexus API.
 */
ln_error_t ln_account_avatar_configure(ln_client_t* client, const ln_identity_t* identity, const char* cache_root);

/** Sign a v2 image reference containing only group, author, revision and SHA-256.
 * image is a normalized PNG data URL up to 128 KiB and 128x128 pixels, or "" to
 * remove. revision is 1..2^53-1. Membership and Read/Write are checked separately.
 * No network request. Caller owns *out_json on success and must ln_free it.
 * Failure sets *out_json to null. Identity must remain alive during this call.
 */
ln_error_t ln_account_avatar_sign(const ln_identity_t* identity, const char* group_id,
                                  const char* image, uint64_t revision, char** out_json);

/** Read current references/permissions over the private API, then obtain bytes
 * from the local cache or authorized devices over the encrypted mesh. Returns
 * {group_id,revision,can_write,image,pending}. pending=true means no copy was
 * available; it is not a removal. Requires configure, authentication and join.
 * Caller owns *out_json (success or refusal); release it with ln_free. Unsupported
 * reference protocols return LN_ERR_UNSUPPORTED; missing APIs LN_ERR_NOT_FOUND.
 */
ln_error_t ln_account_avatar_get(ln_client_t* client, char** out_json);

/** Cache image locally and publish only the matching signed reference. Empty
 * image is removal. Does not retry conflicting writes. Ownership/errors follow
 * avatar_get. Lost responses retain the staged local copy for later retrieval.
 */
ln_error_t ln_account_avatar_put(ln_client_t* client, const char* record_json, const char* image, char** out_json);

/** Attach an identity to a client for delta signing. */
ln_error_t ln_set_identity(ln_client_t* client, const ln_identity_t* identity);

/* ------------------------------------------------------------------ */
/* Health                                                              */
/* ------------------------------------------------------------------ */

/** GET /api/health. Returns JSON via out_json:
 *  {"status","service","dns_base_domain","rp_id","ok"} and "error" when not ok.
 *  "rp_id" is the WebAuthn relying-party id the network's passkeys are bound to
 *  (empty when the server did not report one); a passkey client must use it,
 *  not a constant. Caller must ln_free(*out_json). */
ln_error_t ln_health(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Authentication                                                      */
/* ------------------------------------------------------------------ */

/** Authenticate with username/password. Returns JSON via out_json. */
ln_error_t ln_auth_password(ln_client_t* client,
                             const char* username,
                             const char* password,
                             char** out_json);

/** Authenticate with passkey/FIDO2 data (JSON string). Returns JSON via out_json. */
ln_error_t ln_auth_passkey(ln_client_t* client,
                            const char* passkey_json,
                            char** out_json);

/** Issue the WebAuthn assertion challenge bound to user_id (POST /api/auth/challenge).
 *  The assertion's clientDataJSON must carry the returned challenge. Returns
 *  {"challenge":"base64url"} via out_json. */
ln_error_t ln_auth_passkey_challenge(ln_client_t* client,
                                     const char* user_id,
                                     char** out_json);

/** Authenticate with a token-link token. Returns JSON via out_json. */
ln_error_t ln_auth_token(ln_client_t* client,
                          const char* token,
                          char** out_json);

/* ------------------------------------------------------------------ */
/* Tree operations                                                     */
/* ------------------------------------------------------------------ */

/** GET /api/tree/node/{id}. Returns JSON via out_json. */
ln_error_t ln_tree_get_node(ln_client_t* client,
                             const char* node_id,
                             char** out_json);

/** POST /api/tree/delta. delta_json is a JSON string of the delta. */
ln_error_t ln_tree_submit_delta(ln_client_t* client,
                                 const char* delta_json,
                                 char** out_json);

/** Create a child node under parent_id. SDK handles delta signing.
 *  node_type: "endpoint", "customer", "relay". Returns JSON via out_json. */
ln_error_t ln_create_child_node(ln_client_t* client,
                                 const char* parent_id,
                                 const char* node_type,
                                 char** out_json);

/** Update an existing node. updates_json is a JSON object with fields to change.
 *  SDK handles delta signing. Returns JSON via out_json. */
ln_error_t ln_update_node(ln_client_t* client,
                           const char* node_id,
                           const char* updates_json,
                           char** out_json);

/** Delete a node. SDK handles delta signing. Returns JSON via out_json. */
ln_error_t ln_delete_node(ln_client_t* client,
                           const char* node_id,
                           char** out_json);

/* ------------------------------------------------------------------ */
/* IPAM                                                                */
/* ------------------------------------------------------------------ */

/** POST /api/ipam/allocate. block_type: "tunnel", "private", "shared". */
ln_error_t ln_ipam_allocate(ln_client_t* client,
                             const char* node_id,
                             const char* block_type,
                             char** out_json);

/* ------------------------------------------------------------------ */
/* Relay                                                               */
/* ------------------------------------------------------------------ */

/** GET /api/relay/list. Returns JSON array via out_json. */
ln_error_t ln_relay_list(ln_client_t* client, char** out_json);

/** POST /api/relay/ticket. Returns JSON via out_json: {peer_id, relay_id,
 *  session_nonce, issued_at, expires_at, network_id, epoch, issuer, signature}.
 *  A Tier 1 server signs the ticket; any relay verifies it against its
 *  verified Tier 1 membership. relay_id must be the relay's base64 node
 *  identity key. peer_id must be the caller's own node id. On failure the
 *  JSON carries "error" and the code reflects the HTTP status. */
ln_error_t ln_relay_ticket(ln_client_t* client,
                            const char* peer_id,
                            const char* relay_id,
                            char** out_json);

/** POST /api/relay/register. reg_json is a JSON string. */
ln_error_t ln_relay_register(ln_client_t* client,
                              const char* reg_json,
                              char** out_json);

/* ------------------------------------------------------------------ */
/* Certificates                                                        */
/* ------------------------------------------------------------------ */

/** GET /api/certs/{domain}. Returns JSON via out_json. */
ln_error_t ln_cert_status(ln_client_t* client,
                           const char* domain,
                           char** out_json);

/** POST /api/certs/issue — request a TLS cert for this client's hostname.
 *  Returns JSON with encrypted cert bundle. Caller must ln_free(*out_json). */
ln_error_t ln_cert_request(ln_client_t* client,
                            const char* hostname,
                            char** out_json);

/** Decrypt an issued certificate bundle. bundle_json is the JSON from ln_cert_request.
 *  Returns JSON with {domain, fullchain_pem, privkey_pem, expires_at}.
 *  Caller must ln_free(*out_json). */
ln_error_t ln_cert_decrypt(ln_client_t* client,
                            const char* bundle_json,
                            char** out_json);

/** The ln_cert_renew_if_needed() target that names this device's group
 *  loopback wildcard certificate, "*.<group-label>.lo.<base_domain>". */
#define LN_CERT_GROUP_LOOPBACK "*"

/** POST /api/certs/issue with scope "group_loopback" — request the wildcard
 *  certificate "*.<group-label>.lo.<base_domain>" of this device's group.
 *  Every name under it resolves to 127.0.0.1. Every device of the group gets
 *  the same private key. Requires an identity (ln_set_identity) and the
 *  session of a joined device of the group; other callers get LN_ERR_AUTH.
 *  Returns the same bundle JSON as ln_cert_request; decrypt it with
 *  ln_cert_decrypt. Caller must ln_free(*out_json). */
ln_error_t ln_cert_request_group(ln_client_t* client, char** out_json);

/** Called once after each certificate renewal, when both files are replaced.
 *  event_json: {target, domain, fullchain_path, privkey_path, expires_at}.
 *  event_json is valid only during the call; do not free it. Runs on an SDK
 *  background thread or on the thread that called ln_cert_renew_if_needed.
 *  The function must return normally (no longjmp, no C++ exception) and must
 *  not call ln_set_cert_renewed_callback or ln_destroy for this client. */
typedef void (*ln_cert_renewed_fn)(const char* event_json, void* user);

/** Set the renewal callback and its user pointer (fn NULL clears it). When
 *  this returns, the previous callback is not running and is not called
 *  again, so its user data may be released. No callback runs after
 *  ln_destroy returns. Returns LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_set_cert_renewed_callback(ln_client_t* client,
                                        ln_cert_renewed_fn fn,
                                        void* user);

/** Keep a certificate in cert_dir current. hostname is the node hostname of
 *  the device certificate, or LN_CERT_GROUP_LOOPBACK. When
 *  cert_dir/fullchain.pem is missing or less than one third of its lifetime
 *  remains, requests the certificate (ln_cert_request flow), decrypts it,
 *  checks that the key matches, and replaces cert_dir/privkey.pem (mode 0600)
 *  and cert_dir/fullchain.pem through temporary files and rename. Then the
 *  renewal callback runs. On failure the old files stay. Registers the
 *  certificate for background renewal while the mesh is enabled; background
 *  attempts back off from 60 s to 6 h after failures. Blocks on the network
 *  when a request is due.
 *  out_json: {status: "renewed"|"not_due"|"failed", domain, expires_at,
 *  fullchain_path, privkey_path, error?}. Returns LN_OK for "renewed" and
 *  "not_due"; otherwise an error code (LN_ERR_AUTH, LN_ERR_CONNECT, ...).
 *  Caller must ln_free(*out_json). */
ln_error_t ln_cert_renew_if_needed(ln_client_t* client,
                                   const char* hostname,
                                   const char* cert_dir,
                                   char** out_json);

/* ------------------------------------------------------------------ */
/* Tree: children                                                      */
/* ------------------------------------------------------------------ */

/** GET /api/tree/children/{parent_id}. Returns JSON array via out_json. */
ln_error_t ln_tree_get_children(ln_client_t* client,
                                 const char* parent_id,
                                 char** out_json);

/* ------------------------------------------------------------------ */
/* Passkey registration                                                */
/* ------------------------------------------------------------------ */

/** POST /api/auth/register — register a passkey credential. */
ln_error_t ln_register_passkey(ln_client_t* client,
                                const char* user_id,
                                const char* credential_id,
                                const char* public_key_x,
                                const char* public_key_y,
                                char** out_json);

/* ------------------------------------------------------------------ */
/* Group membership                                                    */
/* ------------------------------------------------------------------ */

/** Set a member's permissions on a node, replacing its entry. permissions_json
 *  is a JSON array of permission names. The caller must hold "admin" on the node
 *  or an ancestor, and pubkey must belong to a device that joined inside that
 *  admin's group; the server refuses anything else. */
ln_error_t ln_add_group_member(ln_client_t* client,
                                const char* node_id,
                                const char* pubkey,
                                const char* permissions_json,
                                char** out_json);

/** Remove a member's entry from a node. Same rules as ln_add_group_member. */
ln_error_t ln_remove_group_member(ln_client_t* client,
                                   const char* node_id,
                                   const char* pubkey,
                                   char** out_json);

/** The devices of group `group_id` that this identity may see
 *  (GET /api/tree/devices/{id}). out_json is a JSON array of
 *  {node_id, device_name, tunnel_ip, mgmt_pubkey, parent_id, group_id,
 *   is_inference, member, is_self, can_connect, admin}:
 *  - member: the device joined group_id from its own network with an invite
 *    and is placed in parent_id, outside group_id;
 *  - can_connect: this device may connect to it (the mesh peer-list rule);
 *  - admin: its identity administers group_id.
 *  Online state is not part of the list; read it from ln_mesh_peers. A server
 *  without the route answers from the group's children (member, can_connect,
 *  and admin false). On failure out_json is {"error": "..."} and the code
 *  follows the HTTP status (LN_ERR_AUTH, LN_ERR_NOT_FOUND, LN_ERR_CONNECT,
 *  LN_ERR_REJECTED). Release out_json with ln_free. */
ln_error_t ln_get_group_devices(ln_client_t* client, const char* group_id, char** out_json);

/** Every device of this identity's networks: ln_get_group_devices for each
 *  group of ln_list_memberships, home groups first, each device once. Each
 *  entry adds group_role: "home" (this identity's own network) or "member"
 *  (a network it joined with an invite). Same errors and release rule as
 *  ln_get_group_devices. */
ln_error_t ln_list_network_devices(ln_client_t* client, char** out_json);

/** Get members (assignments) of a group node. Returns JSON array via out_json. */
ln_error_t ln_get_group_members(ln_client_t* client,
                                 const char* node_id,
                                 char** out_json);

/** Join an existing group: create endpoint child + allocate tunnel IP. */
ln_error_t ln_join_group(ln_client_t* client,
                          const char* parent_node_id,
                          char** out_json);

/* ------------------------------------------------------------------ */
/* High-level operations                                               */
/* ------------------------------------------------------------------ */

/** Authenticate + create node + allocate IP. Returns JSON via out_json:
 *  {success, node_id, tunnel_ip, private_subnet, mesh_pubkey, error (on
 *  failure), device_name_refused and device_name_suggestion (when the name
 *  from ln_set_device_name was taken; see there), membership}.
 *  membership is present when an invite set with ln_set_link_token met a
 *  device that already has a node: the device stays in its own network and
 *  the invite makes its identity a member of the invite's group instead.
 *  It is {status: "member" | "pending" | "refused", group_id, error (when
 *  refused)}. The join itself succeeds either way.
 *  With an identity set and empty username and password, a key the server
 *  refuses is reported as the server states it; there is no password to
 *  fall back to. `identity_revoked` is true when the server revoked the
 *  key (its account was deleted, or an administrator removed the device):
 *  the key never authenticates again, so the caller replaces it. */
ln_error_t ln_join_network(ln_client_t* client,
                            const char* username,
                            const char* password,
                            char** out_json);

/** Leave the network: delete this device's own node on the server (see
 *  LemonadeNexusClient::leave_network). Requires an established mesh
 *  session. On success the mesh stops and the node id and session token are
 *  cleared. The device key stays valid, so the device can join again later
 *  (for example with a new invite). On failure the mesh stays
 *  up. *out_json is {success, error?}; error names the node, the HTTP status
 *  or that the server was not reached, and the server's reason. The caller
 *  owns *out_json and must release it with ln_free(). Returns LN_OK,
 *  LN_ERR_NULL_ARG, or LN_ERR_REJECTED for any failure. */
ln_error_t ln_leave_network(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Latency-based auto-switching                                        */
/* ------------------------------------------------------------------ */

/** Enable automatic server switching based on latency.
 *  @param threshold_ms  RTT threshold to trigger switch evaluation (default 200.0)
 *  @param hysteresis    Fraction by which new server must be better (default 0.3 = 30%)
 *  @param cooldown_sec  Minimum seconds between switches (default 60)
 */
ln_error_t ln_enable_auto_switching(ln_client_t* client,
                                     double threshold_ms,
                                     double hysteresis,
                                     uint32_t cooldown_sec);

/** Disable automatic server switching. */
ln_error_t ln_disable_auto_switching(ln_client_t* client);

/** Get current latency to the active server in milliseconds.
 *  Returns 0.0 if auto-switching is not enabled. */
double ln_current_latency_ms(ln_client_t* client);

/** Get latency stats for all known servers. Returns JSON array via out_json.
 *  Each element: {host, port, smoothed_rtt_ms, reachable, consecutive_failures}.
 *  Caller must ln_free(*out_json). */
ln_error_t ln_server_latencies(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Mesh dataplane                                                      */
/* ------------------------------------------------------------------ */

/** Generate a Curve25519 keypair for the mesh dataplane.
 *  Returns JSON: {private_key: "base64", public_key: "base64"}.
 *  Caller must ln_free(). */
char* ln_generate_keypair(void);

/* ------------------------------------------------------------------ */
/* Mesh P2P networking                                                 */
/* ------------------------------------------------------------------ */

/** Enable mesh networking with default config.
 *  Requires node_id to be set (via ln_set_node_id or ln_join_network). */
ln_error_t ln_mesh_enable(ln_client_t* client);

/** Enable mesh networking with custom config (JSON string).
 *  Config JSON keys: peer_refresh_interval_sec, heartbeat_interval_sec,
 *  stun_refresh_interval_sec, prefer_direct, auto_connect, listen_port. A
 *  key that is left out keeps the default of ln_mesh_enable
 *  (heartbeat_interval_sec 3, peer_refresh_interval_sec 30, listen_port 0).
 *  listen_port (default 0) is the local UDP port of the mesh dataplane
 *  socket. 0 takes a port the OS chooses at every start. A non-zero port is
 *  bound exclusively at every start and rebind (join, this call, ln_resume),
 *  so a router mapping or a manual port forward to it stays valid; a port
 *  that cannot be bound is an error (the dataplane stays down, or stays
 *  suspended at ln_resume), never a different port. A port other than the
 *  one in use restarts the dataplane. ln_mesh_status reports the port in
 *  use as dataplane_port. A value outside 0..65535 is LN_ERR_INTERNAL.
 *  stun_refresh_interval_sec (default 60) sets how often the client learns
 *  its reflexive address from the server's STUN service and publishes it for
 *  hole punching; 0 turns this off. prefer_direct (default true) keeps
 *  probing a relayed peer's direct endpoint and moves the peer back to a
 *  direct path when a probe gets an authenticated handshake; false keeps
 *  every peer on a relay when one is available. */
ln_error_t ln_mesh_enable_config(ln_client_t* client, const char* config_json);

/** Disable mesh networking and remove all mesh peers from the tunnel. */
ln_error_t ln_mesh_disable(ln_client_t* client);

/** Get mesh tunnel status as JSON.
 *  Returns: {is_up, tunnel_ip, peer_count, online_count,
 *  total_rx_bytes, total_tx_bytes, peers: [...], needs_rejoin, tunnel_up,
 *  tunnel_mtu, dataplane_port, mapped_endpoint, mapping_protocol}.
 *  Each peer has the fields ln_mesh_peers documents.
 *  dataplane_port is the local UDP port the mesh dataplane socket is bound
 *  to (the listen_port of ln_mesh_enable_config when one is set, else the
 *  port the OS chose), read live; 0 while the dataplane is down.
 *  mapped_endpoint is the "a.b.c.d:port" the router maps to that port with
 *  PCP or NAT-PMP, published as this device's mesh endpoint while the lease
 *  is live, and mapping_protocol is "pcp" or "natpmp"; both are "" while
 *  no mapping is live (the router speaks neither protocol, refused, or the
 *  lease ended).
 *  needs_rejoin is true when the Tier 1 server that issued the session left
 *  the verified membership and the SDK could not move the session by itself
 *  (no identity set, or the silent join failed; see
 *  ln_set_session_moved_callback): the session is dropped and private-API
 *  calls are refused until ln_join_network succeeds again, which clears it.
 *  tunnel_up is true while the tunnel to the session server is alive: the
 *  server's dataplane peer sent an authenticated packet or a handshake
 *  within the last 20 s (the SDK's own heartbeat crosses the tunnel every
 *  3 s, so this is several missed heartbeats), or the mesh was enabled less
 *  than 20 s ago and has carried nothing yet. It is false while the mesh is
 *  not enabled. Read it instead of inferring tunnel health from the peers:
 *  a host that expects the mesh up and reads false should call ln_resume
 *  and, when it stays false, rebuild the mesh (ln_mesh_disable,
 *  ln_join_network, ln_mesh_enable).
 *  Caller must ln_free(*out_json). */
ln_error_t ln_mesh_status(ln_client_t* client, char** out_json);

/** Called once after each session move. The Tier 1 server that issued the
 *  session leaves the membership at an epoch boundary: the SDK verifies the
 *  membership again from the pinned Genesis key and, with an identity set
 *  (ln_set_identity), authenticates through another verified Tier 1 server,
 *  joins again, and restarts the mesh as it was. The server's notice never
 *  chooses the next server. Without an identity, or when that join fails,
 *  the session is dropped and ln_mesh_status reports needs_rejoin.
 *  event_json: {from_node_id, from_host, to_node_id, to_host, epoch, silent,
 *  error}. silent is true when the SDK moved the session by itself (the
 *  application's state is intact); false when the application must call
 *  ln_join_network, and error says why. to_node_id and to_host are empty
 *  when no new session was issued.
 *  event_json is allocated for this call: the callback owns it and releases
 *  it with ln_free(), during the call or later from any thread, so a binding
 *  may hand the event to another thread. Runs on an SDK background thread,
 *  or on the thread whose call found the server gone. The function must
 *  return normally (no longjmp, no C++ exception) and must not call
 *  ln_set_session_moved_callback or ln_destroy for this client. */
typedef void (*ln_session_moved_fn)(char* event_json, void* user);

/** Set the session-move callback and its user pointer (fn NULL clears it).
 *  When this returns, the previous callback is not running and is not called
 *  again, so its user data may be released. No callback runs after
 *  ln_destroy returns. Returns LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_set_session_moved_callback(ln_client_t* client,
                                         ln_session_moved_fn fn,
                                         void* user);

/** Called when something the application shows about the mesh may have
 *  changed, so it reads it again instead of polling. event_json is
 *  {"event": name}:
 *  - "peers": a mesh peer was added or removed, or changed its online state,
 *    path or relay (ln_get_mesh_peers, ln_mesh_status).
 *  - "devices": the device list may have changed (ln_list_network_devices).
 *    The server's event socket reported a change or opened again, the mesh
 *    resumed after a suspension, or, from a server without the event socket,
 *    the peer list changed.
 *  - "port": the mesh port's devices changed (ln_mesh_port_status).
 *  An event names no device and carries no data; other names may be added.
 *  event_json is allocated for this call: the callback owns it and releases
 *  it with ln_free(), during the call or later from any thread. Runs on an
 *  SDK background thread. The function must return normally (no longjmp, no
 *  C++ exception) and must not call ln_set_mesh_event_callback or ln_destroy
 *  for this client. */
typedef void (*ln_mesh_event_fn)(char* event_json, void* user);

/** Set the mesh event callback and its user pointer (fn NULL clears it).
 *  When this returns, the previous callback is not running and is not called
 *  again, so its user data may be released. No callback runs after
 *  ln_destroy returns. Returns LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_set_mesh_event_callback(ln_client_t* client, ln_mesh_event_fn fn, void* user);

/** Get current mesh peers as JSON array.
 *  Each peer: {node_id, hostname, mesh_pubkey, tunnel_ip, private_subnet,
 *  endpoint, local_endpoints, relay_endpoint, path, is_online,
 *  server_online, last_handshake, last_rx, rx_bytes, tx_bytes, latency_ms,
 *  keepalive, last_seen, mgmt_pubkey, peer_permissions}.
 *  is_online says whether this device has a working path to the peer;
 *  server_online is the server's online bit for it as of the last peer
 *  refresh (the peer is connected to the network). A peer with
 *  server_online and no working path is still connecting.
 *  local_endpoints are the peer's LAN endpoints ("a.b.c.d:port") that the
 *  SDK probes because the peer is on this device's network (the same public
 *  address, or a LAN endpoint inside one of this device's subnets); empty
 *  otherwise. path is the route the peer's traffic takes now: "lan" (one of
 *  local_endpoints), "direct" (another direct address, normally the punched
 *  public endpoint), "relay", or "" (no working path yet, or the path went
 *  silent).
 *  last_handshake, last_rx and last_seen are Unix seconds (0 = none):
 *  last_rx is the last authenticated packet from the peer (keepalives
 *  included), last_seen the server's last contact with it.
 *  peer_permissions lists what the peer's key holds on this device and its
 *  ancestor groups ("admin", "svc:<family>", ...), as the server reports it;
 *  the service ingress (ln_mesh_service_set_catalog) enforces them.
 *  A peer whose traffic goes through a relay (relay fallback) has a non-empty
 *  relay_endpoint ("ip:port" of the relay); ln_mesh_status also reports its
 *  endpoint as empty.
 *  Caller must ln_free(*out_json). */
ln_error_t ln_mesh_peers(ln_client_t* client, char** out_json);

/** Check the mesh paths now instead of on their intervals: fetch the peer
 *  list and sync the dataplane, query STUN, start a new punch burst toward
 *  every peer without a direct path, and run the relay fallback, in one
 *  orchestrator pass. Call it when the network changed (another Wi-Fi, a
 *  VPN, cellular). For a return from a suspension call ln_resume instead.
 *  Returns at once; the pass runs on the orchestrator thread. No effect
 *  while the mesh is disabled. */
ln_error_t ln_mesh_refresh(ln_client_t* client);

/** The host process returned to the foreground after a suspension (an iOS
 *  app became active again, a laptop woke). Call it from the platform's
 *  foreground notification, every time. Safe at any time, also before a
 *  join or while the mesh is disabled, and it never blocks on the network.
 *  It opens a new dataplane UDP socket (the OS may have defuncted the old
 *  one; see ln_suspend) and sends a fresh handshake from it to every
 *  dataplane peer so the tunnel is re-keyed on the new path at once, drops
 *  every private-API connection from before the
 *  suspension (a request still waiting on one fails at once and dials
 *  again), closes the event socket so it opens again, clears the private
 *  transport's breaker and its unanswered-request window, and runs the
 *  mesh orchestrator's resume pass now: peer refresh, STUN, heartbeat, a
 *  punch burst, the relay fallback with its backoff and relay cooldowns
 *  forgotten, and a "devices" mesh event. The SDK also runs that pass by
 *  itself when its loop finds a wall-clock gap, so a host that never calls
 *  this still recovers, only later: the next private request may first
 *  wait out the read timeout of a dead connection. Returns LN_OK, or
 *  LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_resume(ln_client_t* client);

/** The host process is about to be suspended (an iOS app left the
 *  foreground and its grace period ended, Android stopped the app). Call
 *  it before the OS freezes the process, after ln_stop_mesh_port and
 *  ln_disable_mesh when the host uses them. It closes the dataplane's UDP
 *  socket and the loopback listeners the private API dials through,
 *  keeping the netstack and every peer and session, and drops every
 *  private-API connection: iOS and Android defunct the sockets of a
 *  suspended app, a defunct UDP socket receives nothing and a defunct
 *  listener refuses every connect, so they are given up now and ln_resume
 *  opens new ones. Never blocks on the network.
 *  Safe at any time; a no-op while the mesh is disabled. Returns LN_OK, or
 *  LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_suspend(ln_client_t* client);

/* ------------------------------------------------------------------ */
/* Identity: seed-based creation                                       */
/* ------------------------------------------------------------------ */

/** Create an Ed25519 identity from a 32-byte seed.
 *  Useful when the seed is derived from PBKDF2(username, password). */
ln_identity_t* ln_identity_from_seed(const uint8_t* seed, uint32_t seed_len);

/** Derive a 32-byte Ed25519 seed from username + password via PBKDF2-SHA256.
 *  Returns base64-encoded seed string. Caller must ln_free().
 *  Uses 100,000 iterations with salt "lemonade-nexus:{username}". */
char* ln_derive_seed(const char* username, const char* password);

/* ------------------------------------------------------------------ */
/* Account group-key envelopes (zero-knowledge multi-device sharing)   */
/* ------------------------------------------------------------------ */

/** Generate a fresh 32-byte account group key (base64). Caller must ln_free().
 *  Returns NULL on failure. */
char* ln_group_key_generate(void);

/** Seal a group key to a recipient device's Ed25519 public key
 *  ("ed25519:<b64>" or raw base64). Returns JSON {ephemeral_pubkey, wrapped_key}
 *  (base64). Caller must ln_free(). Returns NULL on malformed input. */
char* ln_group_key_wrap(const char* recipient_ed25519_pubkey, const char* group_key_b64);

/** Open a group-key envelope (JSON {ephemeral_pubkey, wrapped_key}) with the
 *  given identity's private key. Returns the group key (base64). Caller must
 *  ln_free(). Returns NULL if the envelope is not addressed to us / is corrupt. */
char* ln_group_key_unwrap(const ln_identity_t* identity, const char* envelope_json);

/* ------------------------------------------------------------------ */
/* Per-user identity store (protected by the OS keystore)              */
/* ------------------------------------------------------------------ */

/* The store keeps one identity for the effective OS user. The 32-byte seed
 * is wrapped with a random key-encryption key (KEK) and the KEK lives in the
 * OS keystore: the login keychain on macOS ("keychain"), a user-scope DPAPI
 * blob on Windows ("dpapi"), the Secret Service through libsecret on Linux
 * ("libsecret"). The file `identity.v2.json` in the user directory holds the
 * public key, the wrapped seed and the KEK reference; it never holds the seed
 * or the KEK. When no keystore is usable the functions return
 * LN_ERR_UNSUPPORTED and write nothing; there is no plaintext fallback.
 * The ln_identity_user_* functions serialize against each other and are
 * thread-safe. No output of these functions carries secret material. */

/** The per-user identity directory as UTF-8:
 *  macOS `~/Library/Application Support/LemonadeNexus/identity`,
 *  Windows `%LOCALAPPDATA%\LemonadeNexus\identity`,
 *  Linux `${XDG_DATA_HOME:-~/.local/share}/lemonade-nexus/identity`.
 *  The home directory is that of the effective user (never SUDO_USER); HOME
 *  is consulted only when the account database has none. The directory is
 *  not created by this call. Returns NULL when it cannot be resolved.
 *  Caller must ln_free(). */
char* ln_identity_user_dir(void);

/** Report the store as JSON {present, backend, unlocked, public_key?, dir}.
 *  `backend` is "keychain" | "dpapi" | "libsecret" | "none" (none means no
 *  usable keystore in this process). `unlocked` is true when the stored
 *  identity loads right now; computing it reads the KEK from the keystore,
 *  which may ask the OS for access. `public_key` ("ed25519:<base64>") is
 *  present only when a file exists. Caller must ln_free(*out_json).
 *  @return LN_OK, or LN_ERR_NULL_ARG for a NULL argument. */
ln_error_t ln_identity_user_status(char** out_json);

/** Load the user's stored identity. Caller owns the handle and must
 *  ln_identity_destroy() it. `out_err` may be NULL; otherwise it receives
 *  LN_OK, LN_ERR_NOT_FOUND (nothing stored), LN_ERR_AUTH (keystore locked
 *  or access denied), LN_ERR_UNSUPPORTED (no usable keystore, or the file
 *  was wrapped by another keystore), LN_ERR_REJECTED (the file or the
 *  wrapped seed failed verification, or the keystore no longer has the
 *  KEK: remove and create again), or LN_ERR_INTERNAL.
 *  @return the identity, or NULL on failure. */
ln_identity_t* ln_identity_user_load(ln_error_t* out_err);

/** Create a new identity for the user and store it. Fails with
 *  LN_ERR_REJECTED when an identity file is present, LN_ERR_UNSUPPORTED
 *  when no keystore is usable (no file is written), LN_ERR_AUTH when the
 *  keystore refuses, LN_ERR_INTERNAL when the file cannot be written (the
 *  keystore item is removed again). `out_err` may be NULL. Caller owns the
 *  handle and must ln_identity_destroy() it.
 *  @return the identity, or NULL on failure. */
ln_identity_t* ln_identity_user_create(ln_error_t* out_err);

/** Store an existing identity for the user, for a one-time migration from
 *  an identity.json file. The handle stays owned by the caller.
 *  @return LN_OK; LN_ERR_NULL_ARG; LN_ERR_REJECTED when an identity file is
 *          present or the identity is not valid; LN_ERR_UNSUPPORTED,
 *          LN_ERR_AUTH and LN_ERR_INTERNAL as for ln_identity_user_create. */
ln_error_t ln_identity_user_import(const ln_identity_t* identity);

/** Remove the user's stored identity: the keystore item first, then the
 *  file. The file stays when the keystore refuses to remove the item, so
 *  the call can be repeated.
 *  @return LN_OK; LN_ERR_NOT_FOUND when nothing is stored; LN_ERR_AUTH or
 *          LN_ERR_INTERNAL when the keystore item or the file cannot be
 *          removed. */
ln_error_t ln_identity_user_remove(void);

/* ------------------------------------------------------------------ */
/* Identity hand-off (single-use sealed transfer between processes)    */
/* ------------------------------------------------------------------ */

/* The receiver (for example a daemon) begins a hand-off and publishes the
 * request; the sender (a process in the user's session) seals its identity
 * to the request and returns the envelope; the receiver opens it once. The
 * ephemeral secret of a request is wiped on the first open whatever its
 * result, so an envelope cannot be replayed. A request expires after 60 s.
 * The envelope carries ciphertext only. A handle is not thread-safe except
 * for ln_identity_handoff_open, which serializes concurrent calls. */

typedef struct ln_handoff_s ln_handoff_t;

/** Receiver: create an ephemeral X25519 key and the request JSON
 *  {alg:"x25519-sealedbox-v1", pubkey, nonce, expires_at} (base64 values,
 *  expires_at in Unix seconds). Caller must ln_free(*out_request_json) and
 *  ln_identity_handoff_destroy() the handle.
 *  @return the handle, or NULL for a NULL argument or on failure
 *          (*out_request_json is then NULL). */
ln_handoff_t* ln_identity_handoff_begin(char** out_request_json);

/** Sender: seal `identity` to a request. Returns the envelope JSON
 *  {alg, nonce, sealed}; the seed is sealed together with the request nonce,
 *  so the envelope opens only for that request. Caller must ln_free().
 *  @return the envelope, or NULL for a NULL argument, an invalid identity,
 *          a malformed request, or an unknown alg. */
char* ln_identity_handoff_seal(const ln_identity_t* identity, const char* request_json);

/** Receiver: open an envelope. The first call on a handle consumes its
 *  ephemeral secret whatever the result; a later call fails. `out_err` may
 *  be NULL; otherwise it receives LN_OK, LN_ERR_NULL_ARG (nothing consumed),
 *  LN_ERR_REJECTED (handle already used, request expired, wrong alg, or an
 *  envelope for another request), LN_ERR_PARSE (malformed envelope),
 *  LN_ERR_AUTH (the sealed box does not open for this request), or
 *  LN_ERR_INTERNAL. Caller owns the returned handle and must
 *  ln_identity_destroy() it.
 *  @return the identity, or NULL on failure. */
ln_identity_t* ln_identity_handoff_open(ln_handoff_t* handoff, const char* envelope_json,
                                        ln_error_t* out_err);

/** Destroy a hand-off handle and wipe its ephemeral secret if still present.
 *  NULL is ignored. */
void ln_identity_handoff_destroy(ln_handoff_t* handoff);

/** Parse an identity from JSON text in the identity.json format
 *  {"public_key":"<base64>","private_key":"<base64>"} held in memory, for
 *  migration tooling. The caller keeps ownership of `json_text` and should
 *  wipe it afterwards. Caller must ln_identity_destroy() the handle.
 *  @return the identity, or NULL for a NULL argument or malformed text. */
ln_identity_t* ln_identity_from_json(const char* json_text);

/* ------------------------------------------------------------------ */
/* Ed25519 challenge-response authentication                           */
/* ------------------------------------------------------------------ */

/** Authenticate using the client's Ed25519 identity (challenge-response).
 *  Requires ln_set_identity() to have been called first.
 *  Returns JSON: {authenticated, user_id, session_token, error,
 *  identity_revoked}. `identity_revoked` is true when the server revoked
 *  the key (a deleted account or a removed device); see ln_join_network. */
ln_error_t ln_auth_ed25519(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Stats & server listing                                              */
/* ------------------------------------------------------------------ */

/** GET /api/stats. Returns JSON: {service, peer_count, private_api_enabled}. */
ln_error_t ln_stats(ln_client_t* client, char** out_json);

/** GET /api/servers. Returns JSON array of server entries. */
ln_error_t ln_servers(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Retired endpoints (kept for ABI stability)                          */
/* ------------------------------------------------------------------ */

/** Retired: /api/trust/status no longer exists. Returns LN_ERR_UNSUPPORTED. */
ln_error_t ln_trust_status(ln_client_t* client, char** out_json);

/// Generic authenticated call to a private-API route over the mesh.
/// `method` is "GET" or "POST"; `body_json` is the request body ("" for GET).
/// On success `*out_json` receives the raw JSON response body (free with
/// ln_free). Reachable only once the mesh tunnel is up.
ln_error_t ln_private_api_call(ln_client_t* client, const char* method,
                               const char* path, const char* body_json,
                               char** out_json);

/** Retired: /api/trust/peer/{pubkey} no longer exists. Returns LN_ERR_UNSUPPORTED. */
ln_error_t ln_trust_peer(ln_client_t* client, const char* pubkey, char** out_json);

/* ------------------------------------------------------------------ */
/* DDNS status                                                         */
/* ------------------------------------------------------------------ */

/** GET /api/ddns/status. Returns JSON with DDNS credential status. */
ln_error_t ln_ddns_status(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Retired endpoints (kept for ABI stability)                          */
/* ------------------------------------------------------------------ */

/** Retired: /api/enrollment/status no longer exists. Returns LN_ERR_UNSUPPORTED. */
ln_error_t ln_enrollment_status(ln_client_t* client, char** out_json);

/** Retired: /api/governance/proposals no longer exists. Returns LN_ERR_UNSUPPORTED. */
ln_error_t ln_governance_proposals(ln_client_t* client, char** out_json);

/** Retired: /api/governance/propose no longer exists. Returns LN_ERR_UNSUPPORTED. */
ln_error_t ln_governance_propose(ln_client_t* client,
                                   uint8_t parameter,
                                   const char* new_value,
                                   const char* rationale,
                                   char** out_json);

/* ------------------------------------------------------------------ */
/* Attestation manifests                                               */
/* ------------------------------------------------------------------ */

/** GET /api/attestation/manifests. Returns JSON with manifest list. */
ln_error_t ln_attestation_manifests(ln_client_t* client, char** out_json);

/* ------------------------------------------------------------------ */
/* Routing layer (connect-by-identifier)                               */
/* ------------------------------------------------------------------ */

/** GET /api/routing/profile. Returns the authorized endpoint profile JSON.
 *  Caller must ln_free(*out_json). */
ln_error_t ln_routing_profile(ln_client_t* client, int page, int page_size,
                              char** out_json);

/** POST /api/routing/request. conn_nonce_b64 is a client-chosen 16-byte nonce
 *  (base64). Returns {connection_id,state} JSON. Caller must ln_free(*out_json). */
ln_error_t ln_routing_request(ln_client_t* client, const char* identifier,
                              const char* conn_nonce_b64, const char* client_mesh_pubkey,
                              char** out_json);

/** GET /api/routing/session/{id}. Returns session-state JSON. ln_free(*out_json). */
ln_error_t ln_routing_connection_status(ln_client_t* client, const char* connection_id,
                                        char** out_json);

/* ------------------------------------------------------------------ */
/* Session management                                                  */
/* ------------------------------------------------------------------ */

/** Set the session token for authenticated API calls. */
ln_error_t ln_set_session_token(ln_client_t* client, const char* token);

/** Get the current session token. Caller must ln_free(). Returns NULL if not set. */
char* ln_get_session_token(ln_client_t* client);

/** Set the node ID. */
ln_error_t ln_set_node_id(ln_client_t* client, const char* node_id);

/** Get the current node ID. Caller must ln_free(). Returns NULL if not set. */
char* ln_get_node_id(ln_client_t* client);

/** Set the single-use invite to include in the next ln_join_network: the
 *  8-digit invite code or the full link token ("lnk_" and 64 hex digits),
 *  both from ln_invite_create on an already-joined device. "" clears it.
 *  LN_ERR_REJECTED, and nothing stored, for any other value; no request is
 *  sent. */
ln_error_t ln_set_link_token(ln_client_t* client, const char* token);

/** Join as a Lemonade server (Tier 3, nonzero) or a client (Tier 4, zero, the
 *  default). Applies to the next ln_join_network; the server records it when it
 *  creates this device's endpoint. */
ln_error_t ln_set_inference_node(ln_client_t* client, int inference);

/** Set the device name for the next ln_join_network that creates this
 *  device's node (a device that already joined keeps its stored name; rename
 *  it with ln_update_node). NULL or "" clears it, and the server then names
 *  the device "endpoint-<8 hex digits>". The username argument of
 *  ln_join_network is not a device name. When the name folds to a mesh-port
 *  label that another device of the target group holds, the join still
 *  succeeds under the server's default name, and its JSON carries
 *  device_name_refused: true and device_name_suggestion (a free name, or ""
 *  when unknown) for a rename. Returns LN_ERR_NULL_ARG when client is NULL,
 *  and LN_ERR_REJECTED, with nothing stored, for a name longer than 64 bytes,
 *  with a control character or one of ;|&$`(){}<>'"\, or without a letter or
 *  digit. */
ln_error_t ln_set_device_name(ln_client_t* client, const char* name);

/** Mint a device link token for adding another device to this account's group.
 *  Same as ln_invite_create(client, NULL, NULL, ttl_sec, out_json), with
 *  the same return codes: LN_ERR_AUTH when the server refuses the caller
 *  (no add_child on the group), LN_ERR_CONNECT when no server answered,
 *  and the server's reason in out_json's "error".
 *  Requires an established mesh session. Returns {link_token, code,
 *  group_node_id, target_node_id, permissions, expires_at, code_expires_at}
 *  JSON. ln_free(*out_json). */
ln_error_t ln_link_token_create(ln_client_t* client, uint32_t ttl_sec, char** out_json);

/* ------------------------------------------------------------------ */
/* Invites, memberships, and moves                                     */
/* ------------------------------------------------------------------ */

/** Mint a single-use invite into a group: a link token and the 8-digit
 *  invite code that names the same invite. One call serves both invite
 *  flows:
 *   - target_node_id NULL or "": this account's own top-level group.
 *   - target_node_id a group id: that group (for example a subgroup, or
 *     another user's group where this account holds add_child).
 *  permissions_json: NULL for the server default (["read","connect_private"],
 *  reduced to what the caller holds), or a JSON array of permission names
 *  from "read", "write", "add_child", "connect_private", "connect_shared".
 *  The server refuses a target where the caller lacks add_child (403), a
 *  permission the caller does not hold (403), a name an invite cannot grant
 *  such as "admin" (400), and a target that is not a group (400).
 *  A new device joins under the target with the code or the token
 *  (ln_set_link_token and ln_join_network). An account that already joined
 *  becomes a member with ln_invite_accept. Requires an established mesh
 *  session.
 *  On success *out_json is {link_token, code, group_node_id, target_node_id,
 *  permissions, expires_at, code_expires_at}. link_token is "lnk_" and 64
 *  hex digits and works until expires_at. code is 8 decimal digits, works
 *  until code_expires_at (at most 10 minutes after minting). A server
 *  refuses code attempts from an address after 5 wrong codes within 10
 *  minutes, and all codes after 100 wrong codes from anywhere within 10
 *  minutes; the token still works then. Both are returned once and are
 *  never stored in clear.
 *  On failure *out_json carries "error" when the server answered. The
 *  strings passed in are not retained. The caller owns
 *  *out_json and must release it with ln_free(). Returns LN_ERR_NULL_ARG when
 *  client or out_json is NULL, LN_ERR_REJECTED for malformed
 *  permissions_json, else the mapped HTTP result. */
ln_error_t ln_invite_create(ln_client_t* client,
                            const char* target_node_id,
                            const char* permissions_json,
                            uint32_t ttl_sec,
                            char** out_json);

/** Accept an invite as an account that already joined ("join another
 *  network"). link_token is the 8-digit invite code or the full link token.
 *  This identity becomes a member of the invite's group with the invite's
 *  permissions; nothing this account owns moves. Its own device can then
 *  reach the group's devices, and they can reach it, as the permissions
 *  allow. The invite is single use and is not spent by a refusal.
 *  On success *out_json is {success, node_id, permissions, status}, where
 *  status is "member", or "pending" with an op_id while a tree operation
 *  commits. LN_ERR_REJECTED, with an "error" and no request sent, when
 *  link_token is neither a code nor a token; LN_ERR_AUTH for an invalid,
 *  expired, used, or locked-out invite or an inviter that lost its
 *  permission; LN_ERR_REJECTED when this identity already belongs to the
 *  group or has not joined. The caller owns *out_json and must release it
 *  with ln_free(). Requires an established mesh session. */
ln_error_t ln_invite_accept(ln_client_t* client,
                            const char* link_token,
                            char** out_json);

/** List the groups this identity belongs to. *out_json is {memberships:
 *  [{node_id, hostname, parent_id, owner_pubkey, role, permissions}]} where
 *  role is "home" (a group this identity joined or owns) or "member" (a
 *  group entered through an invite). permissions are this identity's own.
 *  The caller owns *out_json and must release it with ln_free(). Requires an
 *  established mesh session. */
ln_error_t ln_memberships_list(ln_client_t* client, char** out_json);

/** Leave a group entered through an invite: removes this identity's own
 *  entry on group_node_id. A group owner removes a member with
 *  ln_remove_group_member instead. Refused (LN_ERR_AUTH) for a home group.
 *  *out_json is {success, node_id, error?}. The caller owns *out_json and
 *  must release it with ln_free(). Requires an identity (ln_set_identity). */
ln_error_t ln_membership_leave(ln_client_t* client,
                               const char* group_node_id,
                               char** out_json);

/** Move a device (Endpoint) or a subgroup under another group. Needs
 *  delete_node on the device or admin above it (admin above a subgroup), and
 *  add_child on new_parent_id or admin above it. A top-level group and the
 *  root never move, and a node never moves under itself. The node keeps its
 *  id, tunnel address, and own assignments; the move grants nothing in the
 *  new group. *out_json is {success, node_id, parent_id}, or carries "error".
 *  LN_ERR_AUTH when the caller lacks a right, LN_ERR_NOT_FOUND for an unknown
 *  node, LN_ERR_REJECTED for an invalid move. The caller owns *out_json and
 *  must release it with ln_free(). Requires an established mesh session. */
ln_error_t ln_move_node(ln_client_t* client,
                        const char* node_id,
                        const char* new_parent_id,
                        char** out_json);

/** Check a device name before a join or a rename. Device names fold to one
 *  mesh-port label ("Work PC" and "work-pc" are both "work-pc"); the tree
 *  refuses a join or a hostname update whose label another device of the
 *  same group already holds (HTTP 409, an "error" that names that device),
 *  and a name with no letter or digit. This call asks a Tier 1 server first.
 *  Give group_node_id (this identity needs read on the group) or link_token
 *  (an invite, as its 8-digit code or full token: its target group is
 *  checked and the invite is NOT spent); the other may be NULL or "", but
 *  not both. Advisory only: a name reported available can still be taken
 *  before it is used.
 *  *out_json is {label, available, conflicts: [{node_id, device_name}],
 *  suggestion} (suggestion is a free label such as "work-pc-2"), or carries
 *  "error" when the server refused or was not reached. The caller owns
 *  *out_json and must release it with ln_free(). Needs a session (ln_auth_*
 *  or ln_set_session_token) and a verified Tier 1 server; no mesh session.
 *  LN_ERR_NULL_ARG when client, name, or out_json is NULL or neither scope is
 *  given, LN_ERR_REJECTED (no request sent) when link_token is neither a
 *  code nor a token, LN_ERR_AUTH without read on the group or for an invalid
 *  invite, LN_ERR_NOT_FOUND for an unknown group, LN_ERR_CONNECT when no
 *  Tier 1 server answered. */
ln_error_t ln_check_device_name(ln_client_t* client,
                                const char* name,
                                const char* group_node_id,
                                const char* link_token,
                                char** out_json);

/* ------------------------------------------------------------------ */
/* Account deletion                                                    */
/* ------------------------------------------------------------------ */

/** Permanently delete this identity's account. IRREVERSIBLE.
 *  The SDK asks the session's server for a challenge, signs an account
 *  deletion proof with the identity set by ln_set_identity (a session token
 *  alone cannot delete an account), and sends it. The server removes:
 *   - this account's groups (its "customer-<user_id>" group and every group
 *     or device its key owns) and everything beneath them, including devices
 *     that other users placed there through invites (those users keep their
 *     own accounts and lose access to this network);
 *   - this identity's memberships in other users' groups and every grant
 *     that names its keys;
 *   - its group-key envelopes, chat blobs, link tokens (invites), passkey
 *     credentials, device certificates, DNS names, and tunnel addresses;
 *   - its key: it can no longer authenticate, and its sessions end.
 *  The application root is never removed or changed. When this key also
 *  owns the root, the root and the key stay; only the account goes.
 *  On success (status "deleted") the client stops the mesh, clears its
 *  session token and node id, and stops the account image service. With tree
 *  operations on, the answer can be status "pending" with an op_id while
 *  Tier 1 commits the deletion.
 *  A committed deletion revokes the key before its answer travels back, and
 *  the tunnel the answer takes can end with the account. When the request
 *  gets no answer (or no session is left to ask for the challenge), the
 *  client authenticates once more: a key refused as revoked confirms the
 *  deletion, and the answer is status "deleted" with `confirmed: "revoked"`
 *  and an empty account_id. A key still accepted leaves the failure as is.
 *  Local files stay. The caller deletes them after success: the identity
 *  file (ln_identity_save path), the account image cache
 *  (ln_account_avatar_configure cache_root), the certificate directory
 *  (ln_mesh_port_set_cert_dir), and any copy of the session token.
 *  On success *out_json is {success, status, account_id, removed_nodes?,
 *  op_id?}; on failure it carries "error". The caller owns *out_json and must
 *  release it with ln_free(). Returns LN_ERR_NULL_ARG for a NULL argument,
 *  LN_ERR_NO_IDENTITY without an identity, LN_ERR_AUTH for a refused proof or
 *  session, LN_ERR_CONNECT when the server cannot be reached, else the mapped
 *  HTTP result. Requires an established mesh session. Not thread-safe with
 *  other calls on the same client. */
ln_error_t ln_account_delete(ln_client_t* client, char** out_json);

/** Publish a local service to mesh peers: our mesh IP:vport bridges to `target`
 *  ("tcp:127.0.0.1:PORT"). Requires an active mesh; re-applied on re-join. A
 *  port with a service catalog (ln_mesh_service_set_catalog) is served through
 *  the SDK's ingress front end instead of a raw bridge; its target must be
 *  "tcp:<host>:<port>". */
ln_error_t ln_mesh_expose_service(ln_client_t* client, uint16_t vport, const char* target);

/* ------------------------------------------------------------------ */
/* Service catalog and route policy                                    */
/* ------------------------------------------------------------------ */

/** Register the route catalog of the service exposed on `vport`, replacing any
 *  previous catalog of that port. catalog_json:
 *    {"version": <uint>, "app": {"name": "...", "version": "..."},
 *     "families": [{"name": "inference",
 *                   "routes": [{"methods": ["POST"], "path": "/api/v1/chat/completions"},
 *                              {"methods": ["GET"], "prefix": "/api/v1/models"}]}]}
 *  `version` is required; `app` is optional. Family names match
 *  [a-z0-9][a-z0-9_.-]{0,62} and are unique. A route needs at least one method
 *  and exactly one of `path` (exact) or `prefix` (the prefix itself and every
 *  path below it), both absolute; the same method and path or prefix may
 *  appear only once. At most 64 families, 1024 routes and 256 KiB of JSON.
 *
 *  From then on the SDK terminates HTTP at that port's mesh ingress. For each
 *  request it attributes the connection to the mesh peer it came from (the
 *  source tunnel address, which the dataplane binds to the sending peer's
 *  key), matches method and path to the first route of the catalog, in
 *  catalog order, and forwards the request to the local service only when the
 *  peer's peer_permissions (ln_mesh_peers) hold "admin" or "svc:<family>".
 *  Allowed requests reach the service with the trusted headers
 *  X-Nexus-Peer-Node, X-Nexus-Peer-Key, X-Nexus-Peer-Permissions
 *  (comma-separated), X-Nexus-Family and X-Nexus-Catalog-Version; any
 *  client-supplied X-Nexus-* header is removed first. Status, Content-Type
 *  and streamed bodies pass through unchanged. GET /.nexus/catalog is
 *  answered by the SDK itself with the catalog for any attributed peer.
 *
 *  Every refusal answers HTTP 403 with Content-Type application/json and the
 *  body {"error", "code", "family", "required", "catalog_version",
 *  "app": {"name", "version"}}, where code is "nexus_permission_denied" (the
 *  peer lacks the family permission), "nexus_route_unregistered" (no route
 *  matches) or "nexus_peer_unattributed" (no listed peer accounts for the
 *  connection), and is reported to the ln_set_ingress_denied_callback
 *  callback. Ports without a catalog keep the raw bridge. Works before a
 *  join; an exposure already in force moves behind the front end at once.
 *  The string is copied.
 *  @return LN_OK; LN_ERR_NULL_ARG for a NULL argument; LN_ERR_REJECTED when
 *          the catalog is not valid JSON or breaks a rule above (the reason
 *          is logged); LN_ERR_CONNECT when the forward of a live exposure
 *          could not be installed. Thread-safe. */
ln_error_t ln_mesh_service_set_catalog(ln_client_t* client, uint16_t vport, const char* catalog_json);

/** The catalog registered for `vport`, as given, or "{}" when none. Caller
 *  must ln_free(*out_json). Returns LN_ERR_NULL_ARG for a NULL argument.
 *  Thread-safe. */
ln_error_t ln_mesh_service_catalog(ln_client_t* client, uint16_t vport, char** out_json);

/** Set a per-process secret sent in `X-Nexus-Bridge-Token` on every allowed
 *  request forwarded by the ingress front end of `vport` ("" clears it).
 *  Client-supplied `X-Nexus-*` headers are always stripped first, so the local
 *  service can authenticate the SDK bridge in constant time before trusting
 *  any `X-Nexus-*` header. Works before a join; never logged.
 *  @return LN_OK; LN_ERR_NULL_ARG for a NULL argument; LN_ERR_REJECTED for
 *          vport 0, tokens longer than 256 bytes, or tokens containing
 *          whitespace/control characters. Thread-safe. */
ln_error_t ln_mesh_service_set_bridge_token(ln_client_t* client, uint16_t vport, const char* token);

/** Called for every request an ingress front end refuses.
 *  event_json: {kind ("denied" | "unregistered" | "unattributed"), vport,
 *  peer_node_id, peer_key, peer_tunnel_ip, method, path, family, required
 *  ("svc:<family>" or ""), catalog_version, time (Unix seconds)}. peer_key
 *  is the peer's management key when the peer list carries it, otherwise
 *  its mesh public key; peer_node_id and peer_key are empty for
 *  "unattributed". The event never carries a request body.
 *  event_json is allocated for this call: the callback owns it and releases
 *  it with ln_free(), during the call or later from any thread. Runs on an
 *  SDK thread while the refused request waits, so it must return promptly.
 *  The function must return normally (no longjmp, no C++ exception) and must
 *  not call ln_set_ingress_denied_callback or ln_destroy for this client. */
typedef void (*ln_ingress_denied_fn)(char* event_json, void* user);

/** Set the ingress refusal callback and its user pointer (fn NULL clears it).
 *  When this returns, the previous callback is not running and is not called
 *  again, so its user data may be released. No callback runs after
 *  ln_destroy returns. Returns LN_ERR_NULL_ARG when client is NULL. */
ln_error_t ln_set_ingress_denied_callback(ln_client_t* client,
                                          ln_ingress_denied_fn fn,
                                          void* user);

/** Open (or reuse) a loopback bridge to a mesh peer's dst_ip:dst_port.
 *  On success *out_port is the bound 127.0.0.1 port to dial. */
ln_error_t ln_mesh_open_egress(ln_client_t* client, const char* dst_ip,
                               uint16_t dst_port, uint16_t* out_port);

/** Close the loopback bridge to a mesh peer's dst_ip:dst_port and abort its
 *  open connections (for example after the peer is removed or re-addressed). */
ln_error_t ln_mesh_close_egress(ln_client_t* client, const char* dst_ip, uint16_t dst_port);

/** 1 when this client's mesh dataplane is up, 0 otherwise (or for NULL). */
int ln_mesh_is_active(ln_client_t* client);

/* ------------------------------------------------------------------ */
/* Tier 1 servers (tree traffic)                                       */
/* ------------------------------------------------------------------ */

/** Pin the network's Genesis public key and the lowest epoch to accept.
 *
 *  Only Tier 1 servers hold the permission tree. The client sends every tree
 *  read and write, every session request (ln_auth_*, ln_join_network), and
 *  every private-API call only to a Tier 1 server it verified from this key:
 *  it walks the authority chain from the key and keeps a member of the
 *  verified epoch only after the member signs an endpoint proof over a fresh
 *  nonce. Until a key is pinned those calls are not sent and fail with
 *  LN_ERR_CONNECT and an "error" that names the missing key.
 *
 *  @param genesis_pubkey_b64  The server config's `genesis_pubkey`: base64 of
 *                             32 bytes. Not retained after the call.
 *  @param min_epoch           The lowest Tier 1 epoch to accept (0 for none),
 *                             for any chain under the key. Prefer 0 here and
 *                             ln_set_epoch_floor(), which names the chain.
 *  @return LN_OK, LN_ERR_NULL_ARG, or LN_ERR_REJECTED for a malformed key.
 *  Changing the key drops the verified membership and the floor. Thread-safe. */
ln_error_t ln_set_genesis_key(ln_client_t* client, const char* genesis_pubkey_b64,
                              uint64_t min_epoch);

/** The lowest Tier 1 epoch to accept, for one chain instance.
 *
 *  Store the "chain" and "epoch" of a verified membership (ln_tier1_refresh,
 *  ln_tier1_membership) and pass both here after a restart: the SDK then
 *  refuses an older list of that chain. Genesis signs one Epoch 1; a network
 *  founded again after losing its data is another chain with another
 *  "chain" value. When the servers serve another chain, ln_tier1_refresh
 *  fails with {"error":"the network was re-founded ...","refounded":true}
 *  and ln_tier1_membership reports "refounded":true until a refresh verifies
 *  the stored chain again. The floor is never applied to the other chain,
 *  and the other chain is never adopted on its own: the user leaves the
 *  network and joins it again. A floor stored without a chain (an earlier
 *  release) is better dropped than passed to ln_set_genesis_key.
 *
 *  @param chain      The 64 hex digits of the stored membership's "chain".
 *  @param min_epoch  The stored membership's "epoch".
 *  @return LN_OK, LN_ERR_NULL_ARG, or LN_ERR_REJECTED when `chain` is not 64
 *  hex digits. Changing the Genesis key clears the floor. Thread-safe. */
ln_error_t ln_set_epoch_floor(ln_client_t* client, const char* chain, uint64_t min_epoch);

/** Verify the Tier 1 membership now from the client's server pool.
 *
 *  On LN_OK, *out_json receives
 *  {"epoch":N,"chain":"<64 hex>","members":["<base64 node id>",...],
 *   "servers":[{"node_id":"<base64>","host":"<fqdn>","port":P},...],
 *   "refounded":false}.
 *  On failure it receives {"error":"...","refounded":bool} and the function
 *  returns LN_ERR_REJECTED (no pinned key, a chain that does not verify, a
 *  stale epoch, or a re-founded network) or LN_ERR_CONNECT (no server
 *  reachable). The caller must ln_free() *out_json in both cases. Blocks on
 *  network I/O. Thread-safe. */
ln_error_t ln_tier1_refresh(ln_client_t* client, char** out_json);

/** The last verified Tier 1 membership, in the ln_tier1_refresh shape, with
 *  no network I/O. "servers" is empty when nothing is verified; "refounded"
 *  is true after a refresh found the network founded again (see
 *  ln_set_epoch_floor). The caller must ln_free() *out_json. Thread-safe. */
ln_error_t ln_tier1_membership(ln_client_t* client, char** out_json);

/** Progress of the Tier 1 authority chain walk running now, for display while
 *  a join or sign-in waits on it. *out_json receives
 *  {"active":bool,"epoch":N,"target":N,"pages_done":N,"pages_total":N}:
 *  "epoch" is the epoch verified so far, "target" the epoch the walk aims for
 *  (0 when unknown), and "pages_total" an estimate (0 when unknown). Reads
 *  only; it never waits for the walk, so another thread may call it while
 *  ln_join_network or ln_tier1_refresh runs. The caller must ln_free()
 *  *out_json. Thread-safe. */
ln_error_t ln_tier1_progress(ln_client_t* client, char** out_json);

/** First-connect discovery of the network's Genesis key, for a client with no
 *  pinned key. It never replaces a pinned key; changing the key stays an
 *  explicit ln_set_genesis_key call.
 *
 *  The client asks each candidate server for GET /api/onboard/info over
 *  verified HTTPS: the servers in hosts_json first, then the configured
 *  server and the servers it lists in /api/servers. When those are fewer
 *  than 3 distinct hosts, it also asks the servers the region's SEIP records
 *  name (the region of ln_set_discovery_target, else a known server's SEIP
 *  FQDN); they are candidates only. At most 16 distinct hosts are asked.
 *  Every server that reports a key must report the same key, network id, and
 *  DNS domain; the network id must derive from the key; and at least 3
 *  distinct agreeing hosts must sit inside that DNS domain. Anything else
 *  fails closed and pins nothing. The "too few" error names each host asked
 *  and what it answered ("unreachable" with the transport's reason, "HTTP
 *  <status>", "no claim", "outside domain", or "agrees").
 *
 *  Trust limit: this is trust on first use. It rests on verified-HTTPS
 *  ownership of the network's DNS domain and on agreement of several servers,
 *  not on a signature. The application must store the returned key and pin it
 *  with ln_set_genesis_key on later runs.
 *
 *  @param hosts_json  NULL, or a JSON array of extra candidate servers, for
 *                     example servers found through DNS discovery:
 *                     [{"host":"<certificate fqdn>","port":9100},...]. "port"
 *                     is optional (default 9100). Not retained after the call.
 *  @param out_json    Receives, on LN_OK,
 *                     {"genesis_pubkey":"<base64>","network_id":"<hex>",
 *                      "dns_base_domain":"<domain>","hosts":["<fqdn>",...]}
 *                     and on failure {"error":"..."}. The caller must ln_free()
 *                     *out_json in both cases. It stays NULL only for
 *                     LN_ERR_NULL_ARG and LN_ERR_INTERNAL.
 *  @return LN_OK and the key is pinned; LN_ERR_REJECTED when a key is already
 *          pinned, hosts_json is malformed, a server sent a malformed key or a
 *          network id that does not derive from its key, or servers disagree;
 *          LN_ERR_CONNECT when fewer than 3 agreeing servers answered.
 *  Blocks on network I/O. Thread-safe. */
ln_error_t ln_discover_genesis_key(ln_client_t* client, const char* hosts_json,
                                   char** out_json);

/** Name the region the client resolves for more servers: the DNS records
 *  `<region>.seip.<domain>` that ln_discover_servers reads. ln_tier1_refresh
 *  (and every tree call that refreshes) resolves them when no known server
 *  answers, and ln_discover_genesis_key when it knows fewer than 3 distinct
 *  hosts. Without this call the client takes both from a known server's SEIP
 *  FQDN `<id>.<region>.seip.<domain>`; a client whose only known server has
 *  another name, or none, then runs no region lookup. The records supply
 *  candidates only; the endpoint proofs and the Genesis key agreement decide.
 *
 *  @param domain  Network DNS domain, e.g. "lemonade-nexus.io": a hostname.
 *                 Copied; not retained after the call.
 *  @param region  SEIP region label, e.g. "us-west": one hostname label.
 *                 Copied; not retained after the call.
 *  @return LN_OK; LN_ERR_NULL_ARG for a NULL argument; LN_ERR_REJECTED, and
 *          nothing stored, when `domain` is not a hostname or `region` is not
 *          one hostname label. Thread-safe. */
ln_error_t ln_set_discovery_target(ln_client_t* client, const char* domain, const char* region);

/** First-connect server discovery, the same steps as the client app's DNS
 *  discovery: resolve `<region>.seip.<domain>`, read each address's leaf
 *  certificate common name over TLS, and keep the names below `domain` (never
 *  the apex, never a wildcard). The handshake does not verify the certificate,
 *  so the names are candidates: create the client with ln_create_tls() on one
 *  of them, and let ln_discover_genesis_key() require agreement of several,
 *  before trusting anything they say.
 *  @param domain    Network DNS domain, e.g. "lemonade-nexus.io".
 *  @param region    SEIP region label, e.g. "us-west".
 *  @param port      HTTPS port to probe (9100 for the public API).
 *  @param out_json  Receives, on LN_OK,
 *                   {"servers":[{"host":"<fqdn>","port":9100,"address":"<ipv4>"},...]}
 *                   in resolution order with duplicate names removed, and on
 *                   failure {"error":"..."}. The caller must ln_free()
 *                   *out_json in both cases. It stays NULL only for
 *                   LN_ERR_NULL_ARG and LN_ERR_INTERNAL.
 *  @return LN_OK with at least one server; LN_ERR_REJECTED when domain or
 *          region is not a hostname label set; LN_ERR_CONNECT when the region
 *          name does not resolve or no address presented a usable name.
 *  Blocks on DNS and on one TLS handshake per address (at most 16, 5 s each).
 *  Thread-safe. */
ln_error_t ln_discover_servers(const char* domain, const char* region, uint16_t port,
                               char** out_json);

/* ------------------------------------------------------------------ */
/* Mesh port                                                           */
/* ------------------------------------------------------------------ */

/** Start the mesh port: a listener on 127.0.0.1:port that serves group devices
 *  by name. It never binds another address.
 *
 *  The listener serves plain HTTP until the group loopback certificate
 *  "*.<group-label>.lo.<base>" is available, then TLS. The certificate lives in
 *  the directory set with ln_mesh_port_set_cert_dir. On start, the port runs
 *  the ln_cert_renew_if_needed flow for LN_CERT_GROUP_LOOPBACK in that
 *  directory on a background thread. The SDK then renews the certificate in the
 *  background while the mesh is enabled, and the port reloads each renewed
 *  certificate in place for new connections. The port does not use a
 *  certificate that is not a group wildcard under ".lo.", that does not cover
 *  its own name, or whose key does not match. It then stays on plain HTTP, and
 *  ln_mesh_port_status reports the reason.
 *
 *  Routing uses the TLS server name and the Host header. They must name the
 *  same host, otherwise the answer is 421.
 *  - "<device>.<group>.lo.<base>" of another device is forwarded over mesh
 *    egress to that device's lemond on mesh port 13305. The device must be
 *    online and Tier 3 (otherwise 409), and this device must hold
 *    connect_private, connect_shared or admin on it (otherwise 403). The
 *    caller's own Authorization header is never forwarded to a peer. A request
 *    header "X-Lemonade-Peer-Authorization" is sent to the peer as
 *    Authorization. When that header is absent and the device is the selection
 *    target, the selection peer key is sent.
 *  - This device's own name, "127.0.0.1" and "localhost" are forwarded to the
 *    selection (see ln_mesh_port_set_selection).
 *  - An unknown device name answers 404. A name outside the group's local
 *    domain answers 421.
 *  Status codes, Content-Type and streamed bodies pass through unchanged. A
 *  request with an Origin header other than the requested origin answers 403.
 *
 *  Exactly one process owns the port. When another socket already owns
 *  127.0.0.1:port (for example lemond and the desktop app on the same machine),
 *  the call returns LN_ERR_PORT_IN_USE. It does not retry or take over the port.
 *
 *  @param client             The client. Its mesh session supplies the devices,
 *                            egress and certificates. Must not be NULL.
 *  @param port               Loopback port. 0 selects the default, 13306.
 *  @param local_service_url  The service that the "local" selection serves, for
 *                            example lemond's "http://127.0.0.1:13305", or NULL
 *                            for none. Only "http://127.0.0.1:<port>",
 *                            "http://localhost:<port>" and "http://[::1]:<port>"
 *                            are accepted. The string is copied.
 *  @return LN_OK when the port runs. When it already runs on the same port, only
 *          the local service URL changes. LN_ERR_NULL_ARG for a NULL client.
 *          LN_ERR_REJECTED for an invalid local service URL, or when the port
 *          already runs on a different port number. LN_ERR_PORT_IN_USE as
 *          described above. LN_ERR_INTERNAL when the listener cannot start.
 *  Thread-safe. ln_destroy stops the port. */
ln_error_t ln_mesh_port_start(ln_client_t* client, uint16_t port,
                              const char* local_service_url);

/** Set the directory of the mesh port's group loopback certificate, or NULL or
 *  "" for none. The directory holds fullchain.pem and privkey.pem (mode 0600),
 *  as written by ln_cert_renew_if_needed. Use a directory that only this user
 *  can read. Without a directory the port serves plain HTTP only. The setting
 *  stays across ln_mesh_port_stop and ln_mesh_port_start. When the port runs,
 *  a new directory is provisioned at once on the port's background thread. The
 *  string is copied. Returns LN_OK, or LN_ERR_NULL_ARG for a NULL client.
 *  Thread-safe. The mesh port receives renewal events in addition to the
 *  callback set with ln_set_cert_renewed_callback; that callback is unchanged. */
ln_error_t ln_mesh_port_set_cert_dir(ln_client_t* client, const char* cert_dir);

/** Stop the mesh port, abort its open requests, and clear the selection and its
 *  peer key. Blocks until the listener stops. Returns LN_OK, also when the port
 *  is not running, or LN_ERR_NULL_ARG for a NULL client. Thread-safe. */
ln_error_t ln_mesh_port_stop(ln_client_t* client);

/** Set the device that this device's own name and the loopback names serve.
 *
 *  @param client    The client. Must not be NULL.
 *  @param target    "local" (the local service given to ln_mesh_port_start),
 *                   "auto", a node ID, or NULL or "" to clear the selection.
 *                   This device's own node ID is the same as "local".
 *  @param peer_key  API key of the selected device's lemond, sent to it as
 *                   "Bearer <key>", or NULL for none. The key is kept only in
 *                   memory. Every call replaces it, so a new target clears it
 *                   unless the call passes a key again. The string is copied.
 *                   A key belongs to one device: "auto" with a non-empty key is
 *                   refused, because auto routing probes every device and
 *                   forwards to whichever serves the model.
 *
 *  "auto" routes each request by its model. A "<device>/<model>" name goes to
 *  that device with the prefix removed. Then a model of the local service stays
 *  local. Then an idle online Tier 3 device with the model loaded serves it
 *  (lowest mesh latency first). Then a device that lists the model serves it.
 *  A GET of /api/v1/models (also /api/v0/models, /v1/models, /v0/models) returns
 *  the local models plus "<device>/<model>" entries. A device that needs a key
 *  refuses the keyless probe and is never chosen.
 *
 *  Without a selection, or when the selected device is offline, requests answer
 *  409. The port never falls back to another device.
 *
 *  @return LN_OK. LN_ERR_NULL_ARG for a NULL client. LN_ERR_NOT_FOUND for an
 *          unknown device. LN_ERR_AUTH when this device may not connect to it.
 *          LN_ERR_REJECTED when the port is not running, "local" has no local
 *          service, the device is not Tier 3, or "auto" comes with a key. An
 *          offline Tier 3 device can be selected. Thread-safe. */
ln_error_t ln_mesh_port_set_selection(ln_client_t* client, const char* target,
                                      const char* peer_key);

/** Get the mesh port state as JSON:
 *  {running, port, scheme ("http" | "https"), local_domain, local_service,
 *   error, selection: {target (null | "local" | "auto" | node ID), peer_key_set},
 *   tls: {state ("off" | "waiting" | "activating" | "active" |
 *   "unsupported_certificate" | "error"), domain, expires_at, error},
 *   urls: [{node_id, device_name, url, self}],
 *   devices: [{node_id, device_name, is_online, path, app: {name, version},
 *              families: [...], catalog_status, models_count, loaded_count}],
 *   catalog: {...}}.
 *  "activating" means the first certificate is installed and the port switches
 *  to TLS as soon as the open plain HTTP requests finish; a running stream is
 *  never cut. `urls` lists this device and each online Tier 3 device that this
 *  device may connect to. Before TLS is active, only "http://127.0.0.1:<port>"
 *  is listed.
 *  `devices` lists the Tier 3 devices that can be selected, each with its mesh
 *  path ("lan", "direct", "relay", or "" without a working path; see
 *  ln_mesh_peers) and what its
 *  GET /.nexus/catalog last answered: the app name and version and the family
 *  names of its service catalog, and catalog_status (the HTTP status of that
 *  probe; 0 when the device has not answered yet, 404 when its SDK has no
 *  catalog). A device that reports no catalog shows empty strings.
 *  models_count and loaded_count are the models its last model probe listed
 *  (/v1/models) and reported loaded (/v1/health all_models_loaded);
 *  both are 0 before the first probe. The `auto` model listing marks each
 *  "<device>/<model>" entry with "loaded": true or false from the same
 *  probe. `catalog`
 *  is the catalog this client registered for mesh port 13305
 *  (ln_mesh_service_set_catalog), or {}. The peer key is never included.
 *  Caller must ln_free(*out_json). Returns LN_ERR_NULL_ARG for a NULL
 *  argument. Thread-safe. */
ln_error_t ln_mesh_port_status(ln_client_t* client, char** out_json);

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif

#endif /* LEMONADE_NEXUS_SDK_H */
