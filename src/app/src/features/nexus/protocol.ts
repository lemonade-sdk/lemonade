// Wire names shared by the Nexus client, api.ts and the desktop host's passkey bridge.
// This module imports nothing, so both sides can depend on it without a cycle.

export const NEXUS_API_PREFIX = '/v1/nexus/';
export const NEXUS_PEER_AUTHORIZATION_HEADER = 'X-Lemonade-Peer-Authorization';
export const NEXUS_PERMISSION_DENIED_CODE = 'nexus_permission_denied';
// lemond requires this exact confirmation value with an account deletion.
export const NEXUS_DELETE_CONFIRMATION = 'delete';

export const LEMONADE_API_PATH = 'v1';
export const LEMONADE_API_ROUTES = {
  health: `${LEMONADE_API_PATH}/health`,
  models: `${LEMONADE_API_PATH}/models`,
  chatCompletions: `${LEMONADE_API_PATH}/chat/completions`,
} as const;

export const HTTP_METHODS = ['GET', 'POST', 'PUT', 'DELETE', 'PATCH', 'HEAD', 'OPTIONS'] as const;
export type HttpMethod = typeof HTTP_METHODS[number];
export const JSON_CONTENT_TYPE = 'application/json';

const segments = (...parts: string[]) => parts.map(encodeURIComponent).join('/');
// Paths below NEXUS_API_PREFIX on the controller. Parametrised routes encode their id.
export const NEXUS_ROUTES = {
  status: 'status',
  enable: 'enable',
  device: 'device',
  lock: 'lock',
  join: 'join',
  forget: 'forget',
  account: 'account',
  accountDelete: 'account/delete',
  accountAvatar: 'account/avatar',
  invites: 'invites',
  invitesAccept: 'invites/accept',
  memberships: 'memberships',
  passkeyChallenge: 'passkey/challenge',
  passkeyRegisterChallenge: 'passkey/challenge?register=1',
  passkeyRegister: 'passkey/register',
  passkeyUnlock: 'passkey/unlock',
  keyUnlock: 'key/unlock',
  routePermissions: 'route-permissions',
  tree: 'tree',
  // Every relayed request to a peer's Lemonade API starts with this prefix.
  peerPrefix: 'peers/',
  events: (after: number) => `events?after=${after}`,
  peer: (nodeId: string) => segments('peers', nodeId),
  membershipLeave: (groupId: string) => segments('memberships', groupId, 'leave'),
  memberRole: (nodeId: string) => segments('members', nodeId, 'role'),
  memberPermissions: (nodeId: string) => segments('members', nodeId, 'permissions'),
  deviceAccess: (nodeId: string) => segments('devices', nodeId, 'access'),
  treeChildren: (id: string) => segments('tree', id, 'children'),
  treeGroups: (id: string) => segments('tree', id, 'groups'),
  treeRename: (id: string) => segments('tree', id, 'rename'),
  treeMove: (id: string) => segments('tree', id, 'move'),
  treePermissions: (id: string) => segments('tree', id, 'permissions'),
} as const;

// Tauri commands and the event the host emits while a native passkey prompt runs
// (src-tauri/src/nexus_passkey.rs).
export const NEXUS_PASSKEY_COMMANDS = { run: 'nexus_passkey', pin: 'nexus_passkey_pin', cancel: 'nexus_passkey_cancel' } as const;
export const NEXUS_PASSKEY_STATUS_EVENT = 'nexus:passkey-status';
