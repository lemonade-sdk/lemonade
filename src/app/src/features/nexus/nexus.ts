import { useEffect, useSyncExternalStore } from 'react';
import {
  JSON_CONTENT_TYPE, NEXUS_API_PREFIX, NEXUS_PASSKEY_COMMANDS, NEXUS_PASSKEY_STATUS_EVENT, NEXUS_PEER_AUTHORIZATION_HEADER,
  NEXUS_PERMISSION_DENIED_CODE, NEXUS_ROUTES, type HttpMethod,
} from './protocol';

export const isOneOf = <T extends string>(values: readonly T[]) => (value: unknown): value is T => (values as readonly unknown[]).includes(value);
/** Keeps the literal tuple type of `values` while requiring each value to belong to `Base`. */
export const subsetOf = <Base>() => <T extends readonly Base[]>(values: T): T => values;
export const NEXUS_PERMISSIONS = ['read', 'write', 'add_child', 'edit_node', 'delete_node', 'expand_subnet', 'connect_private', 'connect_shared',
  'relay_forward', 'routing_coordinate', 'stun_respond', 'relay_register', 'allocate_ip', 'admin'] as const;
export type NexusPermission = typeof NEXUS_PERMISSIONS[number];
export const isNexusPermission = isOneOf(NEXUS_PERMISSIONS);
export const NEXUS_ROUTE_FAMILIES = ['inference', 'mcp', 'models_manage', 'backends', 'jobs', 'internal', 'system', 'management'] as const;
export type NexusRouteFamily = typeof NEXUS_ROUTE_FAMILIES[number];
export const isNexusRouteFamily = isOneOf(NEXUS_ROUTE_FAMILIES);
const SERVICE_GRANT_PREFIX = 'svc:';
export type NexusServicePermission = `${typeof SERVICE_GRANT_PREFIX}${NexusRouteFamily}`;
export const nexusServicePermission = (family: NexusRouteFamily): NexusServicePermission => `${SERVICE_GRANT_PREFIX}${family}`;
// lemond's route registry accepts any family name of this shape (valid_route_family), and
// the shared tree carries `svc:` grants for families a newer lemond added after this app
// shipped, so a grant received from the server is open beyond NEXUS_ROUTE_FAMILIES.
export const NEXUS_ROUTE_FAMILY_NAME = /^[a-z0-9][a-z0-9_.-]{0,62}$/;
export type NexusGrant = NexusPermission | `${typeof SERVICE_GRANT_PREFIX}${string}`;
export const isNexusGrant = (value: unknown): value is NexusGrant =>
  typeof value === 'string' && (isNexusPermission(value)
    || (value.startsWith(SERVICE_GRANT_PREFIX) && NEXUS_ROUTE_FAMILY_NAME.test(value.slice(SERVICE_GRANT_PREFIX.length))));
export const isNexusGrantList = (value: unknown): value is NexusGrant[] => Array.isArray(value) && value.every(isNexusGrant);
export const NEXUS_GROUP_ROLES = ['home', 'member'] as const;
export type NexusGroupRole = typeof NEXUS_GROUP_ROLES[number];
export const isNexusGroupRole = isOneOf(NEXUS_GROUP_ROLES);
export const NEXUS_MEMBERSHIP_STATES = ['member', 'pending', 'refused'] as const;
export type NexusMembershipState = typeof NEXUS_MEMBERSHIP_STATES[number];
export const isNexusMembershipState = isOneOf(NEXUS_MEMBERSHIP_STATES);
export const NEXUS_MEMBER_ROLES = ['administrator', 'moderator', 'user'] as const;
export type NexusMemberRole = typeof NEXUS_MEMBER_ROLES[number];
export const isNexusMemberRole = isOneOf(NEXUS_MEMBER_ROLES);
// The roles an invitation can grant: an administrator is appointed on the group, not invited.
export const NEXUS_INVITE_ROLES = subsetOf<NexusMemberRole>()(['user', 'moderator'] as const);
export type NexusInviteRole = typeof NEXUS_INVITE_ROLES[number];
export const isNexusInviteRole = isOneOf(NEXUS_INVITE_ROLES);
export const NEXUS_CONNECTION_TYPES = ['local', 'p2p', 'relay', 'unknown'] as const;
export type NexusConnectionType = typeof NEXUS_CONNECTION_TYPES[number];
export const NEXUS_IDENTITY_SOURCES = ['system', 'user', 'handoff'] as const;
export type NexusIdentitySource = typeof NEXUS_IDENTITY_SOURCES[number];
export const NEXUS_UNLOCK_METHODS = ['passkey', 'device_key'] as const;
export type NexusUnlockMethod = typeof NEXUS_UNLOCK_METHODS[number];
export const NEXUS_MAPPING_PROTOCOLS = ['pcp', 'natpmp'] as const;
export type NexusMappingProtocol = typeof NEXUS_MAPPING_PROTOCOLS[number] | '';
export const NEXUS_MAPPING_PROTOCOL_LABELS: Record<Exclude<NexusMappingProtocol, ''>, string> = { pcp: 'PCP', natpmp: 'NAT-PMP' };
export const NEXUS_MANAGEMENT_MODES = ['local', 'remote'] as const;
export type NexusManagementMode = typeof NEXUS_MANAGEMENT_MODES[number];
// lemond reports `status` from nexus_access::SessionStatus; these are the values during
// which the mesh is coming up.
const NEXUS_STARTING_STATE = 'starting';
const NEXUS_CONNECTING_STATES: readonly string[] = [NEXUS_STARTING_STATE, 'joining'];

export interface NexusDevice {
  node_id: string;
  device_name: string;
  tunnel_ip: string;
  management_pubkey: string;
  permissions: NexusGrant[];
  permissions_known?: boolean;
  is_admin?: boolean;
  is_owner?: boolean;
  is_inference?: boolean;
  access_known?: boolean;
  can_remove: boolean;
  is_online?: boolean;
  connection_type?: NexusConnectionType;
  latency_ms?: number;
  member?: boolean;
  group_role?: NexusGroupRole;
  group_id?: string;
  can_connect?: boolean;
}
export interface NexusJoinMembership { status: NexusMembershipState; group_id?: string; error?: string }
export interface NexusMembership {
  node_id: string;
  hostname: string;
  parent_id?: string;
  role: NexusGroupRole;
  permissions: NexusGrant[];
}
export interface NexusAccessEntry {
  node_id: string;
  device_name: string;
  is_admin: boolean;
  see: boolean;
  connect: boolean;
  editable: boolean;
}
export interface NexusDeviceAccess {
  node_id: string;
  device_name: string;
  access_known: boolean;
  can_manage: boolean;
  members: NexusAccessEntry[];
}
export const NEXUS_GROUP_PERMISSIONS: readonly { name: NexusPermission; label: string }[] = [
  { name: 'read', label: 'See the group' },
  { name: 'write', label: 'Write' },
  { name: 'add_child', label: 'Invite devices' },
  { name: 'edit_node', label: 'Edit the group' },
  { name: 'delete_node', label: 'Delete the group' },
  { name: 'connect_private', label: 'Connect privately' },
  { name: 'connect_shared', label: 'Connect to shared services' },
  { name: 'allocate_ip', label: 'Allocate addresses' },
  { name: 'expand_subnet', label: 'Expand the subnet' },
  { name: 'relay_forward', label: 'Forward relay traffic' },
  { name: 'relay_register', label: 'Register relays' },
  { name: 'stun_respond', label: 'Answer STUN requests' },
  { name: 'routing_coordinate', label: 'Coordinate routing' },
];
export const NEXUS_SERVICE_PERMISSIONS: readonly { name: NexusServicePermission; label: string }[] = [
  { name: 'svc:inference', label: 'Run inference' },
  { name: 'svc:mcp', label: 'Use MCP tools' },
  { name: 'svc:models_manage', label: 'Manage models' },
  { name: 'svc:backends', label: 'Manage backends' },
  { name: 'svc:jobs', label: 'Manage jobs' },
  { name: 'svc:system', label: 'Access system information' },
  { name: 'svc:management', label: 'Manage Nexus' },
  { name: 'svc:internal', label: 'Access internal endpoints' },
];
export const NEXUS_LOCAL_HOST = 'local';
export const NEXUS_NAME_MAX_BYTES = 128;
export const nexusNameTooLong = (name: string) => new TextEncoder().encode(name.trim()).length > NEXUS_NAME_MAX_BYTES;
export const NEXUS_INVITE_CODE = /^[0-9]{8}$/;
export const NEXUS_INVITE_TOKEN = /^lnk_[0-9a-f]{64}$/;
export const NEXUS_INVITE_TOKEN_LENGTH = 68;
export const NEXUS_INVITE_TTL_SEC = 600;
// Shown where a value is missing from a details list.
export const NEXUS_EMPTY_VALUE = '—';
export function hasNexusPermission(permissions: readonly NexusGrant[] | undefined, name: NexusGrant): boolean {
  return Boolean(permissions?.includes(name) || permissions?.includes('admin'));
}
export interface NexusMeshPortUrl { device_name: string; node_id: string; self: boolean; url: string }
export interface NexusMeshPort {
  running: boolean;
  port?: number;
  scheme?: string;
  local_domain?: string;
  urls?: NexusMeshPortUrl[];
  error?: string;
}
export interface NexusStatus {
  controller_url?: string;
  available: boolean;
  enabled: boolean;
  registered?: boolean;
  locked: boolean;
  mesh_up: boolean;
  status: string;
  node_id?: string;
  group_node_id?: string;
  tunnel_ip?: string;
  device_name?: string;
  hostname?: string;
  peer_count?: number;
  members: NexusDevice[];
  error?: string;
  error_retryable?: boolean;
  event_sequence?: number;
  remote_management?: boolean;
  identity_source?: NexusIdentitySource;
  unlock?: NexusUnlockMethod;
  needs_user_key?: boolean;
  has_network?: boolean;
  needs_rejoin?: boolean;
  revoked_public_key?: string;
  join_membership?: NexusJoinMembership;
  mesh_port?: NexusMeshPort;
  mesh_udp_port?: number;
  dataplane_port?: number;
  mapped_endpoint?: string;
  mapping_protocol?: NexusMappingProtocol;
  tunnel_mtu?: number;
}
export const nexusIsConnecting = (status: NexusStatus | null | undefined): boolean => Boolean(status && NEXUS_CONNECTING_STATES.includes(status.status));
export function setNexusMeshUdpPort(port: number): Promise<NexusStatus> {
  return nexusRequest(NEXUS_ROUTES.device, { mesh_udp_port: port });
}
export function nexusMeshPortUrl(status: NexusStatus | null | undefined, nodeId: string): string | undefined {
  if (!status?.mesh_port?.running) return undefined;
  return status.mesh_port.urls?.find(entry => entry.node_id === nodeId || (entry.self && nodeId === status.node_id))?.url;
}
export const NEXUS_CONNECTIONS = ['p2p', 'relay', 'connecting', 'offline'] as const;
export type NexusConnection = typeof NEXUS_CONNECTIONS[number];
export const NEXUS_CONNECTION_LABELS: Record<NexusConnection, string> = { p2p: 'P2P', relay: 'Relay', connecting: 'Connecting', offline: 'Offline' };
// A connection over which requests reach the device now.
export type NexusPeerPath = Extract<NexusConnection, 'p2p' | 'relay'>;
export const isNexusPeerPath = (connection: NexusConnection | undefined): connection is NexusPeerPath => connection === 'p2p' || connection === 'relay';
export function nexusDeviceConnection(status: NexusStatus | null | undefined, device: NexusDevice): NexusConnection | undefined {
  if (!status || device.node_id === status.node_id || !status.mesh_up || status.locked) return undefined;
  if (device.is_online === false) return 'offline';
  if (device.is_online !== true) return device.can_connect ? 'connecting' : undefined;
  return device.connection_type === 'p2p' ? 'p2p' : device.connection_type === 'relay' ? 'relay' : 'connecting';
}
export const NEXUS_DEVICE_TAGS = ['self', 'server', 'client', 'member', 'joined', 'admin'] as const;
export type NexusDeviceTag = typeof NEXUS_DEVICE_TAGS[number];
export const NEXUS_DEVICE_TAG_LABELS: Record<NexusDeviceTag, string> = {
  self: 'This device', server: 'Server', client: 'Client', member: 'Member', joined: 'Joined network', admin: 'Admin',
};
export function nexusDeviceTagIds(status: NexusStatus | null | undefined, device: NexusDevice): NexusDeviceTag[] {
  const tags: NexusDeviceTag[] = [];
  if (status && device.node_id === status.node_id) tags.push('self');
  if (device.is_inference !== undefined) tags.push(device.is_inference ? 'server' : 'client');
  if (device.member) tags.push('member');
  if (device.group_role === 'member') tags.push('joined');
  if (device.is_admin) tags.push('admin');
  return tags;
}
export function nexusDeviceTags(status: NexusStatus | null | undefined, device: NexusDevice): string[] {
  return nexusDeviceTagIds(status, device).map(tag => NEXUS_DEVICE_TAG_LABELS[tag]);
}
export function nexusLemonadeServers(status: NexusStatus | null | undefined): NexusDevice[] {
  if (!status?.mesh_up || status.locked) return [];
  const seen = new Set<string>();
  return status.members.filter(device => device.node_id !== status.node_id && device.is_inference && device.can_connect !== false && seen.size < seen.add(device.node_id).size);
}
export type NexusServerUnavailable = Exclude<NexusConnection, NexusPeerPath>;
export function nexusServerUnavailable(status: NexusStatus | null | undefined, device: NexusDevice): NexusServerUnavailable | undefined {
  const connection = nexusDeviceConnection(status, device);
  return isNexusPeerPath(connection) ? undefined : connection ?? 'offline';
}
export const NEXUS_MESH_STATES = ['off', 'locked', 'connecting', 'connected', 'offline'] as const;
export type NexusMeshState = typeof NEXUS_MESH_STATES[number];
export interface NexusMeshSummary { state: NexusMeshState; label: string; count?: number }
const MESH_SUMMARY_LABELS = {
  notSetUp: 'Not set up', locked: 'Locked', offline: 'Offline', oneServerOnline: '1 server online', serversOnline: '{count} servers online',
  noServers: 'No servers yet', connecting: 'Connecting…', serversOffline: 'Servers offline',
} as const;
export function nexusMeshSummary(status: NexusStatus | null | undefined, error?: string | null): NexusMeshSummary {
  if (!status?.enabled) return { state: 'off', label: MESH_SUMMARY_LABELS.notSetUp };
  if (status.locked) return { state: 'locked', label: MESH_SUMMARY_LABELS.locked };
  if (status.mesh_up) {
    if (error) return { state: 'offline', label: MESH_SUMMARY_LABELS.offline };
    const servers = nexusLemonadeServers(status);
    const online = servers.filter(device => isNexusPeerPath(nexusDeviceConnection(status, device))).length;
    if (online === 1) return { state: 'connected', label: MESH_SUMMARY_LABELS.oneServerOnline };
    if (online) return { state: 'connected', label: MESH_SUMMARY_LABELS.serversOnline, count: online };
    if (!servers.length) return { state: 'connected', label: MESH_SUMMARY_LABELS.noServers };
    return servers.some(device => nexusDeviceConnection(status, device) === 'connecting')
      ? { state: 'connecting', label: MESH_SUMMARY_LABELS.connecting } : { state: 'offline', label: MESH_SUMMARY_LABELS.serversOffline };
  }
  if (nexusIsConnecting(status)) return { state: 'connecting', label: MESH_SUMMARY_LABELS.connecting };
  return { state: 'offline', label: MESH_SUMMARY_LABELS.offline };
}
export function nexusDeviceOnline(status: NexusStatus | null | undefined, nodeId: string): boolean | undefined {
  if (!status) return undefined;
  if (!status.mesh_up || status.locked) return nodeId === status.node_id ? false : undefined;
  return status.members.find(device => device.node_id === nodeId)?.is_online;
}
export function nexusPeerPath(status: NexusStatus | null | undefined, nodeId: string): NexusPeerPath | undefined {
  if (!status || nodeId === status.node_id || nexusDeviceOnline(status, nodeId) !== true) return undefined;
  const member = status.members.find(device => device.node_id === nodeId);
  return member?.connection_type === 'p2p' ? 'p2p' : member?.connection_type === 'relay' ? 'relay' : undefined;
}
export function nexusConnectionLabel(status: NexusStatus | null | undefined, nodeId: string): string | undefined {
  const path = nexusPeerPath(status, nodeId);
  return path && NEXUS_CONNECTION_LABELS[path];
}
// A `system` identity (a packaged server) reports `unlock: passkey` until its first
// key/unlock, which lemond accepts as long as no passkey is registered; only a registered
// passkey keeps that identity on the passkey path.
export function usesNexusDeviceKey(status: NexusStatus): boolean {
  if (status.registered && status.unlock === 'passkey') return false;
  return status.unlock === 'device_key' || status.identity_source === 'user' || status.identity_source === 'handoff'
    || (status.identity_source === 'system' && !status.registered);
}
export class NexusRequestError extends Error {
  constructor(message: string, readonly status: number, readonly retryable: boolean) { super(message); }
}
const TIMEOUT_ERROR_NAME = 'TimeoutError';
const ABORT_ERROR_NAME = 'AbortError';
export const isTimeoutError = (error: unknown): boolean => error instanceof Error && error.name === TIMEOUT_ERROR_NAME;
export const isAbortError = (error: unknown): boolean => error instanceof Error && error.name === ABORT_ERROR_NAME;
export interface NexusInvite {
  code?: string;
  link_token: string;
  expires_at: number;
  device_name: string;
}
interface PasskeyChallenge {
  challenge: string;
  user_id: string;
  rp_id: string;
  credential_id: string;
  registration: boolean;
}
export interface PasskeyPrompt { message: string; needs_pin: boolean; rp_id: string }
interface NetworkState { mode?: NexusManagementMode; selectedServerId?: string; switchingServer?: boolean; passkey?: PasskeyPrompt; status: NexusStatus | null; error: string | null; notice: string | null }
let state: NetworkState = { status: null, error: null, notice: null };
let networkEpoch = 0;
let networkPaused = false;
export function clearNexusNetwork() {
  networkEpoch += 1;
  networkPaused = true;
  clearTimeout(timer);
  eventStream?.abort();
  lastMemberIds = undefined;
  publish({ status: null, error: null, notice: null });
}
const listeners = new Set<() => void>();
const peerKeys = new Map<string, string>();
let subscribers = 0;
let timer: ReturnType<typeof setTimeout> | undefined;
let pollRunning = false;
let eventStream: AbortController | undefined;
interface Controller { mode: NexusManagementMode; source: string; endpoint: string; key: string }
let knownController: Controller | undefined;
const MESSAGES = {
  apiKey: 'The server requires a valid API key. Check it in Settings > Server, then try again.',
  switchInProgress: 'A server switch is already in progress.',
  controllerInaccessible: (status: number) => `Cannot access the local network controller (${status}).`,
  invalidController: 'The server returned an invalid local network controller.',
  requestFailed: (status: number) => `Network request failed (${status}).`,
  joinedGroup: (names: string) => `${names} joined your group.`,
  unnamedDevice: 'A device',
  passkeyFollowPrompt: 'Follow your device’s passkey verification prompt.',
  passkeyTouchKey: 'Touch your security key to continue.',
  passkeyDesktopOnly: 'Use the desktop app to manage passkeys.',
  passkeyUnsupported: 'This desktop webview does not support passkeys. Update Lemonade and your operating system.',
  passkeyOriginMismatch: 'The desktop passkey origin does not match the network’s passkey domain. A compatible native passkey configuration is required.',
  passkeyRegistrationCancelled: 'Passkey registration was cancelled.',
  passkeyExportUnsupported: 'Your desktop webview cannot export passkey public keys. Update Lemonade.',
  passkeyNotP256: 'The passkey did not return a P-256 public key.',
  passkeyMissing: 'Create a passkey for this device first.',
  passkeyConfirmationCancelled: 'Passkey confirmation was cancelled.',
  networkStarting: 'Network is still starting. Try again shortly.',
  networkUnreachable: 'The network could not be reached. Try again shortly.',
  hostTimeout: 'The device did not answer in time.',
  hostUnreachable: 'Could not reach this device\'s server.',
  hostRequestFailed: (status: number) => `Request failed (${status}).`,
  peerApiKey: 'That server requires an API key. Enter it in Settings > Accounts.',
  peerPermission: 'That Lemonade server does not allow this device to use its models. Ask the network administrator for access.',
  connectHome: 'Could not connect to this device’s server.',
  connectServer: 'Could not connect to the selected Lemonade server.',
} as const;
const DISCOVERY_TIMEOUT_MS = 10000;
const REQUEST_TIMEOUT_MS = 35000;
const RATE_LIMIT_RETRY_MS = 5000;
const POLL_INTERVAL_MS = 5000;
const EVENT_BUFFER_LIMIT = 65536;
const PASSKEY_TIMEOUT_MS = 60000;
const STARTUP_POLL_ATTEMPTS = 20;
const STARTUP_POLL_MS = 250;
const LOOPBACK_HOSTNAMES: readonly string[] = ['localhost', '127.0.0.1', '[::1]'];
const LOOPBACK_IPV4 = '127.0.0.1';
const HTTP_PROTOCOL = 'http:';
const SSE_EVENT_BOUNDARY = '\n\n';
const SSE_DATA_LINE = '\ndata: ';
const SENTENCE_END = /[.!?]$/;
const WEBAUTHN_RP_NAME = 'Lemonade Nexus';
// COSE algorithm identifier for ECDSA with P-256 and SHA-256 (RFC 9053).
const COSE_ES256 = -7;
const PASSKEY_KEY_ALGORITHM: EcKeyImportParams = { name: 'ECDSA', namedCurve: 'P-256' };
const nexusUrl = (endpoint: string, path: string) => `${endpoint}${NEXUS_API_PREFIX}${path}`;
const bearer = (key: string) => `Bearer ${key}`;
const bearerHeaders = (key: string): Record<string, string> => key ? { Authorization: bearer(key) } : {};
let home: { endpoint: string; key: string } | undefined;
export const relayEndpoint = (endpoint: string, nodeId: string) => nexusUrl(endpoint, NEXUS_ROUTES.peer(nodeId));
let lastMemberIds: Set<string> | undefined;
const publish = (next: NetworkState) => { state = next; listeners.forEach(listener => listener()); };

export function isNexusDesktop(): boolean {
  return typeof window !== 'undefined' && Boolean(window.api && window.api.isWebApp !== true);
}
export function encodeBase64Url(buffer: ArrayBuffer): string {
  return btoa(String.fromCharCode(...new Uint8Array(buffer))).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}
export function decodeBase64Url(value: string): Uint8Array<ArrayBuffer> {
  const encoded = value.replace(/-/g, '+').replace(/_/g, '/');
  return Uint8Array.from(atob(encoded + '='.repeat((4 - encoded.length % 4) % 4)), c => c.charCodeAt(0));
}
export function isLoopbackUrl(value: string): boolean {
  return LOOPBACK_HOSTNAMES.includes(new URL(value).hostname);
}
// lemond names its controller only to a local operator: a loopback client, or a client on
// the server's local network (RFC 1918). Remote status omits controller_url.
async function discoverController(endpoint: string, key: string): Promise<Controller | undefined> {
  const loopback = isLoopbackUrl(endpoint);
  const response = await fetch(nexusUrl(endpoint, NEXUS_ROUTES.status), { headers: bearerHeaders(key), signal: AbortSignal.timeout(DISCOVERY_TIMEOUT_MS) });
  if (response.status === 401) throw new Error(MESSAGES.apiKey);
  if (!response.ok) {
    if (loopback) throw new Error(MESSAGES.controllerInaccessible(response.status));
    return undefined;
  }
  const status = await response.json() as NexusStatus;
  if (!loopback && !status.controller_url) return undefined;
  const control = new URL(status.controller_url || endpoint);
  if (control.protocol !== HTTP_PROTOCOL || control.hostname !== LOOPBACK_IPV4) throw new Error(MESSAGES.invalidController);
  // A controller on the public port is the server itself: keep the origin that already reached
  // it, which stays same-origin for a page lemond serves and inside an SSH or container forward.
  // A local-network client can reach no other port, so a controller elsewhere stays remote.
  const reached = new URL(endpoint);
  const publicPort = reached.protocol === HTTP_PROTOCOL && reached.port === control.port;
  if (!loopback && !publicPort) return undefined;
  return { mode: 'local', source: endpoint, endpoint: publicPort ? endpoint : control.origin, key };
}
async function controller(): Promise<Controller> {
  const { default: api } = await import('../../api');
  await api.loadConnectionSettings();
  if (home && !state.switchingServer && !api.baseUrl.startsWith(nexusUrl(home.endpoint, NEXUS_ROUTES.peerPrefix))) {
    home = undefined;
    if (state.selectedServerId) publish({ ...state, selectedServerId: undefined });
  }
  const base = home?.endpoint ?? api.baseUrl;
  const baseKey = home ? home.key : api.apiKey;
  if (knownController && knownController.source !== base) knownController = undefined;
  if (knownController) knownController.key = baseKey;
  if (!knownController) {
    knownController = await discoverController(base, baseKey) ?? { mode: 'remote', source: base, endpoint: base, key: baseKey };
  }
  return knownController;
}
export async function nexusAccountController(): Promise<{ source: string; local: boolean; request: typeof nexusRequest }> {
  const target = { ...await controller() };
  return { source: target.source, local: target.mode === 'local', request: <T>(path: string, body?: unknown) => nexusRequest<T>(path, body, target) };
}
export async function nexusRequest<T>(path: string, body?: unknown, pinnedController?: Controller): Promise<T> {
  const method: HttpMethod = body === undefined ? 'GET' : 'POST';
  const send = async () => {
    const target = pinnedController || await controller();
    if (state.mode !== target.mode) publish({ ...state, mode: target.mode });
    return { target, response: await fetch(nexusUrl(target.endpoint, path), {
      method,
      headers: { ...(body === undefined ? {} : { 'Content-Type': JSON_CONTENT_TYPE }), ...bearerHeaders(target.key) },
      ...(body === undefined ? {} : { body: JSON.stringify(body) }),
      cache: 'no-store',
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS),
    }) };
  };
  let response: Response;
  try {
    ({ response } = await send());
  } catch (error) {
    // A lost POST response may already have changed the server; only reads can be retried
    // safely. The desktop webview has no warm same-origin connection pool, so a read there
    // often opens a fresh connection, and one that the server closes must not end the
    // Enable Mesh dialog by itself.
    const previousController = knownController;
    knownController = undefined;
    if (body !== undefined || (!pinnedController && !previousController)) throw error;
    ({ response } = await send());
  }
  if (body === undefined && response.status === 429) {
    await new Promise(resolve => setTimeout(resolve, RATE_LIMIT_RETRY_MS));
    ({ response } = await send());
  }
  if (response.status === 401) throw new Error(MESSAGES.apiKey);
  const data = await response.json();
  if (!response.ok) throw new NexusRequestError(typeof data?.error === 'string' ? data.error : MESSAGES.requestFailed(response.status), response.status, data?.retryable === true);
  return data as T;
}
export async function refreshNexus(): Promise<void> {
  if (pollRunning || networkPaused) return;
  const epoch = networkEpoch;
  pollRunning = true;
  try {
    const status = await nexusRequest<NexusStatus>(NEXUS_ROUTES.status);
    if (epoch !== networkEpoch) return;
    let notice = state.notice;
    if (lastMemberIds && state.status?.mesh_up && status.mesh_up) {
      const joined = status.members.filter(member => !lastMemberIds!.has(member.node_id));
      if (joined.length) notice = MESSAGES.joinedGroup(joined.map(member => member.device_name || MESSAGES.unnamedDevice).join(', '));
    }
    lastMemberIds = status.mesh_up ? new Set(status.members.map(member => member.node_id)) : undefined;
    publish({ ...state, status, error: null, notice });
  } catch (error) {
    if (epoch !== networkEpoch) return;
    publish({ ...state, error: error instanceof Error ? error.message : String(error) });
  } finally { pollRunning = false; }
}
async function streamEvents() {
  const abort = new AbortController();
  eventStream = abort;
  try {
    const local = await controller();
    if (local.mode === 'remote') return;
    const response = await fetch(nexusUrl(local.endpoint, NEXUS_ROUTES.events(state.status?.event_sequence || 0)), {
      headers: bearerHeaders(local.key), signal: abort.signal,
    });
    if (!response.ok || !response.body) return;
    const reader = response.body.getReader();
    const decoder = new TextDecoder();
    let buffer = '';
    while (!abort.signal.aborted) {
      const { value, done } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      let boundary: number;
      while ((boundary = buffer.indexOf(SSE_EVENT_BOUNDARY)) >= 0) {
        const event = buffer.slice(0, boundary); buffer = buffer.slice(boundary + SSE_EVENT_BOUNDARY.length);
        if (event.includes(SSE_DATA_LINE)) void refreshNexus();
      }
      if (buffer.length > EVENT_BUFFER_LIMIT) break;
    }
    await reader.cancel();
  } catch { /* Polling continues when the event stream is unavailable. */ }
  finally { if (eventStream === abort) eventStream = undefined; }
}
async function poll() {
  await refreshNexus();
  if (subscribers && !networkPaused) timer = setTimeout(poll, POLL_INTERVAL_MS);
}
const subscribe = (listener: () => void) => { listeners.add(listener); return () => { listeners.delete(listener); }; };
export function useNexusNetwork(active = true): NetworkState {
  useEffect(() => {
    if (!active) return;
    networkPaused = false;
    if (++subscribers === 1) { void poll(); void streamEvents(); }
    return () => { if (--subscribers === 0) { clearTimeout(timer); eventStream?.abort(); } };
  }, [active]);
  return useSyncExternalStore(subscribe, () => state);
}
export function dismissNexusNotice() { publish({ ...state, notice: null }); }


function nativePasskeys(): boolean { return isNexusDesktop() && window.__TAURI_INTERNALS__ !== undefined; }
async function nativePasskey<T>(options: PasskeyChallenge, deviceName: string, registration: boolean): Promise<T> {
  const [{ invoke }, { listen }] = await Promise.all([import('@tauri-apps/api/core'), import('@tauri-apps/api/event')]);
  const update = (message: string, needs_pin: boolean) => publish({ ...state, passkey: { message, needs_pin, rp_id: options.rp_id } });
  const unlisten = await listen<{ message: string; needs_pin: boolean }>(NEXUS_PASSKEY_STATUS_EVENT, event => update(event.payload.message, event.payload.needs_pin));
  update(MESSAGES.passkeyFollowPrompt, false);
  try { return await invoke<T>(NEXUS_PASSKEY_COMMANDS.run, { options: { ...options, device_name: deviceName, registration } }); }
  finally { unlisten(); publish({ ...state, passkey: undefined }); }
}
export async function sendNexusPasskeyPin(pin: string): Promise<void> {
  const { invoke } = await import('@tauri-apps/api/core');
  await invoke(NEXUS_PASSKEY_COMMANDS.pin, { pin });
  if (state.passkey) publish({ ...state, passkey: { ...state.passkey, needs_pin: false, message: MESSAGES.passkeyTouchKey } });
}
export async function cancelNexusPasskey(): Promise<void> {
  const { invoke } = await import('@tauri-apps/api/core');
  await invoke(NEXUS_PASSKEY_COMMANDS.cancel);
}

function checkPasskeyContext(rpId: string) {
  if (!isNexusDesktop()) throw new Error(MESSAGES.passkeyDesktopOnly);
  if (!window.isSecureContext || !navigator.credentials || !window.PublicKeyCredential) {
    throw new Error(MESSAGES.passkeyUnsupported);
  }
  const host = window.location.hostname;
  if (host !== rpId && !host.endsWith(`.${rpId}`)) {
    throw new Error(MESSAGES.passkeyOriginMismatch);
  }
}
const toHex = (bytes: Uint8Array) => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
export async function registerNexusPasskey(deviceName: string, request = nexusRequest): Promise<void> {
  const options = await request<PasskeyChallenge>(NEXUS_ROUTES.passkeyRegisterChallenge);
  if (nativePasskeys()) {
    const result = await nativePasskey<Record<string, string>>(options, deviceName, true);
    await request(NEXUS_ROUTES.passkeyRegister, result);
    return;
  }
  checkPasskeyContext(options.rp_id);
  const credential = await navigator.credentials.create({ publicKey: {
    challenge: decodeBase64Url(options.challenge),
    rp: { id: options.rp_id, name: WEBAUTHN_RP_NAME },
    user: { id: new TextEncoder().encode(options.user_id), name: options.user_id, displayName: deviceName },
    pubKeyCredParams: [{ type: 'public-key', alg: COSE_ES256 }],
    authenticatorSelection: { authenticatorAttachment: 'platform', residentKey: 'discouraged', userVerification: 'required' },
    attestation: 'none', timeout: PASSKEY_TIMEOUT_MS,
  } }) as PublicKeyCredential | null;
  if (!credential) throw new Error(MESSAGES.passkeyRegistrationCancelled);
  const response = credential.response as AuthenticatorAttestationResponse;
  const spki = response.getPublicKey?.();
  if (!spki) throw new Error(MESSAGES.passkeyExportUnsupported);
  const key = await crypto.subtle.importKey('spki', spki, PASSKEY_KEY_ALGORITHM, true, ['verify']);
  const publicKey = await crypto.subtle.exportKey('jwk', key);
  if (!publicKey.x || !publicKey.y) throw new Error(MESSAGES.passkeyNotP256);
  await request(NEXUS_ROUTES.passkeyRegister, { credential_id: encodeBase64Url(credential.rawId),
    public_key_x: toHex(decodeBase64Url(publicKey.x)), public_key_y: toHex(decodeBase64Url(publicKey.y)) });
}
export async function unlockNexus(deferJoin = false, request = nexusRequest): Promise<void> {
  const options = await request<PasskeyChallenge>(NEXUS_ROUTES.passkeyChallenge);
  if (!options.credential_id) throw new Error(MESSAGES.passkeyMissing);
  if (nativePasskeys()) {
    const assertion = await nativePasskey<Record<string, string>>(options, '', false);
    await request(NEXUS_ROUTES.passkeyUnlock, { defer_join: deferJoin, passkey_assertion: assertion });
    return;
  }
  checkPasskeyContext(options.rp_id);
  const credential = await navigator.credentials.get({ publicKey: {
    challenge: decodeBase64Url(options.challenge), rpId: options.rp_id,
    allowCredentials: [{ id: decodeBase64Url(options.credential_id), type: 'public-key' }],
    userVerification: 'required', timeout: PASSKEY_TIMEOUT_MS,
  } }) as PublicKeyCredential | null;
  if (!credential) throw new Error(MESSAGES.passkeyConfirmationCancelled);
  const response = credential.response as AuthenticatorAssertionResponse;
  await request(NEXUS_ROUTES.passkeyUnlock, { defer_join: deferJoin, passkey_assertion: {
    credential_id: encodeBase64Url(credential.rawId), authenticator_data: encodeBase64Url(response.authenticatorData),
    client_data_json: encodeBase64Url(response.clientDataJSON), signature: encodeBase64Url(response.signature),
  } });
}
export async function prepareNexus(deviceName: string, joining: boolean, request = nexusRequest,
  beforeUnlock?: (status: NexusStatus) => void, desktop = isNexusDesktop()) {
  await request(NEXUS_ROUTES.enable, {});
  let status: NexusStatus | undefined;
  for (let attempt = 0; attempt < STARTUP_POLL_ATTEMPTS; attempt++) {
    status = await request<NexusStatus>(NEXUS_ROUTES.status);
    if (status.status !== NEXUS_STARTING_STATE) break;
    await new Promise(resolve => setTimeout(resolve, STARTUP_POLL_MS));
  }
  if (!status || status.status === NEXUS_STARTING_STATE) throw new Error(MESSAGES.networkStarting);
  beforeUnlock?.(status);
  await request(NEXUS_ROUTES.device, { device_name: deviceName });
  // Only the desktop app can verify a passkey. A browser unlocks with the device key, and
  // lemond retires a passkey the device registered earlier (`replace_passkey`).
  const retirePasskey = !desktop && !usesNexusDeviceKey(status);
  if (usesNexusDeviceKey(status) || retirePasskey) {
    // An unlocked device without a network still needs the unlock call: it is what
    // creates the network. A join leaves that to the invite code.
    if (!status.locked && (status.mesh_up || joining)) return;
    try { await request(NEXUS_ROUTES.keyUnlock, { defer_join: joining, ...(retirePasskey ? { replace_passkey: true } : {}) }); }
    catch (error) {
      if (error instanceof NexusRequestError && error.retryable) {
        const reason = error.message.trim();
        throw new Error(`${reason}${SENTENCE_END.test(reason) ? '' : '.'} ${MESSAGES.networkUnreachable}`);
      }
      throw error;
    }
    return;
  }
  if (!status.registered) await registerNexusPasskey(deviceName, request);
  await unlockNexus(joining, request);
}

async function homeServer(): Promise<{ endpoint: string; key: string }> {
  if (home) return home;
  const origin = await controller();
  return { endpoint: origin.source, key: origin.key };
}
export class NexusHostError extends Error {
  constructor(message: string, readonly status: number, readonly code = '') {
    super(message);
    this.name = new.target.name;
  }
}
// Whether a later attempt may answer: nothing answered, the relay found no answer from the
// device (502) or the mesh was busy or not up yet (503, 504). The first request over a fresh
// mesh path, as after a lemond restart, often fails this way while the connection forms.
export function nexusHostErrorRetryable(error: unknown): boolean {
  if (error instanceof NexusHostError) return error.status === 0 || error.status === 502 || error.status === 503 || error.status === 504;
  return false;
}
export async function nexusHostRequest<T>(hostId: string, path: string): Promise<T> {
  const server = await homeServer();
  const local = hostId === NEXUS_LOCAL_HOST;
  const peerKey = local ? '' : peerKeys.get(hostId) ?? '';
  const base = local ? server.endpoint : relayEndpoint(server.endpoint, hostId);
  let response: Response;
  try {
    response = await fetch(`${base}/${path}`, {
      headers: { ...bearerHeaders(server.key), ...(peerKey ? { [NEXUS_PEER_AUTHORIZATION_HEADER]: bearer(peerKey) } : {}) },
      cache: 'no-store',
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS),
    });
  } catch (error) {
    throw new NexusHostError(isTimeoutError(error) ? MESSAGES.hostTimeout : MESSAGES.hostUnreachable, 0);
  }
  if (response.status === 401) throw new NexusHostError(local ? MESSAGES.apiKey : MESSAGES.peerApiKey, 401);
  const data = await response.json().catch(() => undefined);
  if (!response.ok) {
    const code = typeof data?.code === 'string' ? data.code : '';
    const message = data?.error?.message ?? data?.error;
    throw new NexusHostError(code === NEXUS_PERMISSION_DENIED_CODE ? MESSAGES.peerPermission
      : typeof message === 'string' ? message : MESSAGES.hostRequestFailed(response.status), response.status, code);
  }
  return data as T;
}

export async function selectNexusLemonadeServer(nodeId: string, suppliedKey?: string): Promise<void> {
  if (state.switchingServer) throw new Error(MESSAGES.switchInProgress);
  const { default: api } = await import('../../api');
  if (nodeId === NEXUS_LOCAL_HOST && !home) {
    publish({ ...state, selectedServerId: NEXUS_LOCAL_HOST });
    return;
  }
  const server = await homeServer();
  const previous = { endpoint: api.baseUrl, key: api.apiKey, peerKey: api.peerApiKey, home };
  if (state.switchingServer) throw new Error(MESSAGES.switchInProgress);
  publish({ ...state, switchingServer: true });
  try {
    if (nodeId === NEXUS_LOCAL_HOST) {
      home = undefined;
      if (!await api.switchServer(server.endpoint, server.key)) throw new Error(api.lastConnectionError || MESSAGES.connectHome);
    } else {
      home = server;
      const peerKey = suppliedKey ?? peerKeys.get(nodeId) ?? '';
      if (!await api.switchServer(relayEndpoint(server.endpoint, nodeId), server.key, peerKey)) {
        throw new Error(api.lastConnectionError || MESSAGES.connectServer);
      }
      if (suppliedKey !== undefined) peerKeys.set(nodeId, suppliedKey);
    }
    publish({ ...state, selectedServerId: nodeId });
  } catch (error) {
    home = previous.home;
    await api.switchServer(previous.endpoint, previous.key, previous.peerKey);
    throw error;
  } finally { publish({ ...state, switchingServer: false }); }
}

export function setNexusMemberRole(nodeId: string, role: NexusMemberRole): Promise<NexusDevice> {
  return nexusRequest(NEXUS_ROUTES.memberRole(nodeId), { role });
}
export function setNexusMemberPermissions(nodeId: string, permissions: readonly NexusGrant[]): Promise<NexusDevice> {
  return nexusRequest(NEXUS_ROUTES.memberPermissions(nodeId), { permissions });
}
export function getNexusDeviceAccess(nodeId: string): Promise<NexusDeviceAccess> {
  return nexusRequest(NEXUS_ROUTES.deviceAccess(nodeId));
}
export function setNexusDeviceAccess(nodeId: string, memberNodeId: string, see: boolean, connect: boolean): Promise<NexusDeviceAccess> {
  return nexusRequest(NEXUS_ROUTES.deviceAccess(nodeId), { member_node_id: memberNodeId, see, connect });
}
// The invitation dialog shows the 8-digit code as "4709 6838"; people copy or type it with
// the space or a dash, so the server receives the digits alone.
export const normalizeNexusInvitation = (value: string) => value.replace(/[\s-]/g, '');
export const formatNexusInviteCode = (code: string) => `${code.slice(0, 4)} ${code.slice(4)}`;
// Requests to another lemond on this local network, through its public port (#1221). A client
// with an RFC 1918 address is a local operator there and needs no API key; the server decides.
// Unlike nexusRequest this never touches this app's own controller or mode.
export function nexusRequestAt(endpoint: string): <T>(path: string, body?: unknown) => Promise<T> {
  const base = endpoint.replace(/\/+$/, '');
  return async <T>(path: string, body?: unknown): Promise<T> => {
    const method: HttpMethod = body === undefined ? 'GET' : 'POST';
    const response = await fetch(nexusUrl(base, path), {
      method,
      headers: body === undefined ? {} : { 'Content-Type': JSON_CONTENT_TYPE },
      ...(body === undefined ? {} : { body: JSON.stringify(body) }),
      cache: 'no-store',
      signal: AbortSignal.timeout(REQUEST_TIMEOUT_MS),
    });
    const data = await response.json().catch(() => ({}));
    if (response.status === 401) throw new Error(MESSAGES.apiKey);
    if (!response.ok) throw new NexusRequestError(typeof data?.error === 'string' ? data.error : MESSAGES.requestFailed(response.status), response.status, data?.retryable === true);
    return data as T;
  };
}
export function acceptNexusInvite(code: string, request = nexusRequest): Promise<{ status?: NexusMembershipState; group_id?: string; error?: string }> {
  return request(NEXUS_ROUTES.invitesAccept, { code: normalizeNexusInvitation(code) });
}
export function getNexusMemberships(request = nexusRequest): Promise<{ memberships: NexusMembership[]; group_node_id: string }> {
  return request(NEXUS_ROUTES.memberships);
}
export function leaveNexusMembership(groupId: string, request = nexusRequest): Promise<{ left: boolean; node_id: string }> {
  return request(NEXUS_ROUTES.membershipLeave(groupId), {});
}
