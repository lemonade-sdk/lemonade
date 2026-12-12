import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import api, { friendlyErrorMessage } from '../api';
import { Icon } from './Icon';
import { DownloadListItem, downloadStore, isDownloadActive } from '../features/downloadManager/downloadStore';
import { useI18n } from '../i18n';

interface DownloadManagerProps {
  isVisible: boolean;
  onClose: () => void;
}

function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B';
  const k = 1024;
  const sizes = ['B', 'KB', 'MB', 'GB', 'TB'];
  const i = Math.min(Math.max(Math.floor(Math.log(bytes) / Math.log(k)), 0), sizes.length - 1);
  return `${(bytes / Math.pow(k, i)).toFixed(2)} ${sizes[i]}`;
}

function formatTotalBytes(download: DownloadListItem): string {
  if (download.bytesTotalIsLowerBound && download.bytesTotal > 0) return `${formatBytes(download.bytesTotal)}+`;
  return formatBytes(download.bytesTotal);
}

function formatSpeed(download: DownloadListItem): string {
  const speed = calculateSpeed(download);
  if (!Number.isFinite(speed) || speed <= 0) return '--';
  if (speed < 1) return '<1 B/s';
  return `${formatBytes(speed)}/s`;
}

function displayName(modelName: string): string {
  return modelName.startsWith('user.') ? modelName.slice('user.'.length) : modelName;
}

function calculateSpeed(download: DownloadListItem): number {
  if (typeof download.speedBytesPerSecond === 'number' && download.speedBytesPerSecond > 0) return download.speedBytesPerSecond;
  const elapsedSeconds = (Date.now() - download.startTime) / 1000;
  if (elapsedSeconds <= 0) return 0;
  const sessionBytes = download.bytesDownloaded - (download.bytesResumed || 0);
  return Math.max(0, sessionBytes) / elapsedSeconds;
}

function calculateETA(download: DownloadListItem): string {
  if (download.status !== 'downloading' || download.bytesDownloaded === 0 || download.bytesTotalIsLowerBound) return '--';
  const speed = calculateSpeed(download);
  if (!Number.isFinite(speed) || speed < 1) return '--';
  const remainingBytes = download.bytesTotal - download.bytesDownloaded;
  if (remainingBytes <= 0) return '--';
  const remainingSeconds = remainingBytes / speed;
  if (remainingSeconds < 60) return `${Math.round(remainingSeconds)}s`;
  if (remainingSeconds < 3600) return `${Math.round(remainingSeconds / 60)}m`;
  return `${Math.round(remainingSeconds / 3600)}h`;
}

function isFinalizing(download: DownloadListItem): boolean {
  if (download.running !== true) return false;
  if (download.status === 'completed') return true;
  return download.status === 'downloading'
    && !download.bytesTotalIsLowerBound
    && download.bytesTotal > 0
    && download.bytesDownloaded >= download.bytesTotal;
}

async function removeDownload(download: DownloadListItem): Promise<void> {
  // Terminal history can disappear immediately, but paused/non-terminal rows
  // stay canonical until the server confirms removal through /downloads.
  downloadStore.dismiss(download.id);
  await api.controlDownload(download.id, 'remove').catch(err => {
    console.error('Remove download failed:', friendlyErrorMessage(err));
  });
  await downloadStore.refresh();
}

function startDownloadAgain(download: DownloadListItem, action: 'Resume' | 'Retry'): void {
  const wake = () => { downloadStore.wake(download.modelName, download.downloadType); };
  const onError = (err: Error) => {
    console.error(`${action} download failed:`, friendlyErrorMessage(err));
    wake();
  };
  wake();

  let request: Promise<void>;
  if (download.downloadType === 'backend') {
    const separator = download.modelName.indexOf(':');
    if (separator <= 0 || separator === download.modelName.length - 1) {
      onError(new Error(`Invalid backend download: ${download.modelName}`));
      return;
    }
    request = api.installBackend(
      download.modelName.slice(0, separator),
      download.modelName.slice(separator + 1),
      {
        ...(download.strataRuntime ? { strataRuntime: download.strataRuntime } : {}),
        onProgress: wake,
        onComplete: wake,
        onError,
      },
    );
  } else {
    request = api.pullModel(download.modelName, { onProgress: wake, onComplete: wake, onError });
  }
  void request.catch(onError);
}

const DownloadManager: React.FC<DownloadManagerProps> = ({ isVisible, onClose }) => {
  const { t } = useI18n();
  const [downloads, setDownloads] = useState<DownloadListItem[]>(() => downloadStore.visibleSnapshot());
  const [expanded, setExpanded] = useState<Set<string>>(() => new Set());
  const [busyIds, setBusyIds] = useState<Set<string>>(() => new Set());
  const prevStatusRef = useRef<Map<string, Pick<DownloadListItem, 'status' | 'running'>> | null>(null);
  const [statusAnnouncement, setStatusAnnouncement] = useState('');

  useEffect(() => downloadStore.subscribeVisible(setDownloads), []);

  // Announce status transitions (start/complete/error/pause/resume) to screen readers.
  // Runs on every downloads change but only emits announcements on status transitions,
  // never on every percentage tick.
  useEffect(() => {
    if (prevStatusRef.current === null) {
      // First run — initialise the map without announcing (avoids spurious on-mount reads).
      const initial = new Map<string, Pick<DownloadListItem, 'status' | 'running'>>();
      for (const d of downloads) initial.set(d.id, { status: d.status, running: d.running });
      prevStatusRef.current = initial;
      return;
    }
    const prev = prevStatusRef.current;
    let message = '';
    for (const d of downloads) {
      const previous = prev.get(d.id);
      const prevStatus = previous?.status;
      const name = displayName(d.modelName);
      if (!prevStatus && d.status === 'downloading') {
        message = t('Downloading {name} started', { name });
      } else if (
        d.status === 'completed'
        && d.running !== true
        && (prevStatus !== 'completed' || previous?.running === true)
      ) {
        message = t('{name} download complete', { name });
      } else if (
        d.status === 'error'
        && d.running !== true
        && (prevStatus !== 'error' || previous?.running === true)
      ) {
        message = d.error
          ? t('{name} download failed: {error}', { name, error: d.error })
          : t('{name} download failed', { name });
      } else if (
        d.status === 'cancelled'
        && d.running !== true
        && (prevStatus !== 'cancelled' || previous?.running === true)
      ) {
        message = t('{name} download cancelled', { name });
      } else if (
        d.status === 'paused'
        && d.running !== true
        && (prevStatus !== 'paused' || previous?.running === true)
      ) {
        message = t('{name} download paused', { name });
      } else if (prevStatus === 'paused' && d.status === 'downloading') {
        message = t('{name} download resumed', { name });
      }
    }
    const next = new Map<string, Pick<DownloadListItem, 'status' | 'running'>>();
    for (const d of downloads) next.set(d.id, { status: d.status, running: d.running });
    prevStatusRef.current = next;
    if (message) setStatusAnnouncement(message);
  }, [downloads, t]);

  // Clear the announcement when the panel closes so stale text is not re-read on reopen.
  useEffect(() => {
    if (!isVisible) setStatusAnnouncement('');
  }, [isVisible]);

  useEffect(() => {
    const onKey = (event: KeyboardEvent) => {
      if (event.key === 'Escape' && isVisible) onClose();
    };
    window.addEventListener('keydown', onKey);
    return () => window.removeEventListener('keydown', onKey);
  }, [isVisible, onClose]);

  useEffect(() => {
    if (isVisible) void downloadStore.refresh();
  }, [isVisible]);

  const activeDownloads = useMemo(
    () => downloads.filter(isDownloadActive).length,
    [downloads],
  );
  const completedDownloads = useMemo(
    () => downloads.filter(d => d.status === 'completed' && d.running !== true).length,
    [downloads],
  );

  const withBusy = useCallback(async (id: string, task: () => Promise<void>) => {
    setBusyIds(prev => new Set(prev).add(id));
    try {
      await task();
    } finally {
      setBusyIds(prev => {
        const next = new Set(prev);
        next.delete(id);
        return next;
      });
    }
  }, []);

  const handlePause = (download: DownloadListItem) => withBusy(download.id, async () => {
    await api.controlDownload(download.id, 'pause').catch(() => undefined);
    await downloadStore.refresh();
  });

  const handleCancel = (download: DownloadListItem) => withBusy(download.id, async () => {
    await api.controlDownload(download.id, 'cancel').catch(() => undefined);
    await downloadStore.refresh();
  });

  const handleDeletePartial = (download: DownloadListItem) => withBusy(download.id, async () => {
    try {
      if (download.downloadType === 'model') {
        await api.deleteModel(download.modelName);
      } else {
        const [recipe, backend] = download.modelName.split(':');
        if (recipe && backend) await api.uninstallBackend(recipe, backend);
      }
    } finally {
      await removeDownload(download);
    }
  });

  const handleResume = (download: DownloadListItem) => withBusy(download.id, async () => {
    startDownloadAgain(download, 'Resume');
    await downloadStore.refresh();
  });

  const handleRetry = (download: DownloadListItem) => withBusy(download.id, async () => {
    await removeDownload(download);
    startDownloadAgain(download, 'Retry');
    await downloadStore.refresh();
  });

  const handleRemove = (download: DownloadListItem) => withBusy(download.id, async () => {
    await removeDownload(download);
  });

  const removableTerminalDownloads = useMemo(
    () => downloads.filter(download => download.running !== true && (
      download.status === 'completed' || download.status === 'cancelled' || download.status === 'error'
    )),
    [downloads],
  );

  const handleClearCompleted = () => {
    const removable = removableTerminalDownloads;
    if (removable.length === 0) return;

    // Match main's behavior: remove the visible terminal rows immediately and
    // tell the server in the background. Do not refresh right away, because the
    // server may still return the terminal row for a short window and that makes
    // the UI appear to jump into an unclear state. The dismissed ids suppress
    // stale terminal snapshots across tabs until the server forgets them.
    downloadStore.dismissMany(removable.map(download => download.id));
    void Promise.allSettled(removable.map(download => api.controlDownload(download.id, 'remove')))
      .then(() => downloadStore.refresh());
  };

  const toggleExpanded = (downloadId: string) => {
    setExpanded(prev => {
      const next = new Set(prev);
      if (next.has(downloadId)) next.delete(downloadId);
      else next.add(downloadId);
      return next;
    });
  };

  if (!isVisible) return null;

  return (
    <div className="download-manager" role="dialog" aria-modal="false" aria-label={t('Download manager')} onClick={onClose}>
      <div className="download-manager__panel" onClick={event => event.stopPropagation()}>
        <div className="download-manager__header">
          <div>
            <div className="download-manager__eyebrow">{t('Download Manager')}</div>
            <div className="download-manager__counts">{t('{active} active · {completed} completed', { active: activeDownloads, completed: completedDownloads })}</div>
          </div>
          <button type="button" className="download-manager__close" onClick={onClose} aria-label={t('Close download manager')}>
            <Icon name="x" size={15} />
          </button>
        </div>

        {/* sr-only live region: announces status transitions without spamming every percent tick */}
        <div role="status" aria-live="polite" aria-atomic="true" className="sr-only">{statusAnnouncement}</div>

        <div className="download-manager__body">
          {downloads.length === 0 ? (
            <div className="download-manager__empty">
              <Icon name="download" size={26} />
              <strong>{t('No downloads yet')}</strong>
              <span>{t('Download models from the Model Manager to see them here.')}</span>
            </div>
          ) : (
            downloads.map(download => {
              const itemExpanded = expanded.has(download.id);
              const finalizing = isFinalizing(download);
              // Container pulls can report layer progress without any byte counts.
              const hasByteProgress = download.downloadType !== 'backend' || download.bytesTotal > 0 || download.bytesDownloaded > 0;
              const indeterminate = !hasByteProgress && download.percent <= 0;
              const progressText = indeterminate ? '--' : `${hasByteProgress ? '' : '~'}${download.percent.toFixed(0)}%`;
              const busy = busyIds.has(download.id);
              const eta = finalizing ? t('Finalizing…') : calculateETA(download);
              const canRemove = download.running !== true && !busy;
              return (
                <div className={`download-item download-item--${download.status}`} key={download.id}>
                  <div className="download-item__top">
                    <button
                      type="button"
                      className="download-item__summary"
                      onClick={() => toggleExpanded(download.id)}
                      aria-expanded={itemExpanded}
                    >
                      <Icon name={itemExpanded ? 'chevron-down' : 'chevron-right'} size={14} />
                      <span className="download-item__names">
                        <strong>{download.collectionComponents?.length ? t('Setting up {name}', { name: displayName(download.modelName) }) : displayName(download.modelName)}</strong>
                        {download.collectionComponents?.length ? (
                          <span>{download.collectionComponents.length} models: {download.collectionComponents.map(displayName).join(', ')}</span>
                        ) : (
                          <span>
                            {download.status === 'downloading' && (hasByteProgress ? <>{t('File {index}/{total}', { index: download.fileIndex, total: download.totalFiles })} · {formatBytes(download.bytesDownloaded)} / {formatTotalBytes(download)}</> : t('Installing backend'))}
                            {download.status === 'paused' && <>{download.running === true ? t('Pausing') : t('Paused')}{hasByteProgress && <> · {t('File {index}/{total}', { index: download.fileIndex, total: download.totalFiles })} · {formatBytes(download.bytesDownloaded)} / {formatTotalBytes(download)}</>}</>}
                            {download.status === 'completed' && <>{download.running === true ? t('Finalizing') : t('Completed')}{hasByteProgress && <> · {formatTotalBytes(download)}</>}</>}
                            {download.status === 'error' && <>{t('Error')}: {download.error || t('Unknown error')}</>}
                            {download.status === 'cancelled' && <>{t('Cancelled')}</>}
                            {download.status === 'deleting' && <>{t('Deleting files…')}</>}
                          </span>
                        )}
                      </span>
                    </button>

                    <div className="download-item__actions">
                      {download.status === 'downloading' && (
                        <>
                          {!finalizing && hasByteProgress && <span className="download-item__metric">{formatSpeed(download)}</span>}
                          {(finalizing || hasByteProgress) && <span className="download-item__metric">{eta}</span>}
                          <button type="button" onClick={() => handlePause(download)} disabled={busy} title={t('Pause download')} aria-label={t('Pause download')}><Icon name="pause" size={13} /></button>
                          <button type="button" onClick={() => handleCancel(download)} disabled={busy} title={t('Cancel download and delete files')} aria-label={t('Cancel download')}><Icon name="x" size={13} /></button>
                        </>
                      )}
                      {download.status === 'paused' && (
                        <>
                          {download.running === true && <span className="download-item__metric">{t('Pausing…')}</span>}
                          <button type="button" onClick={() => handleResume(download)} disabled={busy || download.running === true} title={t('Resume download')} aria-label={t('Resume download')}><Icon name="play" size={13} /></button>
                          <button type="button" onClick={() => handleDeletePartial(download)} disabled={!canRemove} title={t('Delete partial download')} aria-label={t('Delete partial download')}><Icon name="trash" size={13} /></button>
                          <button type="button" onClick={() => handleRemove(download)} disabled={!canRemove} title={t('Remove from list')} aria-label={t('Remove from list')}><Icon name="x" size={13} /></button>
                        </>
                      )}
                      {download.status === 'deleting' && <span className="download-item__metric">{t('Deleting…')}</span>}
                      {download.status === 'cancelled' && (
                        download.running === true ? <span className="download-item__metric">{t('Cancelling…')}</span> : (
                          <>
                            <button type="button" onClick={() => handleRetry(download)} disabled={busy} title={t('Retry download')} aria-label={t('Retry download')}><Icon name="rotate-ccw" size={13} /></button>
                            <button type="button" onClick={() => handleDeletePartial(download)} disabled={busy} title={t('Delete partial download')} aria-label={t('Delete partial download')}><Icon name="trash" size={13} /></button>
                            <button type="button" onClick={() => handleRemove(download)} disabled={busy} title={t('Remove from list')} aria-label={t('Remove from list')}><Icon name="x" size={13} /></button>
                          </>
                        )
                      )}
                      {(download.status === 'completed' || download.status === 'error') && (
                        download.running === true
                          ? <span className="download-item__metric">{t('Finalizing…')}</span>
                          : <button type="button" onClick={() => handleRemove(download)} disabled={!canRemove} title={t('Remove from list')} aria-label={t('Remove from list')}><Icon name="x" size={13} /></button>
                      )}
                    </div>
                  </div>

                  {download.status === 'downloading' && (
                    <div
                      className={`download-item__progress${indeterminate ? ' download-item__progress--indeterminate' : ''}`}
                      role="progressbar"
                      aria-valuenow={indeterminate ? undefined : Math.round(download.percent)}
                      aria-valuemin={0}
                      aria-valuemax={100}
                      aria-valuetext={!hasByteProgress && !indeterminate ? progressText : undefined}
                      aria-label={`Downloading ${displayName(download.modelName)}${indeterminate ? '' : `: ${progressText}`}`}
                    >
                      <div className="download-item__progress-track"><div className="download-item__progress-fill" style={indeterminate ? undefined : { width: `${download.percent}%` }} /></div>
                      <span aria-hidden="true">{progressText}</span>
                    </div>
                  )}

                  {itemExpanded && (
                    <div className="download-item__details">
                      <span>{t('Status')}: {download.status}</span>
                      <span>{t('Current file')}: {download.fileName || '—'}</span>
                      {hasByteProgress && <span>{t('Files')}: {download.fileIndex} {t('of')} {download.totalFiles}</span>}
                      {download.status === 'downloading' && hasByteProgress && (
                        <>
                          <span>{t('Downloaded')}: {formatBytes(download.bytesDownloaded)}</span>
                          <span>{t('Total size')}: {formatTotalBytes(download)}</span>
                          {!finalizing && <span>{t('Speed')}: {formatSpeed(download)}</span>}
                        </>
                      )}
                    </div>
                  )}
                </div>
              );
            })
          )}
        </div>

        {removableTerminalDownloads.length > 0 && (
          <button type="button" className="download-manager__clear" onClick={handleClearCompleted}>{t('Clear completed')}</button>
        )}
      </div>
    </div>
  );
};

export default DownloadManager;
