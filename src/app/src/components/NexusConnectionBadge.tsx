import React from 'react';
import { NEXUS_CONNECTION_LABELS, nexusPeerPath, type NexusPeerPath, type NexusStatus } from '../features/nexus/nexus';
import { useI18n } from '../i18n';

const PATH_TITLES: Record<NexusPeerPath, string> = { p2p: 'Direct peer-to-peer connection', relay: 'Connection through a relay server' };

export function NexusConnectionBadge({ status, nodeId }: { status?: NexusStatus | null; nodeId: string }) {
  const { t } = useI18n();
  const path = nexusPeerPath(status, nodeId);
  if (!path) return null;
  return <span className="nexus-connection-badge" title={t(PATH_TITLES[path])}>{t(NEXUS_CONNECTION_LABELS[path])}</span>;
}
