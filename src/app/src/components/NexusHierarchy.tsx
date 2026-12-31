import React, { useEffect, useId, useMemo, useRef, useState } from 'react';
import { friendlyErrorMessage } from '../api';
import { useI18n } from '../i18n';
import {
  NEXUS_EMPTY_VALUE, NEXUS_GROUP_PERMISSIONS, NEXUS_NAME_MAX_BYTES, NEXUS_SERVICE_PERMISSIONS, getNexusDeviceAccess, isAbortError, isNexusMemberRole, isTimeoutError,
  nexusNameTooLong, nexusConnectionLabel, nexusDeviceOnline, setNexusDeviceAccess, setNexusMemberRole,
  type NexusAccessEntry, type NexusDeviceAccess, type NexusGrant, type NexusMemberRole, type NexusStatus,
} from '../features/nexus/nexus';
import {
  NEXUS_NODE_TYPE, NEXUS_TREE_ROOT_ID, createNexusGroup, getNexusTreeBranch, moveNexusNode, renameNexusGroup, saveNexusGroupPermissions,
  nexusKeysEqual, treeBreadcrumbs, visibleTreeRows, type NexusTreeBranches, type NexusTreeEntry,
} from '../features/nexus/tree';
import { Icon } from './Icon';
import { NexusConnectionBadge } from './NexusConnectionBadge';
import { NexusDeviceStatus, nexusDeviceStatusLabel } from './NexusDeviceStatus';
import { WorkspaceActionButton } from './WorkspacePanels';

export const nexusTreeService = {
  load: getNexusTreeBranch, create: createNexusGroup, rename: renameNexusGroup, permissions: saveNexusGroupPermissions,
  move: moveNexusNode, access: getNexusDeviceAccess, setAccess: setNexusDeviceAccess, role: setNexusMemberRole,
};

// The root branch loads without an id; its loading and error state is keyed by this name.
const ROOT_BRANCH_KEY = 'root';
const TREE_ITEM_SELECTOR = '[role="treeitem"]';
const PATH_SEPARATOR = ' / ';
const DETAIL_SEPARATOR = ' · ';
const GROUP_EDITORS = ['create', 'rename', 'permissions'] as const;
type GroupEditor = typeof GROUP_EDITORS[number];
// A request that ended before the server answered; the change may or may not have been saved.
const isInterruptedRequest = (error: unknown) => error instanceof TypeError || isTimeoutError(error) || isAbortError(error);

export function NexusHierarchy({ status, advanced, service = nexusTreeService }: {
  status: NexusStatus;
  advanced: boolean;
  service?: typeof nexusTreeService;
}) {
  const { t } = useI18n();
  const [branches, setBranches] = useState<NexusTreeBranches>({});
  const [rootId, setRootId] = useState('');
  const [selectedId, setSelectedId] = useState('');
  const [expanded, setExpanded] = useState(new Set<string>());
  const [loading, setLoading] = useState(new Set<string>());
  const [errors, setErrors] = useState<Record<string, string>>({});
  const [query, setQuery] = useState('');
  const [notice, setNotice] = useState('');
  const generation = useRef(0);
  const inFlight = useRef(new Set<string>());
  const treeRef = useRef<HTMLDivElement>(null);
  const searchRef = useRef<HTMLInputElement>(null);
  const searchId = useId();

  const load = async (id?: string, reset = false) => {
    const key = id || ROOT_BRANCH_KEY;
    if (inFlight.current.has(key)) return;
    const request = generation.current;
    inFlight.current.add(key);
    setLoading(current => new Set(current).add(key));
    setErrors(current => { const next = { ...current }; delete next[key]; return next; });
    try {
      const branch = await service.load(id);
      if (request !== generation.current) return;
      setBranches(current => ({ ...(reset ? {} : current), [branch.parent.id]: branch }));
      if (!id) {
        setRootId(branch.parent.id);
        setSelectedId(current => reset || !current ? branch.parent.id : current);
        setExpanded(current => reset ? new Set([branch.parent.id]) : new Set(current).add(branch.parent.id));
      }
    } catch (error) {
      if (request === generation.current) setErrors(current => ({ ...current, [key]: friendlyErrorMessage(error) }));
    } finally {
      if (request === generation.current) {
        inFlight.current.delete(key);
        setLoading(current => { const next = new Set(current); next.delete(key); return next; });
      }
    }
  };

  useEffect(() => {
    generation.current += 1;
    inFlight.current = new Set();
    setBranches({}); setRootId(''); setSelectedId(''); setExpanded(new Set()); setLoading(new Set()); setErrors({}); setQuery(''); setNotice('');
    void load();
    return () => { generation.current += 1; };
  }, [status.group_node_id, status.node_id, service]);

  const entries = useMemo(() => {
    const index = new Map<string, NexusTreeEntry>();
    Object.values(branches).forEach(branch => branch.children.forEach(child => index.set(child.id, child)));
    Object.values(branches).forEach(branch => index.set(branch.parent.id, branch.parent));
    return index;
  }, [branches]);
  const root = entries.get(rootId);
  const selected = entries.get(selectedId) || root;
  const rows = root ? visibleTreeRows(root, branches, expanded) : [];
  const name = (entry: NexusTreeEntry) => entry.name || (entry.kind === 'group' ? t('Unnamed group') : t('Unnamed device'));
  const select = (entry: NexusTreeEntry) => {
    setSelectedId(entry.id); setNotice('');
    if (entry.kind === 'group' && !branches[entry.id]) void load(entry.id);
  };
  const toggle = (entry: NexusTreeEntry) => {
    setSelectedId(entry.id);
    setExpanded(current => { const next = new Set(current); if (!next.delete(entry.id)) next.add(entry.id); return next; });
    if (!branches[entry.id]) void load(entry.id);
  };
  const focusRow = (id: string) => {
    setSelectedId(id);
    Array.from(treeRef.current?.querySelectorAll<HTMLElement>(TREE_ITEM_SELECTOR) || []).find(element => element.dataset.nodeId === id)?.focus();
  };
  const keyDown = (event: React.KeyboardEvent, entry: NexusTreeEntry, index: number) => {
    let target: string | undefined;
    switch (event.key) {
      case 'ArrowDown': target = rows[Math.min(index + 1, rows.length - 1)]?.entry.id; break;
      case 'ArrowUp': target = rows[Math.max(0, index - 1)]?.entry.id; break;
      case 'Home': target = rows[0]?.entry.id; break;
      case 'End': target = rows.at(-1)?.entry.id; break;
      case 'ArrowRight':
        if (entry.kind === 'group') {
          if (!expanded.has(entry.id)) toggle(entry);
          else target = branches[entry.id]?.children[0]?.id;
        }
        break;
      case 'ArrowLeft':
        if (entry.kind === 'group' && expanded.has(entry.id)) toggle(entry);
        else target = entry.parent_id;
        break;
      case 'Enter': case ' ': select(entry); if (entry.kind === 'group') toggle(entry); break;
      default: return;
    }
    event.preventDefault();
    if (target && entries.has(target)) { select(entries.get(target)!); focusRow(target); }
  };
  const searchResults = query.trim() ? [...entries.values()].filter(entry => name(entry).toLocaleLowerCase().includes(query.trim().toLocaleLowerCase())) : null;
  const compactGroup = selected?.kind === 'group' ? selected : entries.get(selected?.parent_id || '') || root;
  const compactChildren = compactGroup ? branches[compactGroup.id]?.children || [] : [];
  const online = (entry: NexusTreeEntry) => nexusDeviceOnline(status, entry.id);
  const childCounts = (id: string) => {
    const children = branches[id].children;
    const groups = children.filter(child => child.kind === 'group').length;
    const nodes = children.filter(child => child.kind === 'node').length;
    return <div className="nexus-tree-counts"><span>{groups === 1 ? t('1 group') : t('{count} groups', { count: groups })}</span><span>{nodes === 1 ? t('1 node') : t('{count} nodes', { count: nodes })}</span></div>;
  };
  const deviceDescription = (entry: NexusTreeEntry) => {
    const connection = nexusConnectionLabel(status, entry.id);
    return [t(nexusDeviceStatusLabel(online(entry))), connection && t(connection)].filter(Boolean).join(DETAIL_SEPARATOR);
  };

  return <section className="nexus-hierarchy" aria-label={t('Groups and nodes')}>
    <div className="nexus-hierarchy__toolbar">
      <strong>{advanced ? t('Groups and nodes') : t('Connected network')}</strong>
      <WorkspaceActionButton icon="rotate-ccw" size="small" disabled={loading.size > 0} onClick={() => { generation.current += 1; inFlight.current = new Set(); void load(undefined, true); }}>{t('Refresh')}</WorkspaceActionButton>
    </div>
    {errors[ROOT_BRANCH_KEY] && <div className="nexus-tree-message" role="alert"><p>{errors[ROOT_BRANCH_KEY]}</p><WorkspaceActionButton onClick={() => void load()}>{t('Retry')}</WorkspaceActionButton></div>}
    {!root && loading.has(ROOT_BRANCH_KEY) && <p className="nexus-tree-message" role="status">{t('Loading groups…')}</p>}
    {root && <>
      <div className="nexus-hierarchy__search">
        <Icon name="search" size={16} /><label className="sr-only" htmlFor={searchId}>{t('Find a group or device')}</label>
        <input ref={searchRef} id={searchId} value={query} placeholder={t('Find a group or device')} onChange={event => setQuery(event.target.value)} />
        {query && <WorkspaceActionButton icon="x" iconOnly size="small" appearance="quiet" aria-label={t('Clear search')} onClick={() => { setQuery(''); searchRef.current?.focus(); }} />}
      </div>
      {searchResults ? <div className="nexus-tree-search-results">
        <p className="nexus-hint">{t('Search covers the groups you have opened.')}</p>
        {searchResults.length ? searchResults.map(entry => <button type="button" key={entry.id} onClick={() => {
          treeBreadcrumbs(entry, entries).forEach(ancestor => setExpanded(current => new Set(current).add(ancestor.id)));
          setQuery(''); select(entry); searchRef.current?.focus();
        }}><Icon name={entry.kind === 'group' ? 'layers' : 'monitor'} size={18} /><span>{name(entry)}<small>{treeBreadcrumbs(entry, entries).map(name).join(PATH_SEPARATOR)}</small></span>{entry.kind === 'node' && <NexusDeviceStatus online={online(entry)} />}<Icon name="chevron-right" size={14} /></button>) : <p>{t('No matching groups or devices.')}</p>}
      </div> : advanced ? <div className="nexus-hierarchy__workspace">
        <div className="nexus-tree-panel">
        <div className="nexus-tree" ref={treeRef} role="tree" aria-label={t('Group hierarchy')}>
          <div className="nexus-tree__rows" role="none" style={{ '--tree-max-depth': rows.reduce((max, row) => Math.max(max, row.depth - 1), 0) } as React.CSSProperties}>
          {rows.map(({ entry, depth, position, siblings, ancestorLines }, index) => <div key={entry.id} role="treeitem" tabIndex={selected?.id === entry.id ? 0 : -1}
            data-node-id={entry.id} aria-label={name(entry)} aria-level={depth} aria-posinset={position} aria-setsize={siblings}
            aria-description={entry.kind === 'node' ? deviceDescription(entry) : undefined}
            aria-selected={selected?.id === entry.id} aria-expanded={entry.kind === 'group' ? expanded.has(entry.id) : undefined}
            className={`nexus-tree__row${selected?.id === entry.id ? ' is-selected' : ''}${rows[index + 1]?.depth > depth ? ' nexus-tree__row--expanded' : ''}`} style={{ '--tree-depth': depth - 1 } as React.CSSProperties}
            onClick={() => select(entry)} onKeyDown={event => keyDown(event, entry, index)}>
            {depth > 1 && <span className="nexus-tree__guides" aria-hidden="true">
              {ancestorLines.map((continues, level) => <span key={level} className={`nexus-tree__guide${continues ? ' nexus-tree__guide--continued' : ''}`} />)}
              <span className={`nexus-tree__guide nexus-tree__guide--branch${position === siblings ? ' nexus-tree__guide--last' : ''}`} />
            </span>}
            {entry.kind === 'group' && <span className="nexus-tree__disclosure" aria-hidden="true" onClick={event => { event.stopPropagation(); toggle(entry); }}>
              <Icon name={expanded.has(entry.id) ? 'chevron-down' : 'chevron-right'} size={16} />
            </span>}
            <span className="nexus-tree__tile">
              <span className="nexus-tree__icon" aria-hidden="true"><Icon name={entry.kind === 'group' ? 'layers' : 'monitor'} size={17} /></span>
              <span className="nexus-tree__name">{name(entry)}</span>
              {loading.has(entry.id) && <span className="nexus-hint">{t('Loading…')}</span>}
              {entry.id === status.node_id && <span className="nexus-tree__you">{t('This device')}</span>}
              {entry.kind === 'node' && <span className="nexus-tree__status"><NexusDeviceStatus online={online(entry)} /><NexusConnectionBadge status={status} nodeId={entry.id} /></span>}
            </span>
          </div>)}
          </div>
        </div>
        </div>
        {selected && <div className="nexus-tree-detail">
          <nav className="nexus-tree-breadcrumbs" aria-label={t('Group path')}>{treeBreadcrumbs(selected, entries).map((entry, index) => <React.Fragment key={entry.id}>
            {index > 0 && <Icon name="chevron-right" size={12} />}<button type="button" onClick={() => select(entry)} aria-current={entry.id === selected.id ? 'location' : undefined}>{name(entry)}</button>
          </React.Fragment>)}</nav>
          <div className="nexus-tree-detail__heading"><span className="nexus-tree-detail__icon"><Icon name={selected.kind === 'group' ? 'layers' : 'monitor'} size={23} /></span><div><h4>{name(selected)}</h4><p>{selected.kind === 'group' ? t('Group') : selected.is_inference ? t('Lemonade server') : t('Device node')}</p></div></div>
          {selected.kind === 'group' ? <>
            {loading.has(selected.id) && <p role="status">{t('Loading group…')}</p>}
            {errors[selected.id] && <div role="alert"><p className="nexus-error">{errors[selected.id]}</p><WorkspaceActionButton size="small" onClick={() => void load(selected.id)}>{t('Retry')}</WorkspaceActionButton></div>}
            {branches[selected.id] && childCounts(selected.id)}
            <GroupManagement key={selected.id} entry={selected} entries={entries} selfId={status.node_id} service={service} onSaved={async (message, movedTo) => {
              await load(selected.id); if (branches[selected.parent_id]) await load(selected.parent_id);
              if (movedTo) { await load(movedTo); setExpanded(current => new Set(current).add(movedTo)); }
              setExpanded(current => new Set(current).add(selected.id)); setNotice(message);
            }} />
          </> : <dl className="nexus-tree-facts"><div><dt>{t('Status')}</dt><dd><NexusDeviceStatus online={online(selected)} /></dd></div><div><dt>{t('Connection')}</dt><dd>{selected.id === status.node_id ? t('This device') : nexusConnectionLabel(status, selected.id) ? <NexusConnectionBadge status={status} nodeId={selected.id} /> : online(selected) === false ? t('Not connected') : t('Unknown')}</dd></div><div><dt>{t('Mesh address')}</dt><dd>{selected.tunnel_ip || t('Not connected')}</dd></div></dl>}
          {selected.kind === 'node' && <DeviceManagement key={selected.id} entry={selected} entries={entries} status={status} service={service} onSaved={async (message, movedTo) => {
            if (branches[selected.parent_id]) await load(selected.parent_id);
            if (movedTo) { await load(movedTo); setExpanded(current => new Set(current).add(movedTo)); }
            setNotice(message);
          }} />}
          <details className="nexus-tree-identifiers"><summary><Icon name="chevron-right" size={14} /><span>{t('Technical details')}</span></summary><dl className="nexus-tree-facts"><div><dt>{t('Node ID')}</dt><dd>{selected.id}</dd></div><div><dt>{t('Parent group')}</dt><dd>{selected.parent_id || NEXUS_EMPTY_VALUE}</dd></div></dl></details>
          {notice && <p className="nexus-tree-notice" role="status">{notice}</p>}
        </div>}
      </div> : <div className="nexus-compact">
        {compactGroup && <nav className="nexus-tree-breadcrumbs" aria-label={t('Group path')}>{treeBreadcrumbs(compactGroup, entries).map(entry => <button key={entry.id} type="button" onClick={() => select(entry)} aria-current={entry.id === compactGroup.id ? 'location' : undefined}>{name(entry)}</button>)}</nav>}
        {compactGroup && errors[compactGroup.id] && <p className="nexus-error" role="alert">{errors[compactGroup.id]} <button type="button" onClick={() => void load(compactGroup.id)}>{t('Retry')}</button></p>}
        {compactGroup && loading.has(compactGroup.id) ? <p role="status">{t('Loading group…')}</p> : compactChildren.length ? compactChildren.map(entry => <button key={entry.id} type="button" className="nexus-compact__row" disabled={entry.kind === 'node'} onClick={() => select(entry)}>
          <Icon name={entry.kind === 'group' ? 'layers' : 'monitor'} size={21} /><span><strong>{name(entry)}</strong><small>{entry.kind === 'group' ? t('Group') : <><NexusDeviceStatus online={online(entry)} />{entry.id === status.node_id && <>{DETAIL_SEPARATOR}{t('This device')}</>}</>}</small></span><NexusConnectionBadge status={status} nodeId={entry.id} />{entry.kind === 'group' && <Icon name="chevron-right" size={16} />}
        </button>) : <p className="nexus-tree-message">{compactGroup?.can_add_group ? t('This group is empty. Use Advanced to add a group.') : t('No groups or devices here yet.')}</p>}
      </div>}
    </>}
  </section>;
}

function GroupManagement({ entry, entries, selfId, service, onSaved }: {
  entry: NexusTreeEntry; entries: ReadonlyMap<string, NexusTreeEntry>; selfId?: string;
  service: typeof nexusTreeService; onSaved: (message: string, movedTo?: string) => Promise<void>;
}) {
  const { t } = useI18n();
  const id = useId();
  const [editor, setEditor] = useState<GroupEditor>();
  const [name, setName] = useState('');
  const [memberId, setMemberId] = useState('');
  const [admin, setAdmin] = useState(false);
  const [permissions, setPermissions] = useState<NexusGrant[]>([]);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const actionRef = useRef<HTMLButtonElement | null>(null);
  useEffect(() => { if (!editor && !busy) actionRef.current?.focus(); }, [editor, busy]);
  const members = [...entries.values()].filter(node => node.kind === 'node' && node.node_type === NEXUS_NODE_TYPE.endpoint && node.id !== selfId);
  const chooseMember = (value: string) => {
    setMemberId(value);
    const member = entries.get(value);
    const assignment = entry.assignments.find(item => nexusKeysEqual(item.management_pubkey, member?.management_pubkey || ''));
    setAdmin(Boolean(assignment?.permissions.includes('admin')));
    setPermissions(assignment?.permissions.filter(permission => permission !== 'admin') || ['read']);
  };
  const openEditor = (next: GroupEditor, event: React.MouseEvent<HTMLButtonElement>) => {
    actionRef.current = event.currentTarget;
    if (next === 'permissions') chooseMember('');
    else setName(next === 'rename' ? entry.name : '');
    setError(''); setEditor(next);
  };
  const canEdit = editor === 'create' ? entry.can_add_group : editor === 'rename' ? entry.can_rename : entry.can_manage;
  const nameTooLong = nexusNameTooLong(name);
  const run = async (event: React.FormEvent) => {
    event.preventDefault();
    if (busy || !canEdit) return;
    setBusy(true); setError('');
    try {
      if (editor === 'create') await service.create(entry.id, name.trim());
      else if (editor === 'rename') await service.rename(entry.id, name.trim());
      else await service.permissions(entry.id, memberId, admin, permissions);
      await onSaved(editor === 'create' ? t('Group created.') : editor === 'rename' ? t('Group renamed.') : t('Permissions saved.'));
      setEditor(undefined);
    } catch (error) {
      setError(isInterruptedRequest(error)
        ? t('The connection was interrupted. Refresh the group to check whether the change was saved before trying again.')
        : friendlyErrorMessage(error));
    }
    finally { setBusy(false); }
  };
  return <div className="nexus-group-management">
    <div className="nexus-group-actions">
      {entry.can_add_group && <WorkspaceActionButton icon="plus" size="small" disabled={busy} onClick={event => openEditor('create', event)}>{t('Add group')}</WorkspaceActionButton>}
      {entry.can_rename && <WorkspaceActionButton icon="edit" size="small" appearance="quiet" disabled={busy} onClick={event => openEditor('rename', event)}>{t('Rename')}</WorkspaceActionButton>}
      {entry.can_manage && <WorkspaceActionButton icon="user-round-cog" size="small" appearance="quiet" disabled={busy} onClick={event => openEditor('permissions', event)}>{t('Permissions')}</WorkspaceActionButton>}
    </div>
    {!entry.can_add_group && !entry.can_rename && !entry.can_manage && <p className="nexus-hint">{t('You have read-only access to this group.')}</p>}
    {!editor && <MoveForm entry={entry} entries={entries} service={service} onMoved={target => onSaved(t('Group moved.'), target)} />}
    {editor && <form className="nexus-group-editor" onSubmit={event => void run(event)}>
      <h5>{editor === 'create' ? t('Add a group inside {name}', { name: entry.name || t('Unnamed group') }) : editor === 'rename' ? t('Rename group') : t('Group permissions')}</h5>
      <fieldset disabled={busy || !canEdit}>
        {editor !== 'permissions' ? <><label htmlFor={`${id}-name`}>{t('Group name')}</label><input autoFocus id={`${id}-name`} className="input" value={name} maxLength={NEXUS_NAME_MAX_BYTES} onChange={event => setName(event.target.value)} placeholder={t('For example, Design team')} /></> : <>
          <label htmlFor={`${id}-member`}>{t('Device identity')}</label>
          <select id={`${id}-member`} className="input" value={memberId} onChange={event => chooseMember(event.target.value)}><option value="">{t('Choose a device')}</option>{members.map(member => <option key={member.id} value={member.id}>{member.name || member.id}</option>)}</select>
          <p className="nexus-hint">{t('Permissions belong to the device, not to a person.')}</p>
          {memberId && <>
            <label className="nexus-permission-choice"><input type="checkbox" checked={admin} onChange={event => setAdmin(event.target.checked)} />{t('Group administrator')}</label>
            {admin && <p className="nexus-hint">{t('Administrators can manage this group and its descendants.')}</p>}
            <details className="nexus-service-permissions"><summary>{t('Service access')}</summary>
              <p className="nexus-hint">{t('Nexus checks these permissions when this device calls a service over the mesh.')}</p>
              <div className="nexus-permissions">{NEXUS_SERVICE_PERMISSIONS.map(permission => <label key={permission.name}><input type="checkbox" checked={admin || permissions.includes(permission.name)} disabled={admin} onChange={event => setPermissions(current => event.target.checked ? [...current, permission.name] : current.filter(value => value !== permission.name))} />{t(permission.label)}</label>)}</div>
            </details>
            <details className="nexus-network-permissions"><summary>{t('Group and network permissions')}</summary>
              <div className="nexus-permissions">{NEXUS_GROUP_PERMISSIONS.map(permission => <label key={permission.name}><input type="checkbox" checked={admin || permission.name === 'read' || permissions.includes(permission.name)} disabled={admin || permission.name === 'read'} onChange={event => setPermissions(current => event.target.checked ? [...current, permission.name] : current.filter(value => value !== permission.name))} />{t(permission.label)}</label>)}</div>
            </details>
          </>}
        </>}
      </fieldset>
      {error && <p className="nexus-error" role="alert">{error}</p>}
      {editor !== 'permissions' && nameTooLong && <p className="nexus-error" role="alert">{t('This name is too long. Try a shorter name.')}</p>}
      {!canEdit && <p className="nexus-error" role="alert">{t('Your access has changed. Refresh before editing.')}</p>}
      <div className="nexus-group-actions"><WorkspaceActionButton type="submit" disabled={busy || !canEdit || (editor === 'permissions' ? !memberId : !name.trim() || nameTooLong)}>{busy ? t('Saving…') : editor === 'create' ? t('Create group') : t('Save changes')}</WorkspaceActionButton><WorkspaceActionButton appearance="quiet" disabled={busy} onClick={() => { setEditor(undefined); actionRef.current?.focus(); }}>{t('Cancel')}</WorkspaceActionButton></div>
    </form>}
  </div>;
}

function moveDestinations(entry: NexusTreeEntry, entries: ReadonlyMap<string, NexusTreeEntry>): NexusTreeEntry[] {
  const descendant = (candidate: NexusTreeEntry) => {
    const seen = new Set<string>();
    let current = entries.get(candidate.parent_id);
    while (current && !seen.has(current.id)) {
      if (current.id === entry.id) return true;
      seen.add(current.id);
      current = entries.get(current.parent_id);
    }
    return false;
  };
  return [...entries.values()].filter(group => group.kind === 'group' && group.can_add_group
    && group.id !== entry.id && group.id !== entry.parent_id && !descendant(group));
}

function MoveForm({ entry, entries, service, onMoved }: {
  entry: NexusTreeEntry; entries: ReadonlyMap<string, NexusTreeEntry>;
  service: typeof nexusTreeService; onMoved: (target: string) => Promise<void>;
}) {
  const { t } = useI18n();
  const id = useId();
  const [open, setOpen] = useState(false);
  const [target, setTarget] = useState('');
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const movable = entry.kind === 'node' || (Boolean(entry.parent_id) && entry.parent_id !== NEXUS_TREE_ROOT_ID);
  const destinations = moveDestinations(entry, entries);
  if (!movable) return null;
  const label = (group: NexusTreeEntry) => treeBreadcrumbs(group, entries).map(step => step.name || t('Unnamed group')).join(PATH_SEPARATOR);
  const move = async (event: React.FormEvent) => {
    event.preventDefault();
    if (busy || !target) return;
    setBusy(true); setError('');
    try { await service.move(entry.id, target); setOpen(false); setTarget(''); await onMoved(target); }
    catch (error) { setError(friendlyErrorMessage(error)); }
    finally { setBusy(false); }
  };
  return <div className="nexus-group-move">
    {!open && <div className="nexus-group-actions"><WorkspaceActionButton icon="layers" size="small" appearance="quiet" disabled={busy} onClick={() => { setError(''); setOpen(true); }}>{t('Move')}</WorkspaceActionButton></div>}
    {open && <form className="nexus-group-editor" onSubmit={event => void move(event)}>
      <h5>{t('Move {name}', { name: entry.name || (entry.kind === 'group' ? t('Unnamed group') : t('Unnamed device')) })}</h5>
      <fieldset disabled={busy}>
        <label htmlFor={`${id}-target`}>{t('Destination group')}</label>
        <select id={`${id}-target`} className="input" value={target} onChange={event => setTarget(event.target.value)}>
          <option value="">{t('Choose a group')}</option>
          {destinations.map(group => <option key={group.id} value={group.id}>{label(group)}</option>)}
        </select>
        <p className="nexus-hint">{t('Access set on the moved item travels with it.')}</p>
      </fieldset>
      {error && <p className="nexus-error" role="alert">{error}</p>}
      <div className="nexus-group-actions">
        <WorkspaceActionButton type="submit" disabled={busy || !target}>{busy ? t('Moving…') : entry.kind === 'group' ? t('Move group') : t('Move device')}</WorkspaceActionButton>
        <WorkspaceActionButton type="button" appearance="quiet" disabled={busy} onClick={() => { setOpen(false); setError(''); }}>{t('Cancel')}</WorkspaceActionButton>
      </div>
    </form>}
  </div>;
}

function DeviceManagement({ entry, entries, status, service, onSaved }: {
  entry: NexusTreeEntry; entries: ReadonlyMap<string, NexusTreeEntry>; status: NexusStatus;
  service: typeof nexusTreeService; onSaved: (message: string, movedTo?: string) => Promise<void>;
}) {
  const { t } = useI18n();
  const id = useId();
  const [access, setAccess] = useState<NexusDeviceAccess>();
  const [accessError, setAccessError] = useState('');
  const [loadingAccess, setLoadingAccess] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const [notice, setNotice] = useState('');
  const self = entry.id === status.node_id;
  const group = entries.get(entry.parent_id);
  // Role presets replace the member's entry on this account's group; they exist only there.
  const homeMember = !self && entry.parent_id === status.group_node_id && Boolean(group?.can_manage);
  const assignment = group?.assignments.find(item => nexusKeysEqual(item.management_pubkey, entry.management_pubkey));
  const role: NexusMemberRole = assignment?.permissions.includes('admin') ? 'administrator'
    : assignment?.permissions.some(permission => permission === 'write' || permission === 'svc:mcp') ? 'moderator' : 'user';
  useEffect(() => {
    if (self) return;
    let active = true;
    setLoadingAccess(true); setAccessError('');
    service.access(entry.id).then(result => { if (active) setAccess(result); })
      .catch(error => { if (active) setAccessError(friendlyErrorMessage(error)); })
      .finally(() => { if (active) setLoadingAccess(false); });
    return () => { active = false; };
  }, [entry.id, self, service]);
  const changeRole = async (next: NexusMemberRole) => {
    if (busy || next === role) return;
    setBusy(true); setError(''); setNotice('');
    try { await service.role(entry.id, next); await onSaved(t('Role saved.')); }
    catch (error) { setError(friendlyErrorMessage(error)); }
    finally { setBusy(false); }
  };
  const changeAccess = async (member: NexusAccessEntry, see: boolean, connect: boolean) => {
    if (busy) return;
    setBusy(true); setError(''); setNotice('');
    const previous = access;
    setAccess(current => current && { ...current, members: current.members.map(item =>
      item.node_id === member.node_id ? { ...item, see: see || connect, connect } : item) });
    try { setAccess(await service.setAccess(entry.id, member.node_id, see, connect)); setNotice(t('Access saved.')); }
    catch (error) { setAccess(previous); setError(friendlyErrorMessage(error)); }
    finally { setBusy(false); }
  };
  return <div className="nexus-group-management nexus-device-management">
    {homeMember && <div className="form-field nexus-device-role">
      <label className="form-field__label" htmlFor={`${id}-role`}>{t('Role in this group')}</label>
      <select id={`${id}-role`} className="input" value={role} disabled={busy} onChange={event => { if (isNexusMemberRole(event.target.value)) void changeRole(event.target.value); }}>
        <option value="user">{t('User')}</option>
        <option value="moderator">{t('Moderator')}</option>
        <option value="administrator">{t('Administrator')}</option>
      </select>
      <span className="form-field__hint">{t('User and Moderator can list models and chat on the group’s servers. Administrator manages the group.')}</span>
    </div>}
    {!self && <details className="nexus-device-access" open>
      <summary><Icon name="chevron-right" size={16} /><span>{t('Device access')}</span></summary>
      <p className="nexus-hint">{t('Who can see this device and connect to it.')}</p>
      {loadingAccess && <p role="status">{t('Loading…')}</p>}
      {accessError && <p className="nexus-error" role="alert">{accessError}</p>}
      {access && !access.access_known && <p className="nexus-hint">{t('This device’s access list is not visible to you.')}</p>}
      {access?.access_known && access.members.length === 0 && <p className="nexus-hint">{t('No other devices in this group.')}</p>}
      {access?.access_known && access.members.length > 0 && <table className="nexus-access-table">
        <thead><tr><th>{t('Device')}</th><th>{t('See')}</th><th>{t('Connect')}</th></tr></thead>
        <tbody>{access.members.map(member => {
          const name = member.device_name || t('Unnamed device');
          return <tr key={member.node_id}>
            <td>{name}{member.is_admin && <span className="nexus-hint">{DETAIL_SEPARATOR}{t('Admin')}</span>}</td>
            <td><input type="checkbox" aria-label={t('{name} can see', { name })} checked={member.see || member.connect} disabled={busy || !member.editable}
              onChange={event => void changeAccess(member, event.target.checked, event.target.checked && member.connect)} /></td>
            <td><input type="checkbox" aria-label={t('{name} can connect', { name })} checked={member.connect} disabled={busy || !member.editable}
              onChange={event => void changeAccess(member, member.see || event.target.checked, event.target.checked)} /></td>
          </tr>;
        })}</tbody>
      </table>}
    </details>}
    <MoveForm entry={entry} entries={entries} service={service} onMoved={target => onSaved(t('Device moved.'), target)} />
    {error && <p className="nexus-error" role="alert">{error}</p>}
    {notice && <p className="nexus-tree-notice" role="status">{notice}</p>}
  </div>;
}
