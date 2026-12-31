import { isNexusGrantList, isOneOf, nexusRequest, subsetOf, type NexusGrant } from './nexus';
import { NEXUS_ROUTES } from './protocol';

export const NEXUS_TREE_KINDS = ['group', 'node'] as const;
export type NexusTreeKind = typeof NEXUS_TREE_KINDS[number];
const isNexusTreeKind = isOneOf(NEXUS_TREE_KINDS);
// lemond's nexus_access::NodeType names. `node_type` stays open: an entry is read for its
// kind, and only an endpoint can hold a role.
export const NEXUS_NODE_TYPE = { root: 'root', customer: 'customer', endpoint: 'endpoint' } as const;
export const NEXUS_TREE_ROOT_ID = 'root';
export interface NexusTreeEntry {
  id: string;
  parent_id: string;
  name: string;
  kind: NexusTreeKind;
  node_type: string;
  tunnel_ip: string;
  is_inference: boolean;
  management_pubkey: string;
  permissions: NexusGrant[];
  can_add_group: boolean;
  can_rename: boolean;
  can_manage: boolean;
  access_known: boolean;
  assignments: { management_pubkey: string; permissions: NexusGrant[] }[];
}
const TREE_ENTRY_FLAGS = subsetOf<keyof NexusTreeEntry>()(['can_add_group', 'can_rename', 'can_manage', 'access_known'] as const);
const INVALID_GROUP_DATA = 'The server returned invalid group data. Update the server and try again.';
// Keys arrive as `ed25519:` prefixed base64url or as plain base64; both name the same key.
const KEY_ALGORITHM_PREFIX = /^ed25519:/;

export interface NexusTreeBranch { parent: NexusTreeEntry; children: NexusTreeEntry[] }
export type NexusTreeBranches = Record<string, NexusTreeBranch>;
export interface NexusTreeRow { entry: NexusTreeEntry; depth: number; position: number; siblings: number; ancestorLines: boolean[] }

export function nexusKeysEqual(left: string, right: string): boolean {
  const canonical = (key: string) => key.replace(KEY_ALGORITHM_PREFIX, '').replace(/-/g, '+').replace(/_/g, '/').replace(/=+$/, '');
  return Boolean(canonical(left)) && canonical(left) === canonical(right);
}

export function visibleTreeRows(root: NexusTreeEntry, branches: NexusTreeBranches, expanded: ReadonlySet<string>): NexusTreeRow[] {
  const rows: NexusTreeRow[] = [];
  const seen = new Set<string>();
  const pending: NexusTreeRow[] = [{ entry: root, depth: 1, position: 1, siblings: 1, ancestorLines: [] }];
  while (pending.length) {
    const row = pending.pop()!;
    if (seen.has(row.entry.id)) continue;
    seen.add(row.entry.id);
    rows.push(row);
    if (row.entry.kind !== 'group' || !expanded.has(row.entry.id)) continue;
    const childIds = new Set<string>();
    const children = (branches[row.entry.id]?.children || []).filter(child => {
      if (child.parent_id !== row.entry.id || seen.has(child.id) || childIds.has(child.id)) return false;
      childIds.add(child.id);
      return true;
    });
    const ancestorLines = row.depth > 1 ? [...row.ancestorLines, row.position < row.siblings] : [];
    for (let i = children.length - 1; i >= 0; i -= 1) {
      pending.push({ entry: children[i], depth: row.depth + 1, position: i + 1, siblings: children.length, ancestorLines });
    }
  }
  return rows;
}

export function treeBreadcrumbs(entry: NexusTreeEntry, entries: ReadonlyMap<string, NexusTreeEntry>): NexusTreeEntry[] {
  const path: NexusTreeEntry[] = [];
  const seen = new Set<string>();
  let current: NexusTreeEntry | undefined = entry;
  while (current && !seen.has(current.id)) {
    seen.add(current.id);
    path.unshift(current);
    current = entries.get(current.parent_id);
  }
  return path;
}

export function readNexusTreeBranch(value: unknown): NexusTreeBranch {
  const branch = value as NexusTreeBranch | null;
  const entryValid = (entry: NexusTreeEntry | undefined) => entry && typeof entry.id === 'string' && Boolean(entry.id)
    && typeof entry.parent_id === 'string' && typeof entry.name === 'string' && isNexusTreeKind(entry.kind)
    && isNexusGrantList(entry.permissions)
    && Array.isArray(entry.assignments) && entry.assignments.every(assignment => assignment && typeof assignment.management_pubkey === 'string'
      && isNexusGrantList(assignment.permissions))
    && typeof entry.node_type === 'string' && typeof entry.management_pubkey === 'string'
    && typeof entry.tunnel_ip === 'string' && typeof entry.is_inference === 'boolean'
    && TREE_ENTRY_FLAGS.every(key => typeof entry[key] === 'boolean');
  if (!branch || !entryValid(branch.parent) || branch.parent.kind !== 'group' || !Array.isArray(branch.children)
    || branch.children.some(entry => !entryValid(entry) || entry.parent_id !== branch.parent.id)) {
    throw new Error(INVALID_GROUP_DATA);
  }
  return branch;
}
export const getNexusTreeBranch = async (id?: string) => readNexusTreeBranch(await nexusRequest(id ? NEXUS_ROUTES.treeChildren(id) : NEXUS_ROUTES.tree));
export const createNexusGroup = (id: string, name: string) => nexusRequest<{ node_id: string }>(NEXUS_ROUTES.treeGroups(id), { name });
export const renameNexusGroup = (id: string, name: string) => nexusRequest(NEXUS_ROUTES.treeRename(id), { name });
export const moveNexusNode = (id: string, parentId: string) => nexusRequest(NEXUS_ROUTES.treeMove(id), { parent_id: parentId });
export const saveNexusGroupPermissions = (id: string, memberId: string, admin: boolean, permissions: readonly NexusGrant[]) =>
  nexusRequest<NexusTreeBranch>(NEXUS_ROUTES.treePermissions(id), { member_node_id: memberId, admin, permissions });
