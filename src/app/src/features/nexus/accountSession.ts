import type { NexusAccount, NexusDevice } from './NexusAccountContext';
import {
  acceptNexusInvite, getNexusMemberships, hasNexusPermission, isNexusDesktop, isNexusGrantList, isNexusGroupRole, isNexusMembershipState, isOneOf, isTimeoutError,
  leaveNexusMembership, nexusAccountController, NexusRequestError, nexusRequestAt, normalizeNexusInvitation, prepareNexus, usesNexusDeviceKey,
  NEXUS_INVITE_CODE, NEXUS_INVITE_TOKEN, NEXUS_INVITE_TTL_SEC, NEXUS_NAME_MAX_BYTES, nexusNameTooLong,
  type NexusDevice as NetworkDevice, type NexusInvite, type NexusInviteRole, type NexusJoinMembership, type NexusMembership, type NexusStatus,
} from './nexus';
import { NEXUS_DELETE_CONFIRMATION, NEXUS_ROUTES } from './protocol';
import { isNexusRole } from './routePermissions';

export const NEXUS_AVATAR_MAX_BYTES = 128 * 1024;
export const NEXUS_JOINED_AS_MEMBER = 'This device joined the invited network as a member and keeps its own network.';
const DEFAULT_DEVICE_NAME = 'Lemonade device';
const PNG_DATA_URL = /^data:image\/png;base64,[A-Za-z0-9+/]+={0,2}$/;
const MESSAGES = {
  invitationFormat: 'Enter an 8-digit invitation code or a full invitation token.',
  membershipChanged: 'The account membership changed. Enable Mesh again.',
  inviteRefused: (reason: string) => `The invite was not accepted (${reason}). This device stays in its own network.`,
  inviteRefusedUnexplained: 'The invite was not accepted. This device stays in its own network.',
  invitePending: 'The invite is waiting for the network to confirm it. This device stays in its own network and joins the invited one as a member once confirmed.',
  invalidAvatar: 'The mesh returned invalid profile image data.',
  unverifiedAccount: 'The server did not return a verified account. Update the server and try again.',
  accountChanged: 'The account on this device changed. Enable Mesh again.',
  unverifiedPermissions: 'Account permissions could not be verified. Try again.',
  connectionChanged: 'The server connection changed. Close this dialog and enable Mesh again.',
  remoteSetup: 'Set up this server through its local controller or SSH forwarding. After setup, manage it through the authenticated Nexus mesh.',
  notDisconnected: 'The device did not disconnect. Try again.',
  deviceNameLength: `Enter a device name of up to ${NEXUS_NAME_MAX_BYTES} bytes.`,
  unsupportedServer: 'This server does not include Nexus account support.',
  keyAlreadyRegistered: 'This device already has a registered key. Choose Use this device’s key to continue.',
  noKeyToReturn: 'Create an account or join by invitation before enabling Mesh on this device.',
  invalidMembership: 'The server returned an invalid membership. Refresh and check your networks.',
  invalidMemberships: 'The server returned invalid memberships.',
  leaveUnconfirmed: 'The network did not confirm that this device left. Refresh and try again.',
  deleteUnconfirmed: 'The network did not confirm the deletion. Refresh and try again.',
  invalidInvitation: 'The server returned an invalid invitation. Try again.',
  avatarReadOnly: 'Profile images cannot be changed on this account right now.',
  foundServerNoNexus: (name: string) => `${name} runs a Lemonade without network support. Update it, or enter the code there.`,
  foundServerPasskey: (name: string) => `${name} unlocks with a passkey, so the code has to be entered on that device.`,
  foundServerRefused: 'The invite was not accepted.',
  avatarUnconfirmed: 'The mesh did not confirm the profile image change. Try again.',
} as const;

export const NEXUS_AVATAR_STATES = ['ready', 'unsupported', 'unavailable'] as const;
export type NexusAvatarStateName = typeof NEXUS_AVATAR_STATES[number];
export type NexusAvatarState = { state: 'ready'; image: string | null; revision: number; can_write: boolean; pending?: boolean }
  | { state: Exclude<NexusAvatarStateName, 'ready'> };
export type NexusAvatarReady = Extract<NexusAvatarState, { state: 'ready' }>;
export const NEXUS_DEVICE_KINDS = ['computer', 'phone'] as const;
export type NexusDeviceKind = typeof NEXUS_DEVICE_KINDS[number];
export const NEXUS_SIGN_IN_ACTIONS = ['create', 'join', 'return'] as const;
export type NexusSignInAction = typeof NEXUS_SIGN_IN_ACTIONS[number];
// lemond's answer to account/delete: `pending` means Tier 1 has not committed it yet and the
// device stays signed in; `deleted` means lemond removed the local account too.
export const NEXUS_DELETE_RESULTS = ['deleted', 'pending'] as const;
export type NexusDeleteResult = typeof NEXUS_DELETE_RESULTS[number];
const isNexusDeleteResult = isOneOf(NEXUS_DELETE_RESULTS);
// A device-key server that is enabled but whose mesh is not up yet; the caller asks again later.
export const NEXUS_RESUME_STARTING = 'starting';
export interface VerifiedNexusAccount {
  account: NexusAccount;
  devices: readonly NexusDevice[];
  memberId: string;
  deviceNodeId: string;
  source: string;
  canInvite: boolean;
  avatar: NexusAvatarState;
}
export interface NexusAccountInspection { status: NexusStatus; source: string; local: boolean; desktop: boolean; ready: boolean }
export interface NexusSignInInput {
  action: NexusSignInAction;
  deviceName: string;
  source: string;
  invitation?: string;
}
// What inviting a Lemonade server found on this network did (#1221). `joined` false keeps the
// code, so it can still be entered on that device.
export interface FoundServerInvite { joined: boolean; code: string; expiresAt: number; membership?: NexusJoinMembership; error?: string }
export interface NexusAccountService {
  disconnect: (session: VerifiedNexusAccount) => Promise<void>;
  inspect: () => Promise<NexusAccountInspection>;
  // `undefined`: nothing to resume from this page.
  resume: () => Promise<VerifiedNexusAccount | typeof NEXUS_RESUME_STARTING | undefined>;
  signIn: (input: NexusSignInInput) => Promise<VerifiedNexusAccount>;
  refresh: (session: VerifiedNexusAccount) => Promise<VerifiedNexusAccount>;
  invite: (session: VerifiedNexusAccount, role?: NexusInviteRole) => Promise<NexusInvite>;
  // Invites a server found on this network and joins it from here: the invite is made on this
  // device, then the other lemond is set up and joins with the code, as Join by invitation would.
  inviteFoundServer: (session: VerifiedNexusAccount, endpoint: string, deviceName: string) => Promise<FoundServerInvite>;
  joinNetwork: (session: VerifiedNexusAccount, invitation: string) => Promise<NexusJoinMembership>;
  memberships: (session: VerifiedNexusAccount) => Promise<NexusMembership[]>;
  leaveNetwork: (session: VerifiedNexusAccount, groupId: string) => Promise<void>;
  deleteAccount: (session: VerifiedNexusAccount) => Promise<NexusDeleteResult>;
  setAvatar: (session: VerifiedNexusAccount, image: string | null) => Promise<NexusAvatarReady>;
}
export function nexusJoinNotice(membership: NexusJoinMembership | undefined): { message: string; error: boolean } | undefined {
  if (!membership) return undefined;
  if (membership.status === 'refused') {
    const reason = membership.error?.trim();
    return { error: true, message: reason ? MESSAGES.inviteRefused(reason) : MESSAGES.inviteRefusedUnexplained };
  }
  if (membership.status === 'pending') return { error: false, message: MESSAGES.invitePending };
  return { error: false, message: NEXUS_JOINED_AS_MEMBER };
}
export interface NexusFailureNotice { message: string; detail?: string }
const INVITE_FAILURES: readonly (readonly [RegExp, string])[] = [
  [/group no longer exists/i, 'The device that created this invitation is no longer in a network. Create a new invitation on a device that is in the mesh.'],
  [/invalid or expired link token|link token.*\b(?:expired|invalid|spent|unknown)\b|\b(?:expired|invalid|spent|unknown)\b.*link token/i, 'This code is wrong, already used, or older than 10 minutes. Create a new invitation.'],
  [/could not establish connection|connection error|unreachable/i, 'Could not reach the Nexus servers. Check the network and try again.'],
  [/not allowed|permission|forbidden/i, 'The inviting device may not add devices. Ask an administrator of the network for an invitation.'],
];
const INVITE_FORBIDDEN = INVITE_FAILURES[3];
// Server and SDK invitation failures are terse.
export function nexusInviteFailure(error: unknown): NexusFailureNotice {
  const detail = error instanceof Error ? error.message : String(error);
  const known = INVITE_FAILURES.find(([pattern]) => pattern.test(detail))
    ?? (error instanceof NexusRequestError && error.status === 403 ? INVITE_FORBIDDEN : undefined);
  return known ? { message: known[1], detail } : { message: detail };
}

export function verifyAvatarReply(value: unknown): NexusAvatarState {
  const reply = value as Partial<NexusAvatarState & { image: string | null; revision: number; can_write: boolean; pending?: boolean }> | null;
  if (!reply || reply.state === 'unsupported') return { state: 'unsupported' };
  if (reply.state === 'unavailable') return { state: 'unavailable' };
  if (reply.state !== 'ready' || !Number.isSafeInteger(reply.revision) || reply.revision! < 0 || typeof reply.can_write !== 'boolean'
    || (reply.pending !== undefined && (typeof reply.pending !== 'boolean' || (reply.pending && reply.image !== null)))
    || (reply.image !== null && (typeof reply.image !== 'string' || reply.image.length > NEXUS_AVATAR_MAX_BYTES
      || !PNG_DATA_URL.test(reply.image)))) {
    throw new Error(MESSAGES.invalidAvatar);
  }
  return reply as NexusAvatarReady;
}

interface AccountReply { id: string; member_id: string; device_node_id: string; role: NonNullable<NexusAccount['role']>; devices: NetworkDevice[]; avatar?: unknown }
// lemond reports no account name. `expectedId` is the account of a running session: lemond
// replaces the device key, and with it the account, when the network revokes it, so a
// changed id ends that session.
export function verifyAccountReply(value: unknown, source: string, expectedId?: string, fallbackName = ''): VerifiedNexusAccount {
  const reply = value as AccountReply | null;
  if (!reply || typeof reply.id !== 'string' || !reply.id || typeof reply.member_id !== 'string' || !reply.member_id
    || typeof reply.device_node_id !== 'string' || !reply.device_node_id || !isNexusRole(reply.role) || !Array.isArray(reply.devices)) {
    throw new Error(MESSAGES.unverifiedAccount);
  }
  if (expectedId && reply.id !== expectedId) throw new Error(MESSAGES.accountChanged);
  const self = reply.devices.find(device => device?.node_id === reply.device_node_id);
  if (!self || self.permissions_known !== true || (reply.role === 'admin') !== (self.is_admin === true)) {
    throw new Error(MESSAGES.unverifiedPermissions);
  }
  const devices: NexusDevice[] = reply.devices.filter(device => device && typeof device.node_id === 'string' && typeof device.device_name === 'string').map(device => ({
    id: device.node_id, name: device.device_name, kind: 'computer',
    current: device.node_id === reply.device_node_id, connected: device.is_online === true,
  }));
  let avatar: NexusAvatarState;
  try { avatar = verifyAvatarReply(reply.avatar); } catch { avatar = { state: 'unavailable' }; }
  const deviceName = [self.device_name, fallbackName].map(name => (typeof name === 'string' ? name : '').trim()).find(boundedName) || DEFAULT_DEVICE_NAME;
  return { account: { id: reply.id, deviceName, role: reply.role, avatarUrl: avatar.state === 'ready' ? avatar.image ?? undefined : undefined },
    devices, memberId: reply.member_id, deviceNodeId: reply.device_node_id, source, avatar,
    canInvite: hasNexusPermission(self.permissions, 'add_child') };
}

export const validNexusInvitation = (value: string) => {
  const code = normalizeNexusInvitation(value);
  return NEXUS_INVITE_CODE.test(code) || NEXUS_INVITE_TOKEN.test(code);
};
const boundedName = (name: string) => Boolean(name.trim()) && !nexusNameTooLong(name);

export function createNexusAccountService(dependencies: {
  controller: typeof nexusAccountController; desktop: typeof isNexusDesktop; prepare: typeof prepareNexus; requestAt?: typeof nexusRequestAt;
} = { controller: nexusAccountController, desktop: isNexusDesktop, prepare: prepareNexus, requestAt: nexusRequestAt }): NexusAccountService {
  const currentController = async (source: string) => {
    const controller = await dependencies.controller();
    if (controller.source !== source) throw new Error(MESSAGES.connectionChanged);
    return controller;
  };
  const requireController = async (source: string) => {
    const controller = await currentController(source);
    if (!controller.local) throw new Error(MESSAGES.remoteSetup);
    const status = await controller.request<NexusStatus>(NEXUS_ROUTES.status);
    return { ...controller, status };
  };
  const service: NexusAccountService = {
    async disconnect(session) {
      const controller = await requireController(session.source);
      const status = await controller.request<{ locked: boolean; mesh_up: boolean }>(NEXUS_ROUTES.lock, {});
      if (!status.locked || status.mesh_up) throw new Error(MESSAGES.notDisconnected);
    },
    async inspect() {
      const controller = await dependencies.controller();
      const status = await controller.request<NexusStatus>(NEXUS_ROUTES.status);
      return { status, source: controller.source, local: controller.local, desktop: dependencies.desktop(), ready: controller.local };
    },
    async resume() {
      const controller = await dependencies.controller();
      if (!controller.local) return undefined;
      const status = await controller.request<NexusStatus>(NEXUS_ROUTES.status);
      if (!status.available || !status.enabled) return undefined;
      // While startup recovery is pending, lemond has not built a Session yet so
      // identity_source and unlock may both be absent; keep polling until it finishes.
      if (!status.identity_source && !status.unlock && (status.locked || !status.mesh_up)) return NEXUS_RESUME_STARTING;
      // A passkey device verifies its user when Mesh is enabled; a device key has nothing
      // to verify, so a server that is set up, unlocked and on its mesh is simply picked up.
      if (!usesNexusDeviceKey(status)) return undefined;
      // lemond unlocks a device key and joins by itself after it starts, so a locked or
      // still-joining mesh is asked again rather than given up on.
      if (status.locked || !status.mesh_up) return NEXUS_RESUME_STARTING;
      const session = verifyAccountReply(await controller.request(NEXUS_ROUTES.account), controller.source, undefined, status.device_name || '');
      await currentController(controller.source);
      return session;
    },
    async signIn(input) {
      if (!boundedName(input.deviceName)) throw new Error(MESSAGES.deviceNameLength);
      if (input.action === 'join' && !validNexusInvitation(input.invitation || '')) throw new Error(MESSAGES.invitationFormat);
      const controller = await requireController(input.source);
      const { status } = controller;
      if (!status.available) throw new Error(MESSAGES.unsupportedServer);
      let prepared: NexusStatus | undefined;
      await dependencies.prepare(input.deviceName.trim(), input.action === 'join', controller.request, current => {
        prepared = current;
        if (input.action === 'create' && current.registered && current.has_network !== false) throw new Error(MESSAGES.keyAlreadyRegistered);
        if (input.action === 'return' && !current.registered) throw new Error(MESSAGES.noKeyToReturn);
      }, dependencies.desktop());
      if (input.action === 'join') {
        const code = normalizeNexusInvitation(input.invitation!);
        if (prepared?.mesh_up) await acceptNexusInvite(code, controller.request);
        else await controller.request(NEXUS_ROUTES.join, { code });
      }
      const session = verifyAccountReply(await controller.request(NEXUS_ROUTES.account), controller.source, undefined, input.deviceName);
      await currentController(input.source);
      return session;
    },
    async joinNetwork(session, invitation) {
      if (!validNexusInvitation(invitation)) throw new Error(MESSAGES.invitationFormat);
      const controller = await requireController(session.source);
      const reply = await acceptNexusInvite(invitation, controller.request);
      const status = reply?.status ?? 'member';
      if (!isNexusMembershipState(status)) throw new Error(MESSAGES.invalidMembership);
      return { status, group_id: typeof reply.group_id === 'string' ? reply.group_id : undefined, ...(typeof reply.error === 'string' ? { error: reply.error } : {}) };
    },
    async memberships(session) {
      const controller = await requireController(session.source);
      const reply = await getNexusMemberships(controller.request);
      if (!reply || !Array.isArray(reply.memberships)) throw new Error(MESSAGES.invalidMemberships);
      return reply.memberships.filter(group => group && typeof group.node_id === 'string' && isNexusGroupRole(group.role)
          && (group.permissions === undefined || isNexusGrantList(group.permissions)))
        .map(group => ({ ...group, hostname: typeof group.hostname === 'string' ? group.hostname : '', permissions: group.permissions ?? [] }));
    },
    async leaveNetwork(session, groupId) {
      const controller = await requireController(session.source);
      const reply = await leaveNexusMembership(groupId, controller.request);
      if (!reply?.left) throw new Error(MESSAGES.leaveUnconfirmed);
    },
    async deleteAccount(session) {
      const controller = await requireController(session.source);
      const reply = await controller.request<{ status?: string }>(NEXUS_ROUTES.accountDelete, {
        account_id: session.account.id, member_id: session.memberId, device_node_id: session.deviceNodeId, confirm: NEXUS_DELETE_CONFIRMATION,
      });
      const result = reply?.status;
      if (!isNexusDeleteResult(result)) throw new Error(MESSAGES.deleteUnconfirmed);
      return result;
    },
    async refresh(session) {
      const controller = await requireController(session.source);
      const next = verifyAccountReply(await controller.request(NEXUS_ROUTES.account), session.source, session.account.id, session.account.deviceName);
      if (next.memberId !== session.memberId || next.deviceNodeId !== session.deviceNodeId) throw new Error(MESSAGES.membershipChanged);
      if (next.avatar.state === 'unavailable') next.account.avatarUrl = session.account.avatarUrl;
      return next;
    },
    async invite(session, role) {
      const controller = await requireController(session.source);
      const current = verifyAccountReply(await controller.request(NEXUS_ROUTES.account), session.source, session.account.id, session.account.deviceName);
      if (current.memberId !== session.memberId || current.deviceNodeId !== session.deviceNodeId) throw new Error(MESSAGES.membershipChanged);
      const invite = await controller.request<NexusInvite>(NEXUS_ROUTES.invites, { ttl_sec: NEXUS_INVITE_TTL_SEC, ...(role ? { role } : {}) });
      if (!invite || !validNexusInvitation(invite.code || invite.link_token || '') || !Number.isFinite(invite.expires_at)) {
        throw new Error(MESSAGES.invalidInvitation);
      }
      return invite;
    },
    async inviteFoundServer(session, endpoint, deviceName) {
      const invite = await service.invite(session);
      const code = (invite.code || invite.link_token).trim();
      const request = (dependencies.requestAt ?? nexusRequestAt)(endpoint);
      try {
        let status: NexusStatus;
        try { status = await request<NexusStatus>(NEXUS_ROUTES.status); }
        catch { throw new Error(MESSAGES.foundServerNoNexus(deviceName)); }
        if (!status.available) throw new Error(MESSAGES.foundServerNoNexus(deviceName));
        if (status.registered && !usesNexusDeviceKey(status)) throw new Error(MESSAGES.foundServerPasskey(deviceName));
        let prepared: NexusStatus | undefined;
        await dependencies.prepare(deviceName.trim(), true, request, current => { prepared = current; }, dependencies.desktop());
        if (prepared?.mesh_up) {
          const reply = await acceptNexusInvite(code, request);
          const joinStatus = reply?.status === 'pending' || reply?.status === 'refused' ? reply.status : 'member';
          const membership: NexusJoinMembership = { status: joinStatus, ...(reply?.group_id ? { group_id: reply.group_id } : {}), ...(reply?.error ? { error: reply.error } : {}) };
          if (joinStatus === 'refused') return { joined: false, code, expiresAt: invite.expires_at, membership, error: reply?.error || MESSAGES.foundServerRefused };
          return { joined: true, code, expiresAt: invite.expires_at, membership };
        }
        await request(NEXUS_ROUTES.join, { code });
        return { joined: true, code, expiresAt: invite.expires_at };
      } catch (error) {
        return { joined: false, code, expiresAt: invite.expires_at, error: error instanceof Error ? error.message : String(error) };
      }
    },
    async setAvatar(session, image) {
      if (session.avatar.state !== 'ready' || !session.avatar.can_write) throw new Error(MESSAGES.avatarReadOnly);
      const controller = await requireController(session.source);
      const next = verifyAvatarReply(await controller.request(NEXUS_ROUTES.accountAvatar, {
        account_id: session.account.id, member_id: session.memberId, device_node_id: session.deviceNodeId,
        revision: session.avatar.revision, image,
      }));
      await currentController(session.source);
      if (next.state !== 'ready' || next.revision <= session.avatar.revision) throw new Error(MESSAGES.avatarUnconfirmed);
      return next;
    },
  };
  return service;
}

export const nexusAccountService = createNexusAccountService();

export const NEXUS_RESUME_RETRY_MS = 5000;
export function nexusErrorIsTransient(error: unknown): boolean {
  return (error instanceof NexusRequestError && (error.retryable || error.status === 429 || error.status >= 500))
    || error instanceof TypeError || isTimeoutError(error);
}
// After an update the installer starts lemond and opens the page together, so the page
// often loads before lemond answers or has joined its mesh. Asks until the account is
// verified, lemond has nothing to resume, or the returned function stops it.
export function resumeNexusAccount(service: Pick<NexusAccountService, 'resume'>, onFound: (found: VerifiedNexusAccount) => void,
  retryMs = NEXUS_RESUME_RETRY_MS): () => void {
  let stopped = false;
  let timer: ReturnType<typeof setTimeout> | undefined;
  function again() { if (!stopped) timer = setTimeout(attempt, retryMs); }
  function attempt() {
    void service.resume().then(found => {
      if (stopped) return;
      if (found === NEXUS_RESUME_STARTING) again();
      else if (found) onFound(found);
    }).catch(error => { if (nexusErrorIsTransient(error)) again(); });
  }
  attempt();
  return () => { stopped = true; clearTimeout(timer); };
}
