import { expect, type Page } from '@playwright/test';
import type { NexusDevice, NexusGrant, NexusMemberRole, NexusStatus } from '../src/features/nexus/nexus';
import type { NexusTreeBranch, NexusTreeEntry, NexusTreeKind } from '../src/features/nexus/tree';
import type { NexusRole } from '../src/features/nexus/routePermissions';

const headers = { 'Access-Control-Allow-Origin': '*', 'Access-Control-Allow-Headers': 'Authorization, Content-Type', 'Access-Control-Allow-Methods': 'GET, POST, OPTIONS' };
const self: NexusDevice = { node_id: 'self', device_name: 'My laptop', tunnel_ip: '10.8.0.2', management_pubkey: 'self-key', permissions: ['read', 'admin'], permissions_known: true, is_admin: true, is_online: true, can_remove: false };
const peer: NexusDevice = { node_id: 'peer', device_name: 'Kitchen PC', tunnel_ip: '10.8.0.3', management_pubkey: 'peer-key', permissions: ['read'], permissions_known: true, is_admin: false, is_online: true, can_remove: true };

export async function setupNexusAccount(page: Page, options: {
  desktop?: boolean; registered?: boolean; joined?: boolean; readOnly?: boolean; cancelPasskey?: boolean; unauthorized?: boolean;
  avatarUnsupported?: boolean; needsUserKey?: boolean; inviteWithoutCode?: boolean; deviceKey?: boolean; freshKey?: boolean;
  remote?: boolean; localNetwork?: boolean; apiKey?: string; apiUnauthorized?: boolean;
  role?: NexusRole;
} = {}) {
  const source = options.remote || options.localNetwork ? 'http://192.168.10.20:13305' : 'http://127.0.0.1:13305';
  const deviceName = options.remote || options.localNetwork ? 'Remote server' : 'My laptop';
  const accountRole = options.role || (options.readOnly ? 'user' : 'admin');
  const members: NexusDevice[] = [{ ...self, device_name: deviceName, is_admin: accountRole === 'admin',
    permissions: accountRole === 'admin' ? ['read', 'admin'] : accountRole === 'moderator'
      ? ['read', 'write', 'add_child', 'connect_private', 'svc:inference', 'svc:mcp', 'svc:models_manage', 'svc:jobs'] : ['read'] }, { ...peer }];
  const state: NexusStatus = { available: true, controller_url: 'http://127.0.0.1:15555', enabled: true,
    registered: options.registered ?? true, locked: options.joined === false, mesh_up: options.joined !== false,
    status: options.joined === false ? 'locked' : 'running', node_id: 'self', group_node_id: options.joined === false ? '' : 'group',
    device_name: deviceName, hostname: 'studio-mac', members, has_network: !options.freshKey,
    mesh_udp_port: 0, dataplane_port: options.joined === false ? 0 : 60123, mapped_endpoint: '', mapping_protocol: '', tunnel_mtu: 1280,
    ...(options.freshKey ? { locked: false, status: 'ready', registered: true, unlock: 'device_key' as const, identity_source: 'handoff' as const } : {}),
    ...(options.needsUserKey ? { identity_source: 'handoff' as const, needs_user_key: true } : {}),
    ...(options.deviceKey ? { identity_source: 'user' as const, unlock: options.registered === false ? 'passkey' as const : 'device_key' as const } : {}) };
  const entry = (id: string, name: string, kind: NexusTreeKind, parent_id: string): NexusTreeEntry => ({
    id, name, kind, parent_id, node_type: kind === 'group' ? 'customer' : 'endpoint', tunnel_ip: '', is_inference: false,
    management_pubkey: `${id}-key`, permissions: options.readOnly ? ['read'] : ['admin'],
    can_add_group: kind === 'group' && !options.readOnly, can_rename: kind === 'group' && !options.readOnly,
    can_manage: kind === 'group' && !options.readOnly, access_known: !options.readOnly,
    assignments: members.map(member => ({ management_pubkey: member.management_pubkey, permissions: member.permissions })),
  });
  const root = entry('group', 'Home', 'group', '');
  const team = entry('team', 'Team', 'group', 'group');
  const lab = entry('lab', 'Lab', 'group', 'team');
  const branches: Record<string, NexusTreeBranch> = {
    group: { parent: root, children: [team, entry('self', deviceName, 'node', 'group'), entry('peer', 'Kitchen PC', 'node', 'group')] },
    team: { parent: team, children: [lab] },
    lab: { parent: lab, children: [entry('workstation', 'Lab workstation', 'node', 'lab')] },
  };
  if (options.remote) { delete state.controller_url; state.remote_management = true; }
  if (options.localNetwork) state.controller_url = 'http://127.0.0.1:13305';
  const calls: { path: string; origin: string; method: string; body: Record<string, unknown> | null; authorization?: string }[] = [];
  const fixture = { state, calls, branches, accountRole, accountError: false, accountUnavailable: false, rejectWrites: false, invalidTree: false, unlockUnreachable: false,
    hasOwnNetwork: false, refuseMembership: false, deletePending: false, joinedNetworks: [] as string[],
    inviteFailure: undefined as { status: number; error: string } | undefined,
    access: {} as Record<string, { see: boolean; connect: boolean }>,
    peerFailures: 0, peerRefused: false, peerModels: [] as Record<string, unknown>[], localModels: [] as Record<string, unknown>[],
    avatarSaveGate: undefined as Promise<void> | undefined,
    avatar: {state: 'ready', image: null as string | null, revision: 0, can_write: !options.readOnly, pending: false} };
  await page.addInitScript(({ desktop, cancelPasskey, source, key }) => {
    localStorage.setItem('lemonade_theme', 'dark');
    (window as any).api = { isWebApp: !desktop,
      getSettings: async () => ({ baseURL: { value: source, type: 'string' }, apiKey: { value: key, type: 'string' } }),
      saveSettings: async () => true, getPlatform: async () => 'darwin', getServerBaseUrl: async () => source };
    Object.defineProperty(navigator, 'credentials', { configurable: true, value: {
      get: async () => cancelPasskey ? null : { rawId: new Uint8Array([1, 2, 3, 4]).buffer,
        response: { authenticatorData: new Uint8Array(37).buffer, clientDataJSON: new TextEncoder().encode('{}').buffer, signature: new Uint8Array([1]).buffer } },
      create: async () => {
        if (cancelPasskey) return null;
        const pair = await crypto.subtle.generateKey({ name: 'ECDSA', namedCurve: 'P-256' }, true, ['sign', 'verify']);
        const spki = await crypto.subtle.exportKey('spki', pair.publicKey);
        return { rawId: new Uint8Array([1, 2, 3, 4]).buffer, response: { getPublicKey: () => spki } };
      },
    } });
  }, { desktop: options.desktop !== false, cancelPasskey: Boolean(options.cancelPasskey), source, key: options.apiKey ?? (options.remote ? '' : 'fixture-server-key') });
  await page.route(/\/(api\/v1|v1)\//, async route => {
    const request = route.request();
    const path = new URL(request.url()).pathname;
    const body = request.method() === 'POST' ? request.postDataJSON() as Record<string, unknown> : null;
    if (request.method() === 'OPTIONS') return route.fulfill({ status: 204, headers });
    if (!path.includes('/nexus/')) return route.fulfill(options.apiUnauthorized
      ? { status: 401, headers, json: { error: 'Unauthorized' } }
      : { headers, json: path.endsWith('/health') ? { status: 'ok', version: 'test', all_models_loaded: [] } : path.endsWith('/models') ? { data: fixture.localModels } : {} });
    calls.push({ path, origin: new URL(request.url()).origin, method: request.method(), body, authorization: request.headers().authorization });
    if (options.unauthorized) return route.fulfill({ status: 401, headers, json: { error: 'Unauthorized' } });
    if (options.remote && request.method() === 'POST') return route.fulfill({ status: 403, headers, json: { error: 'Use the local controller for identity, lifecycle and relay operations' } });
    const relayed = path.match(/\/nexus\/peers\/[^/]+\/(.+)$/);
    if (relayed) {
      if (fixture.peerFailures > 0) {
        fixture.peerFailures -= 1;
        return route.fulfill({ status: 502, headers, json: { error: "Cannot reach that device's server through the mesh", detail: 'CURL error: Server returned nothing (no headers, no data)' } });
      }
      if (fixture.peerRefused) return route.fulfill({ status: 403, headers, json: { error: 'The peer does not hold the permission of this route', code: 'nexus_permission_denied', family: 'inference', required: 'svc:inference' } });
      return route.fulfill({ headers, json: relayed[1].endsWith('health') ? { status: 'ok', all_models_loaded: [] } : relayed[1].endsWith('models') ? { data: fixture.peerModels } : {} });
    }
    if (path.endsWith('/events')) return route.fulfill({ status: 204, headers });
    if (path.endsWith('/passkey/challenge')) return route.fulfill({ headers, json: {
      challenge: 'AQIDBA', user_id: 'fixture-identity', rp_id: new URL(page.url()).hostname, credential_id: state.registered ? 'AQIDBA' : '', registration: !state.registered,
    } });
    if (path.endsWith('/passkey/register')) state.registered = true;
    if (path.endsWith('/device')) {
      if (body?.device_name !== undefined) { state.device_name = String(body.device_name); members[0].device_name = state.device_name; }
      if (body?.mesh_udp_port !== undefined) {
        const port = body.mesh_udp_port;
        if (!Number.isInteger(port) || Number(port) < 0 || Number(port) > 65535) return route.fulfill({ status: 400, headers, json: { error: 'Enter a UDP port (1-65535), or 0 for any port' } });
        state.mesh_udp_port = Number(port); state.dataplane_port = Number(port);
      }
    }
    if (path.endsWith('/lock')) { state.locked = true; state.mesh_up = false; state.members = []; }
    if (path.endsWith('/passkey/unlock')) { state.locked = false; if (!body?.defer_join) { state.mesh_up = true; state.group_node_id = 'group'; } }
    if (path.endsWith('/key/unlock')) {
      if (fixture.unlockUnreachable) return route.fulfill({ status: 503, headers, json: { error: 'No network server found for mesh.example.', retryable: true } });
      if (state.registered && state.unlock === 'passkey' && body?.replace_passkey !== true) return route.fulfill({ status: 409, headers, json: { error: 'This device unlocks with its passkey' } });
      state.locked = false; state.registered = true; state.unlock = 'device_key';
      if (!body?.defer_join) { state.mesh_up = true; state.group_node_id = 'group'; state.has_network = true; }
    }
    if (fixture.inviteFailure && /\/(join|invites|invites\/accept)$/.test(path)) return route.fulfill({ status: fixture.inviteFailure.status, headers, json: { error: fixture.inviteFailure.error } });
    if (path.endsWith('/join')) {
      state.mesh_up = true; state.group_node_id = 'group'; state.has_network = true;
      if (fixture.hasOwnNetwork) { state.join_membership = { status: 'member', group_id: 'studio' }; fixture.joinedNetworks.push('studio'); }
    }
    if (path.endsWith('/invites/accept')) {
      if (!state.mesh_up) return route.fulfill({ status: 409, headers, json: { error: 'Join the network first' } });
      if (fixture.refuseMembership) return route.fulfill({ headers, json: { status: 'refused', group_id: 'studio', error: 'the invite expired' } });
      fixture.joinedNetworks.push('studio');
      state.members = [...members, { ...peer, node_id: 'studio-server', device_name: 'Studio server', tunnel_ip: '10.8.1.4', is_inference: true, member: false, group_role: 'member', group_id: 'studio', can_connect: true, connection_type: 'p2p' }];
      return route.fulfill({ headers, json: { status: 'member', group_id: 'studio' } });
    }
    if (path.endsWith('/memberships')) return route.fulfill({ headers, json: { group_node_id: 'group', memberships: [
      { node_id: 'group', hostname: 'Home', parent_id: '', role: 'home', permissions: ['admin'] },
      ...fixture.joinedNetworks.map(id => ({ node_id: id, hostname: 'Studio', parent_id: '', role: 'member', permissions: ['read'] })),
    ] } });
    const leaving = path.match(/\/memberships\/([^/]+)\/leave$/);
    if (leaving) {
      fixture.joinedNetworks = fixture.joinedNetworks.filter(id => id !== leaving[1]);
      state.members = members;
      return route.fulfill({ headers, json: { left: true, node_id: leaving[1] } });
    }
    if (path.endsWith('/account/delete')) {
      if (body?.account_id !== state.group_node_id || body?.member_id !== 'fixture-identity' || body?.device_node_id !== 'self') return route.fulfill({ status: 409, headers, json: { error: 'The account changed. Sign in again.' } });
      if (body?.confirm !== 'delete') return route.fulfill({ status: 400, headers, json: { error: 'Send "confirm": "delete" to delete this account permanently' } });
      if (fixture.deletePending) return route.fulfill({ headers, json: { status: 'pending' } });
      state.enabled = false; state.mesh_up = false; state.locked = true; state.registered = false; state.group_node_id = ''; state.members = [];
      return route.fulfill({ headers, json: { status: 'deleted' } });
    }
    if (path.endsWith('/account') && fixture.accountUnavailable) return route.fulfill({
      status: 429, headers, json: { error: 'The network is busy. Try again shortly.', retryable: true },
    });
    if (path.endsWith('/account')) return route.fulfill(fixture.accountError
      ? { status: 409, headers, json: { error: 'Account access ended' } }
      : { headers, json: { id: state.group_node_id, member_id: 'fixture-identity', device_node_id: 'self', role: fixture.accountRole, devices: members,
        avatar: options.avatarUnsupported ? {state: 'unsupported'} : fixture.avatar } });
    if (path.endsWith('/account/avatar')) {
      await fixture.avatarSaveGate;
      if (fixture.rejectWrites) return route.fulfill({status: 502, headers, json: {error: 'The mesh could not save the image.'}});
      if (options.readOnly) return route.fulfill({status: 403, headers, json: {error: 'Read only account'}});
      if (body?.revision !== fixture.avatar.revision) return route.fulfill({status: 409, headers, json: {error: 'The profile image changed.'}});
      fixture.avatar = {...fixture.avatar, image: body?.image as string | null, pending: false, revision: fixture.avatar.revision + 1};
      return route.fulfill({headers, json: fixture.avatar});
    }
    if (path.endsWith('/invites')) return route.fulfill(fixture.rejectWrites
      ? { status: 403, headers, json: { error: 'Nexus refused this invitation.' } }
      : { headers, json: { ...(options.inviteWithoutCode ? {} : { code: '12345678' }), link_token: `lnk_${'a'.repeat(64)}`, expires_at: Math.floor(Date.now() / 1000) + 600, device_name: body?.device_name } });
    const accessMatch = path.match(/\/devices\/([^/]+)\/access$/);
    if (accessMatch) {
      const target = accessMatch[1];
      if (request.method() === 'POST') {
        if (fixture.rejectWrites) return route.fulfill({ status: 403, headers, json: { error: 'Only a group admin can change device access' } });
        fixture.access[`${target}:${body?.member_node_id}`] = { see: Boolean(body?.see) || Boolean(body?.connect), connect: Boolean(body?.connect) };
      }
      const rows = state.members.filter(member => member.node_id !== target && member.node_id !== state.node_id).map(member => {
        const current = fixture.access[`${target}:${member.node_id}`] || { see: true, connect: true };
        return { node_id: member.node_id, device_name: member.device_name, is_admin: member.is_admin === true, ...current, editable: accountRole === 'admin' && !member.is_admin };
      });
      const device = state.members.find(member => member.node_id === target);
      return route.fulfill({ headers, json: { node_id: target, device_name: device?.device_name || '', access_known: true, can_manage: accountRole === 'admin', members: rows } });
    }
    const roleMatch = path.match(/\/members\/([^/]+)\/role$/);
    if (roleMatch) {
      if (fixture.rejectWrites) return route.fulfill({ status: 403, headers, json: { error: 'Only a group admin can change member access' } });
      const presets: Record<NexusMemberRole, NexusGrant[]> = {
        administrator: ['read', 'connect_private', 'admin'], moderator: ['read', 'write', 'add_child', 'connect_private', 'svc:inference', 'svc:mcp', 'svc:models_manage', 'svc:jobs'],
        user: ['read', 'connect_private', 'svc:inference'],
      };
      const permissions = presets[String(body?.role) as NexusMemberRole];
      if (!permissions) return route.fulfill({ status: 400, headers, json: { error: 'Choose the administrator, moderator or user role' } });
      const member = state.members.find(item => item.node_id === roleMatch[1]);
      if (member) { member.permissions = permissions; member.is_admin = permissions.includes('admin'); }
      const assignment = branches.group.parent.assignments.find(item => item.management_pubkey === `${roleMatch[1]}-key`);
      if (assignment) assignment.permissions = permissions;
      return route.fulfill({ headers, json: member || {} });
    }
    const move = path.match(/\/tree\/([^/]+)\/move$/);
    if (move) {
      if (fixture.rejectWrites) return route.fulfill({ status: 403, headers, json: { error: 'You do not have permission to add to that group' } });
      const [, id] = move;
      const destination = String(body?.parent_id);
      const from = Object.values(branches).find(branch => branch.children.some(child => child.id === id));
      const moved = from?.children.find(child => child.id === id);
      if (!moved || !branches[destination]) return route.fulfill({ status: 404, headers, json: { error: 'That node is outside your group' } });
      from!.children = from!.children.filter(child => child.id !== id);
      moved.parent_id = destination;
      branches[destination].children.push(moved);
      if (branches[id]) branches[id].parent.parent_id = destination;
      return route.fulfill({ headers, json: { node_id: id, parent_id: destination } });
    }
    const mutation = path.match(/\/tree\/([^/]+)\/(groups|rename|permissions)$/);
    if (mutation) {
      if (fixture.rejectWrites) return route.fulfill({ status: 403, headers, json: { error: 'This group cannot be changed.' } });
      const [, id, action] = mutation;
      const branch = branches[id];
      if (action === 'groups') {
        const child = entry(`created-${calls.length}`, String(body?.name), 'group', id);
        branch.children.push(child); branches[child.id] = { parent: child, children: [] };
        return route.fulfill({ headers, json: { node_id: child.id } });
      }
      if (action === 'rename') branch.parent.name = String(body?.name);
      if (action === 'permissions') {
        const assignment = branch.parent.assignments.find(item => item.management_pubkey === `${body?.member_node_id}-key`);
        if (assignment) assignment.permissions = [...body?.permissions as NexusGrant[], ...(body?.admin ? ['admin' as const] : [])];
      }
      return route.fulfill({ headers, json: {} });
    }
    if (path.includes('/tree')) {
      const id = path.match(/\/tree\/([^/]+)\/children$/)?.[1] || 'group';
      return route.fulfill({ headers, json: fixture.invalidTree ? {} : branches[id] });
    }
    return route.fulfill({ headers, json: state });
  });
  await page.goto('/#/connect/nexus');
  await expect(page.getByRole('heading', { name: 'Account', exact: true })).toBeVisible();
  return fixture;
}

export async function enableNexusMesh(page: Page) {
  await page.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  const dialog = page.getByRole('dialog', { name: 'Enable Mesh' });
  await expect(dialog.getByRole('textbox', { name: 'Device name', exact: true })).toHaveValue('My laptop');
  await dialog.getByRole('button', { name: 'Enable Mesh', exact: true }).click();
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
}
export async function resumedNexusMesh(page: Page) {
  await expect(page.getByRole('button', { name: 'Mesh: My laptop', exact: true })).toBeVisible();
  await expect(page.getByRole('button', { name: 'Enable Mesh', exact: true })).toHaveCount(0);
}
