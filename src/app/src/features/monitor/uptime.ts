// Servers before loaded_at/last_use switched to epoch milliseconds reported
// steady-clock values (milliseconds since host boot), which are far below any
// real epoch timestamp.
const EPOCH_MS_FLOOR = Date.UTC(2020, 0, 1);

export function isEpochMs(value: number): boolean {
  return value >= EPOCH_MS_FLOOR;
}

export function formatUptime(loadedAtMs: number, nowMs = Date.now()): string {
  const totalSec = Math.max(0, Math.floor((nowMs - loadedAtMs) / 1000));
  if (totalSec < 60) return `${totalSec}s uptime`;
  const m = Math.floor(totalSec / 60);
  if (m < 60) return `${m}m uptime`;
  const h = Math.floor(m / 60);
  return `${h}h ${m % 60}m uptime`;
}

export function formatLastUsed(lastUseMs: number, nowMs = Date.now()): string {
  const delta = nowMs - lastUseMs;
  if (delta < 5000) return 'just now';
  if (delta < 60000) return `${Math.round(delta / 1000)}s ago`;
  if (delta < 3600000) return `${Math.round(delta / 60000)}m ago`;
  return `${Math.round(delta / 3600000)}h ago`;
}

export function formatModelTimes(
  model: { loaded_at: number; last_use: number },
  nowMs = Date.now(),
): { uptime: string | null; lastUsed: string | null } {
  return {
    uptime: model.loaded_at > 0 && isEpochMs(model.loaded_at) ? formatUptime(model.loaded_at, nowMs) : null,
    lastUsed: model.last_use > 0 && isEpochMs(model.last_use) ? `used ${formatLastUsed(model.last_use, nowMs)}` : null,
  };
}
