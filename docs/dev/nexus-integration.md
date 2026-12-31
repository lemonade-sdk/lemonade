# Nexus integration

This page is for maintainers of the Lemonade Nexus mesh support in this
repository. It names the parts, the listeners and ports, the rules a change must
keep, and the checks to run. User instructions are in the
[mesh guide](../guide/mesh.md). The Nexus servers, the client SDK's C ABI and
the mesh protocol are documented in the
[lemonade-nexus](https://github.com/lemonade-sdk/lemonade-nexus) repository
(`docs/Client-SDK.md` and `docs/SDK-Guide.md`); this page does not repeat them.

A device that runs `lemond` is a Lemonade server. A device without it, such as a
phone, is a client. `lemond` calls `ln_set_inference_node` before it joins, and
the federation records the answer as `is_inference` on the device node.

- [Components](#components)
- [Listeners and ports](#listeners-and-ports)
- [Identity](#identity)
- [Configuration](#configuration)
- [Route policy](#route-policy)
- [Peer relay](#peer-relay)
- [Mesh port](#mesh-port)
- [Control API](#control-api)
- [Status, events and errors](#status-events-and-errors)
- [Invariants](#invariants)
- [Build and update the SDK](#build-and-update-the-sdk)
- [Tests](#tests)

## Components

| Part | Where | Role |
| --- | --- | --- |
| Client SDK | `src/LemonadeNexusSDK/` | The files of one Nexus commit. `UPSTREAM.json` records `commit`, `version`, the vendored `paths`, `exclude` and the `patches` series. The SDK owns identity, sessions, Tier 1 verification, the BoringTun dataplane, the mesh port and route-policy enforcement. |
| SDK build | `cmake/NexusSDK.cmake`, `cmake/nexus/`, `cmake/NexusRustToolchain.cmake` | `ExternalProject` `nexus-sdk-build` builds `lemonade_nexus_sdk`. `lemonade-server-core` links the imported target `lemonade-nexus-sdk`. `nexus-sdk-runtime` copies the library next to `lemond`, `LemonadeServer` and `lemonade-tray`. |
| `lemond` | `src/cpp/server/nexus_manager.cpp`, `src/cpp/include/lemon/nexus_manager.h` | `NexusManager` owns the SDK client, the supervisor thread, the extra listeners and the `/v1/nexus/` routes. The `nexus_access` namespace holds the pure rules (listener access, catalog, role presets, identity source, relay targets). `src/cpp/server/server.cpp` wires it to the route registry and `RequestMiddleware`. |
| Route families | `RouteRegistry::add(route, RouteFamily::Inference)`, `RouteSpec::family` | Every API route names a family with the `RouteFamily` enum in `src/cpp/include/lemon/server/route_family.h`, so a route cannot be registered without one. Startup fails on two families that claim one method and URL. |
| GUI | `src/app/src/features/nexus/`, `src/app/src/components/Nexus*.tsx` | **Settings > Accounts** (section id `nexus`; the old `devices-and-mesh` route resolves to it): account menu, **Enable Mesh** dialog, mesh panel, tree, route permissions. The chat composer lists the mesh's Lemonade servers as hosts. |
| CLI | `src/cpp/cli/main.cpp` (`resolve_host`), `src/cpp/cli/mesh_device.cpp` | A `--host` that names a mesh device resolves it from the local server's `GET /v1/nexus/status` and targets its mesh port URL for every command; `lemonade scan` prints the **Nexus hosts** section from the same status. |
| Tray | `src/cpp/tray/tray_ui.cpp` (`LEMONADE_TRAY_NEXUS_CARRIER`), `src/cpp/include/lemon/nexus_user_key.h` | On macOS and Linux the tray delivers the signed-in user's identity to a `lemond` in `handoff` mode. |

## Listeners and ports

| Listener | Address | Who may call | What it serves |
| --- | --- | --- | --- |
| Public | `lemond`'s port, `13305` by default | A loopback client or a client with an RFC 1918 address (also as an IPv4-mapped IPv6 address) gets every Nexus route with no API key. Any other client gets 403 on Nexus routes, with or without an API key. API routes keep their own API-key rules. | Nexus routes, the API and the web UI. `status.controller_url` names this same port for a local client, because it is the one port an SSH tunnel, a VM or a container forwards. |
| Management | `127.0.0.1`, ephemeral port | Loopback only. The SDK session and the tray use it. | Nexus routes and the API routes without `/internal/*`, behind `RequestMiddleware::install`. |
| Mesh ingress | `127.0.0.1`, ephemeral port, exposed as virtual TCP port `13305` (`kMeshServicePort`) | A mesh peer the SDK attributed and allowed. Only `nexus_access::remote_operation` routes run; identity, lifecycle and relay operations answer 403. | Nexus management routes, the API routes without `/internal/*` and the web UI. Read timeout 30 s, write timeout 300 s. No WebSocket routes. |
| Mesh port | `127.0.0.1:13306` (`ln_mesh_port_*`) | Local programs. | The SDK's TLS listener that names each reachable device `https://<device>.<group>.lo.<base>:13306` and forwards to that device's virtual port `13305`. |
| Dataplane | One UDP socket. The OS picks the port unless `mesh_udp_port` is set. | Mesh peers. | The BoringTun dataplane (`ln_mesh_enable`, or `ln_mesh_enable_config` with `listen_port`). The SDK maps the port on the router with PCP or NAT-PMP when it can. |

The SDK sets `X-Nexus-Peer-Node`, `X-Nexus-Peer-Key`, `X-Nexus-Peer-Permissions`,
`X-Nexus-Family` and `X-Nexus-Catalog-Version` on an allowed mesh request.
`RequestMiddleware` trusts them on the mesh ingress listener only
(`install(server, mesh_ingress=true)`) and strips them on the other listeners
before any route reads them. `nexus_access::request_peer()` returns the
attributed peer for the current request.

Forwarded headers never change the client address. A reverse proxy or NAT that
presents remote clients with a loopback or private address makes them local
operators, so keep such a proxy off the public port or limit its routes.

## Identity

One machine runs one `lemond` with one active device identity, an Ed25519 key.
`nexus_access::identity_source(ProcessRole)` decides where it lives from the
process role alone; no option or environment variable selects a weaker path.
`status` reports the choice as `identity_source`.

| Process | `identity_source` | Where the key is |
| --- | --- | --- |
| Linux system unit (`STATE_DIRECTORY` set), or any `lemond` running as root on Linux | `system` | `nexus/identity.json` under the data directory, generated on first use. |
| Windows `LemonadeServer.exe`; Linux `lemond` under the per-user unit or from a terminal; macOS `lemond` started by a user | `user` | The SDK's per-user store (`ln_identity_user_load`, `ln_identity_user_create`), wrapped by the OS keystore: the login keychain on macOS, DPAPI on Windows, the Secret Service on Linux. `lemond` writes no identity file. A locked or unusable store leaves `needs_user_key: true` with the reason in `error`; `lemond` retries with backoff and has no plaintext fallback. |
| macOS `lemond` as the root LaunchDaemon | `handoff` | Nowhere in `lemond`. The tray loads or creates the user's identity from the SDK store and hands it over. `lemond` keeps it in memory only. |

The hand-off is the SDK's single-use sealed transfer. When
`nexus_user_key::wants_device_key(status)` is true, the tray calls
`GET key/handoff` on `controller_url` (`ln_identity_handoff_begin`), seals the
identity to that request (`ln_identity_handoff_seal`) and sends
`POST key/unlock {identity_envelope}`. `lemond` opens it with
`ln_identity_handoff_open`, which consumes the request whatever the result:
409 with no outstanding request, 400 for a malformed envelope, 403 when it does
not open, was used or expired (`nexus_access::handoff_failure`). The envelope is
never logged. Until a key arrives, every route that needs the federation
answers 409.

A device unlocks with a passkey or with its device key, never both
(`UnlockMethod`; `status.unlock`). `POST key/unlock` is refused once a passkey
is registered unless `replace_passkey` is true, which retires the passkey. A
key-unlocked device unlocks again by itself after a restart or a supervisor
pause; a passkey device stays locked until the user verifies.

`account.json` belongs to the key in use (`public_key`). When another OS user's
key arrives, `lemond` locks the current session, archives the file as
`account-<tag>.json` and continues with that key's account
(`nexus_access::account_for_key` carries only network and machine facts to a
fresh one).

## Configuration

Account metadata and the enabled preference live in `nexus/` under the server
configuration directory, with owner-only Unix permissions. Until the user names
the device, `status` reports the machine's host name as `device_name`; it always
reports it as `hostname`.

| Variable | Default | Purpose |
| --- | --- | --- |
| `LEMONADE_NEXUS_DOMAIN` | `lemonade-nexus.io` | Network DNS domain for discovery |
| `LEMONADE_NEXUS_REGION` | `us-west` | SEIP region label for discovery |
| `LEMONADE_NEXUS_SERVER` | discovered | Bootstrap HTTPS host; skips discovery. Use an advertised server FQDN: the servers' certificates name their own hosts, not the network apex |
| `LEMONADE_NEXUS_PORT` | `9100` | Bootstrap HTTPS port |
| `LEMONADE_NEXUS_RP_ID` | from `/api/health` | WebAuthn RP ID; the network's own value unless overridden |
| `LEMONADE_NEXUS_GENESIS_PUBKEY` | discovered | Federation Genesis public key (base64); overrides first-connect discovery |

Without a configured host, `lemond` resolves `<region>.seip.<domain>`, reads each
server's certificate name and remembers the first name below the domain in
`account.json` (`server`). It also names the domain and region to the SDK
(`ln_set_discovery_target`).

The SDK talks only to Tier 1 servers it verifies from the network's Genesis
public key. On first connect without a key, `lemond` calls
`ln_discover_genesis_key`; the SDK accepts a key only when at least three hosts
in the network domain agree over verified HTTPS (`kGenesisDiscoveryMinHosts`).
This is trust on first use: `lemond` pins the key in `account.json` and
discovery never replaces it. It also stores `tier1_epoch` and `tier1_chain`
and passes them to the SDK at every start (`ln_set_epoch_floor`), so a restart
refuses an older membership list. Disagreement answers 502 without `retryable`;
an unreachable network answers a retryable 503 with `genesis_key_set: false`.
While the SDK verifies the key history, `status` includes `key_check` (`page`,
`pages`, `epoch`, `target_epoch`) from `ln_tier1_progress`.

SDK log lines go to the server log with the tag `Nexus SDK` through
`ln_set_log_callback`. The SDK logs at debug level only when `LN_DEBUG` is set
in its environment.

## Route policy

The Nexus SDK decides which mesh peer may call which `lemond` route family at
the receiving device. `lemond` only describes its routes: it builds a catalog
from the route registry (`nexus_access::service_catalog`), registers it with
`ln_mesh_service_set_catalog` for virtual port `13305` on every join before it
exposes the port, and logs the refusals the SDK reports through
`ln_set_ingress_denied_callback`. A missing or refused catalog fails the join
with 502 and `status.catalog_error` names the reason, so the SDK never bridges
the port without the policy. A refused request never reaches `lemond`; the SDK
answers 403 itself. `lemond` makes no authorization decision from the peer
headers.

`nexus_access::kFamilies` lists the families and `nexus_access::name()` gives each its catalog name:

| Family | Routes |
| --- | --- |
| `inference` | Chat, completions, responses, embeddings, audio, image, video, 3D, classify, rerank and tokenize routes; the Anthropic and Ollama compatibility routes; model list and detail reads; health, stats and system-info reads |
| `mcp` | `/mcp` |
| `models_manage` | pull, delete, load, unload, register, options writes, downloads, and the Ollama model-management routes |
| `backends` | install, uninstall, cloud auth |
| `jobs` | the job engine routes |
| `internal` | every `/internal/*` route; the mesh ingress listener does not mount them |
| `system` | docs, metrics |
| `management` | routing/validate, slot actions and every `/v1/nexus/` route; Nexus operations also require Admin |

`src/cpp/server/routes/` assigns the family where it registers each route. The
catalog version packs `lemond`'s `YEAR.WEEK.N` version times 100 plus
`nexus_access::kCatalogRevision`; bump the revision (below 100) when a route's
family changes within one `lemond` version. `status` reports `catalog_version`
and `route_policy` (`enforced` or `unavailable`).

A refusal becomes one log line, `WARNING` for `denied` and `INFO` otherwise. It
never carries a body, key or address; the callback runs on an SDK thread, copies
what it logs, releases the event with `ln_free` and makes no other SDK call.

```
Nexus route policy: denied POST /v1/chat/completions from <peer_node_id> (family inference, needs svc:inference, catalog 202604600300)
```

Tree permissions carry an opaque `svc:<family>` namespace
(`[a-z0-9][a-z0-9_.-]{0,62}` after `svc:`). A group entry's `svc:` names apply
to every device in the group; `admin` implies all. A mesh request needs
`connect_private` and the matching `svc:<family>`, or `admin`.
`members/{id}/role` and an invite's `role` expand a preset
(`nexus_access::role_permissions`; `parse_role` still accepts the former names
`admin` and `member`):

| Role | Group entry |
| --- | --- |
| `administrator` | `read`, `connect_private`, `admin`, `svc:` for every family |
| `moderator` | `read`, `write`, `add_child`, `connect_private`, `svc:inference`, `svc:mcp`, `svc:models_manage`, `svc:jobs` |
| `user` | `read`, `connect_private`, `svc:inference` |

An invite takes `role` or `permissions`, not both, and cannot grant `admin`.
Without either, `lemond` grants the `user` preset reduced to what the inviter
holds (`nexus_access::default_invite_permissions`), because the federation
requires the inviter to hold what it grants. `lemond` refuses `admin` and
unknown names with 400, and maps federation refusals to 403 (not an admin, own
entry, device outside the group), 400 (unknown permission) and 404 (missing
node).

A mesh peer uses this server's models and does not change how the operator
loaded them: `POST /v1/load` from a peer (`nexus_access::request_from_mesh_peer`)
keeps a loaded model as it is, ignores `save_options` and never changes the pin
(`nexus_access::load_pin_request`).

## Peer relay

`lemond` relays `/v1/nexus/peers/{node_id}/<path>` to `<path>` on that device's
virtual port `13305`, so a local client reaches a peer's API unchanged.

- Local operators only. The mesh ingress listener refuses the relay, so a peer
  cannot relay through this device under its identity.
- `GET` and `POST` only; a multipart body is rebuilt for the peer. The relay
  never forwards the caller's `Authorization`. `X-Lemonade-Peer-Authorization:
  Bearer <key>` is sent to the peer as its `Authorization`.
- The target must be another member that is a Lemonade server, online, with a
  mesh address, and one this device may connect to. Otherwise the relay answers
  400 (this device), 404 (not in the group) or 409 (`nexus_access::relay_target`
  names the reason).
- A `GET` waits 30 s, a `POST` 3600 s, and a streamed `POST` (`"stream": true`
  in the JSON body) may stay silent for 300 s between chunks. A request whose
  connection was refused, reset or closed before any answer is repeated after
  1 s, 2 s and 3 s (`kRelayRetryDelaysMs`), the last time over a fresh mesh
  bridge; a timeout or an HTTP answer is final.
- A timeout answers 504 and any other transport failure 502, both as
  `{"error", "detail"}`, and `lemond` logs one warning. A peer's non-2xx
  status before the first body byte is relayed as-is. A stream that breaks
  later ends with one `event: error` SSE event (`status_code` 502) and no
  `[DONE]`.

## Mesh port

The SDK serves the mesh port on `127.0.0.1:13306` (`ln_mesh_port_start`, with
the management listener as this device's own service). `lemond` starts it once
the mesh is up and stops it when the mesh locks or turns off. Routing by device
name, the group certificate `*.<group>.lo.<base>` and the auto router are the
SDK's. When another program owns the port, `lemond` keeps running and `status`
reports it in `mesh_port.error`.

`GET`/`POST /v1/nexus/selection` with
`{"target": "local" | "auto" | "<node_id>" | null, "peer_key"?}` wraps
`ln_mesh_port_set_selection`. `"auto"` with a `peer_key` answers 400; a missing
device 404, a device this one may not connect to 403, and a stopped port 409.

A CLI `--host` without a dot or colon (and not `localhost`) is first matched as
a device by name, node id or URL label in `status.mesh_port.urls`
(`lemon_cli::resolve_mesh_device`, `lemon_cli::resolve_host_target`). A match
replaces host, port and scheme with that URL for the whole command; a shared
name or an unreachable member stops the command with the reachable devices;
anything else leaves the value as a plain hostname.

## Control API

Routes live under `/v1/nexus/` only; there is no alias under `/api/v1`.
`nexus_access::nexus_routes()` is the table and `Operation` names each route.
Routes marked local answer 403 on the mesh ingress listener.

| Routes | Purpose |
| --- | --- |
| `GET status`, `GET join/status`, `GET events` | Device and network state; `events` is the SSE stream (local). See [Status, events and errors](#status-events-and-errors) |
| `POST enable`, `disable`, `lock`, `device`, `forget` | Local lifecycle. `device` takes `{device_name?, mesh_udp_port?}` (0 means any port). `forget` drops the local account of a network that was founded again and answers 409 otherwise |
| `GET passkey/challenge`, `POST passkey/register`, `passkey/unlock`, `key/unlock`, `GET key/handoff` | Passkey enrollment and verification, device-key unlock (`{defer_join?, identity_envelope?, replace_passkey?}`) and the identity hand-off (local) |
| `POST invites`, `invites/cancel`, `tree/{id}/invites`, `device/check` | Invite into this account's group or group `{id}` with `{role? \| permissions?, ttl_sec?, device_name?}`; the reply carries `link_token`, `target_node_id`, `permissions` and `expires_at`. `device/check` is an advisory DNS-label check `{name, code?}` |
| `POST join`, `invites/accept`, `GET memberships`, `POST memberships/{id}/leave` | Join as a new device with `{code}`; join another network as an account that already joined; list and leave memberships (local) |
| `GET account`, `POST account/avatar`, `account/delete` | Verified account, member and device IDs with the role and image state; image replacement; irreversible deletion with `{account_id, member_id, device_node_id, confirm: "delete"}` (local) |
| `GET devices`, `members`, `route-permissions` | Group devices with `is_inference`, admin flag, permissions, presence and `connection_type`; the read-only role presets with their mesh routes |
| `GET tree`, `tree/{id}/children`; `POST tree/{id}/groups`, `rename`, `move`, `permissions` | Group administration. Names are non-blank and at most 128 UTF-8 bytes. A move keeps the node's ID, address and own assignments and grants nothing in the new group |
| `POST members/{id}/role`, `members/{id}/permissions`; `GET`/`POST devices/{id}/access`; `POST devices/{id}/remove` | Member role or permission list; a device's See (`read`) and Connect (`connect_private`) access per member; removal (needs `delete_node`) |
| `POST egress`, `GET`/`POST selection`, `peers/{id}/<path>` | Loopback endpoint for a member, the mesh port target, and the [peer relay](#peer-relay) (local) |

Member and access routes send one change at a time through
`ln_add_group_member`, which replaces the member's entry on that node. `lemond`
rejects a change to its own role or entry before it calls the federation. The
federation returns a node's full assignment list only to a caller with
`edit_node`; the GUI withholds assignment editing when the list is not visible.

## Status, events and errors

The GUI (`NexusStatus` in `src/app/src/features/nexus/nexus.ts`) and the CLI
depend on these `status` fields:

- `available`, `enabled`, `registered`, `locked`, `mesh_up`, `status`
  (`disabled`, `locked`, `ready`, `joining`, `running`, `degraded`), `error`,
  `error_retryable`.
- `node_id`, `group_node_id`, `tunnel_ip`, `device_name`, `hostname`,
  `peer_count`, `members`, `event_sequence`, `active_invite`,
  `controller_url` (omitted on the mesh ingress listener), `remote_management`.
- `identity_source`, `unlock`, `needs_user_key`, `has_network`,
  `needs_rejoin`, `revoked_public_key`, `public_key`, `identity_store` (`user`
  mode only), `join_membership` (`status` `member`, `pending` or `refused`).
- `mesh_port` (`running`, `urls`, `local_domain`, `tls`, `error`, selection),
  `mesh_udp_port`, `dataplane_port`, `mapped_endpoint`, `mapping_protocol`
  (`pcp`, `natpmp` or empty), `tunnel_mtu`.
- `catalog_version`, `route_policy`, `catalog_error`, `genesis_key_set`,
  `key_check`.

`GET events` is an SSE stream of `nexus.lock_changed`, `nexus.mesh_changed`,
`nexus.member_joined` and `nexus.member_left`. Each event carries `id:` with its
sequence; `after=<sequence>` resumes and `once=1` returns a snapshot. The GUI
polls `status` every 5 s as a fallback and refreshes the account every 15 s.

Errors are `{"error": "<text>"}`. When the federation cannot be reached, every
route answers 503 with `"retryable": true`; the device stays unlocked and joined,
and `status` reports `degraded` with `error_retryable: true` until the next
successful refresh. A refused session answers 403; the SDK reports a federation
401 and 403 alike. A client should end its signed-in session on 401 or 403
only, never on 503. A disabled device answers 409 `Enable mesh first`; a locked
one answers 423 `Unlock your network first`. When the network revoked this
device's key, `status.revoked_public_key` names it; a network that was founded
again sets `needs_rejoin` and enables `forget`.

When the Tier 1 server that issued the session leaves Tier 1, the SDK moves the
session by itself; when it cannot, `lemond` joins again through a current
server without a passkey prompt. Transient failures reconnect with backoff
from 5 s to 60 s.

## Invariants

- Identity is not authority. A valid key, API key, tunnel or local
  configuration grants no permission. The SDK authorizes mesh requests from the
  peer's `svc:` permissions; Nexus administration requires Admin, and group
  operations check the caller's current assignments on the affected group.
- Only the mesh ingress listener trusts `X-Nexus-*` headers. The public and
  management listeners strip them.
- `/internal/*` is never mounted on the mesh ingress or management listener.
- The route catalog is registered before virtual port `13305` is exposed. A
  join without a policy fails.
- Identity, lifecycle, account and relay operations run for local operators
  only. No remote pairing flow exists.
- The identity source follows the process role; no option weakens it. There is
  no plaintext fallback for the user store, and `disable` never touches it.
- A device unlocks with a passkey or its device key, never both.
- The Genesis key is pinned after first discovery, and the Tier 1 epoch floor
  is passed to the SDK at every start.
- Peers cannot relay through this device, and the relay never forwards the
  caller's own credentials.
- Browser origin checks apply on every listener. Public inference, MCP and
  internal endpoints keep their API-key rules.

## Build and update the SDK

Builds carry the Nexus client SDK by default (`-DLEMONADE_ENABLE_NEXUS=ON`).
Distribution packagers that cannot yet ship the Rust transport crates can pass
`-DLEMONADE_ENABLE_NEXUS=OFF` (or Debian build profile
`DEB_BUILD_PROFILES=pkg.lemonade.nonexus`) to build without Cargo, libsodium,
or spdlog; in that mode `lemond` reports `available: false` on
`/v1/nexus/status` and does not open any Nexus listeners.
When Nexus is enabled, CMake needs Cargo 1.85 or newer, found in `PATH` or in `/usr/lib/rust-1.*/bin`
(`cmake/NexusRustToolchain.cmake`); set `LEMONADE_CARGO_EXECUTABLE` to choose
one. Ubuntu 24.04's `cargo` is 1.75; its `cargo-1.85` package builds the crates.
The SDK is C++20 (Lemonade's core is C++17). Linux can use system OpenSSL,
libsodium, nlohmann_json, spdlog and cpp-httplib, with pinned sources as the
fallback; Windows and macOS bundle them. Linux desktop builds also need
`libudev-dev`. `LEMONADE_NEXUS_CMAKE_ARGS` passes extra arguments to the SDK
configure step. Offline builds either set `LEMONADE_NEXUS_CARGO_VENDOR_DIR` to a `cargo vendor`
directory or configure `CARGO_HOME` and `CARGO_NET_OFFLINE=true`. The Debian
package uses `dh-cargo` (`/usr/share/cargo/bin/cargo prepare-debian`) with
`debian/rust-vendor` (populated by `debian/vendor-rust-crates` for Launchpad
PPA and CI builds while `boringtun` and `smoltcp` are not yet packaged in
Debian/Ubuntu) or `--link-from-system` and `dh-cargo-built-using` when system
`librust-*-dev` packages are installed; `debian/rust-vendor` is never
committed.

`src/LemonadeNexusSDK/UPSTREAM.json` pins one Nexus commit. Lemonade-only
changes are `git format-patch` files in `src/LemonadeNexusSDK/patches/`,
applied in order. No other change to the vendored tree is allowed; send fixes
to Nexus so the series stays short.

1. Run `python tools/update_nexus_sdk.py <commit-or-tag>`. Add
   `--source <path>` to use a local Nexus clone. The script fetches the commit,
   copies the profile paths, applies the patches (and stops on a conflict),
   installs the result, rewrites `UPSTREAM.json` and checks that `LICENSE`
   lists every vendored crate.
2. If a patch no longer applies, rebase it onto the new commit, regenerate it
   with `git format-patch`, and run the script again. Drop a patch once Nexus
   carries the change.
3. Build `lemond` and `test_nexus_manager`, and check that every `ln_*` symbol
   `lemond` imports is still exported.

CI runs `python tools/update_nexus_sdk.py --check` in the Docs And Style
workflow. It rebuilds the pin plus the patches in a temporary directory and
fails if the result differs from the committed tree.

## Tests

- `NexusManagerTest` (`test/cpp/test_nexus_manager.cpp`, CTest label `cpp-ci`)
  covers listener access rules, peer headers, the service catalog, role
  presets, relay streaming, status fields, mesh ingress routes, listener
  isolation, identity rules, the hand-off, the user store failing closed and
  SDK failure mapping. Run `ctest --test-dir build -R NexusManagerTest`.
- `npm run test:nexus-client` in `src/app` covers controller discovery,
  API-key isolation, remote management, relay credentials and failed-switch
  rollback; `npm run test:runtime` includes it with
  `tests/nexus-account.runtime.cjs` and `tests/nexus-tree.runtime.cjs`.
- `src/app/tests/nexus-*.spec.ts` are the Playwright scenarios for the account
  dialog, invites, membership, permissions, device pills, the chat host picker,
  port mapping and the tree, with mocked passkeys and API responses.

None of these reach a federation. Real pairing needs a deployed federation with
matching RP configuration, a passkey or security key, and two machines.
