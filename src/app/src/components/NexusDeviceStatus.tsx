import React from 'react';
import { useI18n } from '../i18n';

// nexus-device-status--* in nexus.css.
const NEXUS_DEVICE_PRESENCE = ['online', 'offline', 'unknown'] as const;
type NexusDevicePresence = typeof NEXUS_DEVICE_PRESENCE[number];
const PRESENCE_LABELS: Record<NexusDevicePresence, string> = { online: 'Online', offline: 'Offline', unknown: 'Status unknown' };
const presence = (online: boolean | undefined): NexusDevicePresence => online === true ? 'online' : online === false ? 'offline' : 'unknown';

export const nexusDeviceStatusLabel = (online: boolean | undefined) => PRESENCE_LABELS[presence(online)];

export function NexusDeviceStatus({ online }: { online: boolean | undefined }) {
  const { t } = useI18n();
  return <span className={`nexus-device-status nexus-device-status--${presence(online)}`}>
    <span className="nexus-device-status__dot" aria-hidden="true" />
    <span>{t(nexusDeviceStatusLabel(online))}</span>
  </span>;
}
