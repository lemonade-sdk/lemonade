import React, { useEffect, useId, useRef, useState } from 'react';
import { createPortal } from 'react-dom';
import { friendlyErrorMessage } from '../api';
import { headerMenuTriggerSelector } from '../features/navigation/headerMenus';
import { NEXUS_AVATAR_MAX_BYTES } from '../features/nexus/accountSession';
import { NEXUS_ACCOUNT_NOTICE, NEXUS_ACCOUNT_TRIGGER_CLASS, useNexusAccount } from '../features/nexus/NexusAccountContext';
import { NEXUS_LOCAL_HOST, isLoopbackUrl, isOneOf, selectNexusLemonadeServer, useNexusNetwork } from '../features/nexus/nexus';
import { NEXUS_ROLE_LABELS } from '../features/nexus/routePermissions';
import { useEscapeKey } from '../hooks/useEscapeKey';
import { useI18n } from '../i18n';
import { Icon } from './Icon';
import { WorkspaceActionButton } from './WorkspacePanels';
import { NexusNetwork } from './NexusNetwork';
import { NexusDeviceRows, NexusMeshPanel, nexusListedDevices, type NexusChatHost } from './NexusMesh';
import '../styles/nexus.css';

const AVATAR_SOURCE_MAX_BYTES = 5 * 1024 * 1024;
const AVATAR_SIZE_PX = 128;
const AVATAR_SOURCE_TYPES: readonly string[] = ['image/png', 'image/jpeg', 'image/webp'];
const AVATAR_OUTPUT_TYPE = 'image/png';
const AVATAR_ERRORS = { canvasUnavailable: 'Canvas unavailable', imageTooLarge: 'Profile image is too large' } as const;
const LS_NEXUS_VIEW = 'lemonade_nexus_view';
const NEXUS_VIEW_MODES = ['basic', 'advanced'] as const;
type NexusViewMode = typeof NEXUS_VIEW_MODES[number];
const isNexusViewMode = isOneOf(NEXUS_VIEW_MODES);
export const NEXUS_ACCOUNT_HEADING_ID = 'nexus-account-heading';

// The account's profile image, shared by its devices. Without one the mark is generic: the
// account has no name, and a device name's initial would present the device as a person.
function AccountAvatar({ small = false }: { small?: boolean }) {
  const { avatarUrl } = useNexusAccount();
  const [failedUrl, setFailedUrl] = useState<string>();
  return <span className={`nexus-avatar${small ? ' nexus-avatar--small' : ''}`} aria-hidden="true">
    {avatarUrl && failedUrl !== avatarUrl
      ? <img src={avatarUrl} alt="" onError={() => setFailedUrl(avatarUrl)} />
      : <Icon name="user-round" size={small ? 16 : 27} />}
  </span>;
}

function AvatarPicker({ errorId, onError }: { errorId: string; onError: (error: string | undefined) => void }) {
  const { t } = useI18n();
  const { avatarUrl, setAvatar, onAvatarChange, avatarSaving } = useNexusAccount();
  const inputRef = useRef<HTMLInputElement>(null);
  const buttonRef = useRef<HTMLButtonElement>(null);
  const requestRef = useRef(0);
  const [busy, setBusy] = useState(false);

  useEffect(() => () => { requestRef.current += 1; }, []);

  const chooseImage = async (file: File) => {
    const request = ++requestRef.current;
    onError(undefined);
    if (!AVATAR_SOURCE_TYPES.includes(file.type) || file.size > AVATAR_SOURCE_MAX_BYTES) {
      onError(t('Choose a PNG, JPEG or WebP image under 5 MB.'));
      return;
    }
    setBusy(true);
    const url = URL.createObjectURL(file);
    let decoded = false;
    try {
      const image = new Image();
      image.src = url;
      await image.decode();
      const canvas = document.createElement('canvas');
      canvas.width = canvas.height = AVATAR_SIZE_PX;
      const context = canvas.getContext('2d');
      if (!context) throw new Error(AVATAR_ERRORS.canvasUnavailable);
      const side = Math.min(image.naturalWidth, image.naturalHeight);
      context.drawImage(image, (image.naturalWidth - side) / 2, (image.naturalHeight - side) / 2, side, side, 0, 0, AVATAR_SIZE_PX, AVATAR_SIZE_PX);
      const data = canvas.toDataURL(AVATAR_OUTPUT_TYPE);
      if (data.length > NEXUS_AVATAR_MAX_BYTES) throw new Error(AVATAR_ERRORS.imageTooLarge);
      decoded = true;
      if (request === requestRef.current) await setAvatar(data);
    } catch (error) {
      if (request === requestRef.current) onError(decoded && error instanceof Error ? friendlyErrorMessage(error) : t('This image could not be opened. Choose another image.'));
    } finally {
      URL.revokeObjectURL(url);
      if (request === requestRef.current) setBusy(false);
    }
  };

  const removeImage = async () => {
    const request = ++requestRef.current;
    onError(undefined); setBusy(true);
    try {
      await setAvatar(null);
      if (request === requestRef.current) buttonRef.current?.focus();
    } catch (error) {
      if (request === requestRef.current) onError(error instanceof Error ? friendlyErrorMessage(error) : t('The profile image could not be removed. Try again.'));
    } finally { if (request === requestRef.current) setBusy(false); }
  };

  const disabled = busy || avatarSaving || !onAvatarChange;

  return <div className="nexus-avatar-picker">
    <button ref={buttonRef} type="button" className="nexus-avatar-picker__button" disabled={disabled}
      aria-label={t('Change profile image')} aria-describedby={errorId}
      onClick={() => inputRef.current?.click()}>
      <span className="nexus-avatar-picker__preview"><AccountAvatar /><span className="nexus-avatar-picker__badge"><Icon name="camera" size={13} /></span></span>
      <span>{avatarSaving ? t('Saving image…') : busy ? t('Opening image…') : t('Change image')}</span>
    </button>
    <input ref={inputRef} type="file" accept={AVATAR_SOURCE_TYPES.join(',')} hidden tabIndex={-1}
      aria-label={t('Profile image file')}
      onChange={event => {
        const file = event.target.files?.[0];
        event.target.value = '';
        if (file) void chooseImage(file);
      }} />
    {avatarUrl && <button type="button" className="nexus-text-button" disabled={disabled} onClick={() => void removeImage()}>{t('Remove image')}</button>}
  </div>;
}

function AccountSummary() {
  const { t } = useI18n();
  const { account, avatarNotice, onAvatarChange, source } = useNexusAccount();
  const [error, setError] = useState<string>();
  const errorId = useId();
  useEffect(() => { setError(undefined); }, [account?.id]);
  return <div>
    <div className="nexus-account-summary">
      {account && onAvatarChange ? <AvatarPicker key={account.id} errorId={errorId} onError={setError} /> : <AccountAvatar />}
      <div className="nexus-account-summary__details">
        {account ? <>
          <span className="nexus-account-summary__kind">{t('This device')}</span>
          <div className="nexus-account-summary__name">
            <strong>{account.deviceName}</strong>
            {account.role && account.role !== 'user' && <span className="nexus-role">{t(NEXUS_ROLE_LABELS[account.role])}</span>}
          </div>
          <span className="nexus-account-status nexus-account-status--signed-in"><Icon name="check" size={14} />{t('Mesh enabled')}</span>
        </> : <div className="nexus-account-summary__name"><strong>{t('Mesh disabled')}</strong></div>}
        {account && avatarNotice === 'pending' && <p className="nexus-hint" role="status">{t('Connect a device with this profile image to download it.')}</p>}
      </div>
    </div>
    {account && source && !isLoopbackUrl(source) && <p className="nexus-server-target"><span>{t('Managing server')}</span><strong>{new URL(source).origin}</strong></p>}
    <p id={errorId} className="nexus-error" role="alert">{error}</p>
  </div>;
}

function AccountAccess({ showSignOut = false }: { showSignOut?: boolean }) {
  const { t } = useI18n();
  const { account, onSignIn, onSignOut, onDeleteAccount, notice } = useNexusAccount();
  const hintId = useId();
  if (account) return <div className="nexus-account-access">
    {showSignOut && <div className="nexus-group-actions">
      {onSignOut && <WorkspaceActionButton onClick={onSignOut}>{t('Disable Mesh')}</WorkspaceActionButton>}
      {onDeleteAccount && <WorkspaceActionButton appearance="quiet" icon="trash" onClick={onDeleteAccount}>{t('Delete account')}</WorkspaceActionButton>}
    </div>}
    {notice && <p className="nexus-error" role="alert">{notice === NEXUS_ACCOUNT_NOTICE.reconnecting ? t('The network is temporarily unavailable. Reconnecting…') : t(notice)}</p>}
  </div>;
  return <div className="nexus-account-access">
    <p>{t('Connect this computer to your other Lemonade devices.')}</p>
    {notice === NEXUS_ACCOUNT_NOTICE.sessionEnded && <p className="nexus-error" role="status">{t('Account access ended. Enable Mesh again to continue.')}</p>}
    {notice === NEXUS_ACCOUNT_NOTICE.accountDeleted && <p className="nexus-hint" role="status">{t('Your account was deleted. Enable Mesh to create or join a network again.')}</p>}
    <WorkspaceActionButton onClick={onSignIn} disabled={!onSignIn} aria-describedby={!onSignIn ? hintId : undefined}>{t('Enable Mesh')}</WorkspaceActionButton>
    {!onSignIn && <p id={hintId} className="nexus-hint">{t('Nexus is not available yet.')}</p>}
  </div>;
}

function MyDevices() {
  const { t } = useI18n();
  const { account, devices, onConnectDevice } = useNexusAccount();
  const network = useNexusNetwork(false);
  const { status } = network;
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const listed = account ? nexusListedDevices(status, devices) : [];
  const selected = network.selectedServerId || NEXUS_LOCAL_HOST;
  const disabled = busy || Boolean(network.switchingServer);
  const choose = async (target: string) => {
    if (disabled || target === selected) return;
    setBusy(true); setError('');
    try { await selectNexusLemonadeServer(target); }
    catch (error) { setError(friendlyErrorMessage(error)); }
    finally { setBusy(false); }
  };
  const chat: NexusChatHost | undefined = account && status?.mesh_up && !status.locked ? { selected, disabled, onChoose: target => void choose(target) } : undefined;
  return <details className="nexus-section nexus-device-disclosure" open>
    <summary><span>{t('My devices')}</span><Icon name="chevron-right" size={16} /></summary>
    <div className="nexus-device-disclosure__content">
    {listed.length ? <NexusDeviceRows status={status} devices={listed} chat={chat} /> : <p className="nexus-mesh__empty">{account ? t('No devices connected yet.') : t('Enable Mesh to list your devices.')}</p>}
    {error && <p className="nexus-error" role="alert">{error}</p>}
    {account && onConnectDevice && <WorkspaceActionButton icon="plus" onClick={onConnectDevice}>{t('Connect another device')}</WorkspaceActionButton>}
    </div>
  </details>;
}

function storedViewMode(): NexusViewMode | undefined {
  try {
    const stored = localStorage.getItem(LS_NEXUS_VIEW);
    return isNexusViewMode(stored) ? stored : undefined;
  } catch { return undefined; }
}
function storeViewMode(mode: NexusViewMode) {
  try { localStorage.setItem(LS_NEXUS_VIEW, mode); } catch { /* The view still works when storage is unavailable. */ }
}

export function NexusAccountPage({ foundServers }: { foundServers?: React.ReactNode } = {}) {
  const { t } = useI18n();
  const { account } = useNexusAccount();
  const modeId = useId();
  const [advanced, setAdvanced] = useState(() => storedViewMode() === 'advanced');
  const changeMode = (next: boolean) => {
    setAdvanced(next);
    storeViewMode(next ? 'advanced' : 'basic');
  };
  return <div className="nexus-page">
    <section className="nexus-section" aria-labelledby={NEXUS_ACCOUNT_HEADING_ID}>
      <h3 id={NEXUS_ACCOUNT_HEADING_ID}>{t('Account')}</h3>
      <AccountSummary />
      <AccountAccess showSignOut />
    </section>
    {account && <React.Fragment key={account.id}>
    <div className="nexus-view-heading">
      <h3>{t('Network')}</h3>
      <fieldset className="nexus-view-mode"><legend className="sr-only">{t('Management mode')}</legend>
        <label className={!advanced ? 'is-selected' : ''}><input type="radio" name={modeId} checked={!advanced} onChange={() => changeMode(false)} />{t('Basic')}</label>
        <label className={advanced ? 'is-selected' : ''}><input type="radio" name={modeId} checked={advanced} onChange={() => changeMode(true)} />{t('Advanced')}</label>
      </fieldset>
    </div>
    <NexusMeshPanel />
    <NexusNetwork advanced={advanced} showCompact={false} />
    {foundServers}
    </React.Fragment>}
  </div>;
}

export function NexusAccountMenu({ open, onOpenChange, onOpenPage }: {
  open: boolean;
  onOpenChange: (open: boolean) => void;
  onOpenPage: () => void;
}) {
  const { t } = useI18n();
  const { account, onSignOut } = useNexusAccount();
  const triggerRef = useRef<HTMLButtonElement>(null);
  const panelRef = useRef<HTMLDivElement>(null);
  const closeRef = useRef<HTMLButtonElement>(null);
  const panelId = useId();
  const titleId = useId();
  const close = (restoreFocus: boolean) => {
    onOpenChange(false);
    if (restoreFocus) triggerRef.current?.focus();
  };

  useEffect(() => {
    if (!open) return;
    closeRef.current?.focus();
    const outside = (event: Event) => {
      const target = event.target as Node;
      if (target instanceof Element && target.closest(headerMenuTriggerSelector('downloads'))) return;
      if (!panelRef.current?.contains(target) && !triggerRef.current?.contains(target)) onOpenChange(false);
    };
    document.addEventListener('pointerdown', outside);
    document.addEventListener('focusin', outside);
    return () => {
      document.removeEventListener('pointerdown', outside);
      document.removeEventListener('focusin', outside);
    };
  }, [open, onOpenChange]);
  useEscapeKey(() => close(true), open, true);

  return <>
    <button ref={triggerRef} type="button" className={NEXUS_ACCOUNT_TRIGGER_CLASS} data-tauri-drag-region="false"
      aria-label={account ? t('Mesh: {device}', { device: account.deviceName }) : t('Mesh disabled')}
      aria-haspopup="dialog" aria-expanded={open} aria-controls={open ? panelId : undefined}
      onClick={() => onOpenChange(!open)}>
      <AccountAvatar small /><span className="nexus-account-trigger__label">{account ? account.deviceName : t('Mesh')}</span><Icon name="chevron-down" size={13} />
    </button>
    {open && createPortal(<div ref={panelRef} id={panelId} className="nexus-account-menu" role="dialog" aria-labelledby={titleId}>
      <div className="nexus-account-menu__header">
        <h2 id={titleId} className="sr-only">{t('Lemonade Account')}</h2>
        <AccountSummary />
        <WorkspaceActionButton ref={closeRef} appearance="quiet" size="small" iconOnly icon="x" aria-label={t('Close account menu')} onClick={() => close(true)} />
      </div>
      <AccountAccess />
      <MyDevices />
      <button type="button" className="nexus-account-menu__link" onClick={() => { close(true); onOpenPage(); }}>
        <span>{t('Open Accounts')}</span><Icon name="chevron-right" size={16} />
      </button>
      {account && onSignOut && <WorkspaceActionButton className="nexus-account-menu__sign-out" appearance="quiet" onClick={onSignOut}>{t('Disable Mesh')}</WorkspaceActionButton>}
    </div>, document.body)}
  </>;
}
