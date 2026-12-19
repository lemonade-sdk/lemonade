import api, { friendlyErrorMessage, type HealthModelSync, type ModelSyncStatus } from '../../api';

export interface ModelSyncSnapshot {
  /** Detailed status of the sync running now. */
  active: ModelSyncStatus | null;
  /** Outcome of the last sync that finished while this client was connected, until dismissed. */
  result: ModelSyncStatus | null;
  submitting: boolean;
  error: string | null;
}

type Listener = (snapshot: ModelSyncSnapshot) => void;

const POLL_MS = 1500;
const RETRY_MS = 3000;
const TERMINAL = new Set<ModelSyncStatus['status']>(['success', 'failed']);

export function isModelSyncRunning(snapshot: ModelSyncSnapshot): boolean {
  return snapshot.submitting || snapshot.active?.status === 'in_progress';
}

export function modelSyncFailureText(status: ModelSyncStatus | null): string | null {
  if (!status) return null;
  const failures = Object.entries(status.failed_models || {}).map(([name, reason]) => `${name}: ${reason}`);
  if (status.status !== 'failed' && !status.terminal_error && failures.length === 0) return null;
  return [status.terminal_error, ...failures].filter(Boolean).join('; ') || 'Model update failed.';
}

export function openServerLogs(): void {
  window.dispatchEvent(new CustomEvent('lemonade:navigate', { detail: { view: 'logs' } }));
}

// A sync is server-owned and can be started by any client, the CLI, or the
// server's own auto-update, so the client follows the server's health summary
// instead of only the syncs it started itself.
class ModelSyncStore {
  private state: ModelSyncSnapshot = { active: null, result: null, submitting: false, error: null };
  private listeners = new Set<Listener>();
  private started = false;
  private timer: ReturnType<typeof setTimeout> | null = null;
  private connection = 0;
  private polling = false;
  // completed_sync_id already accounted for on this connection. Results at or
  // below it finished before this client looked, so they are not news.
  private baseline: number | null = null;
  // A sync may finish while its POST is still in flight and the client is away.
  // Remember only where to resume. Results always come from a fresh status read.
  private pending = new Map<string, { baseline: number | null }>();
  private lastHealthSync: HealthModelSync | undefined;

  snapshot(): ModelSyncSnapshot {
    return this.state;
  }

  subscribe(listener: Listener): () => void {
    this.listeners.add(listener);
    listener(this.state);
    this.start();
    return () => { this.listeners.delete(listener); };
  }

  private async observe(
    request: Promise<ModelSyncStatus>,
    apply: (outcome: { status: ModelSyncStatus } | { error: string }) => void,
  ): Promise<void> {
    const connection = this.connection;
    const outcome = await request.then(
      status => ({ status }),
      error => ({ error: friendlyErrorMessage(error) }),
    );
    if (connection === this.connection) apply(outcome);
  }

  async startSync(models?: string[]): Promise<void> {
    if (isModelSyncRunning(this.state)) return;
    this.set({ submitting: true, error: null, result: null });
    const server = api.baseUrl;
    const submission = { baseline: this.baseline ?? this.pending.get(server)?.baseline ?? null };
    this.pending.set(server, submission);
    const request = api.startModelSync(models).catch(error => {
      if (this.pending.get(server) === submission) this.pending.delete(server);
      throw error;
    });
    await this.observe(request, outcome => {
      if ('error' in outcome) {
        this.set({ submitting: false, error: outcome.error });
        return;
      }
      const { status } = outcome;
      this.set({ submitting: false, active: status.status === 'in_progress' ? status : this.state.active });
      this.poll();
    });
  }

  dismissResult(): void {
    this.set({ result: null, error: null });
  }

  private start(): void {
    if (this.started) return;
    this.started = true;
    api.onModelStateChange(() => this.onModelState());
    this.onModelState();
  }

  private onModelState(): void {
    const snapshot = api.modelStateSnapshot;
    if (snapshot.status !== 'connected') {
      this.reset();
      return;
    }
    const sync = snapshot.health?.model_sync;
    if (!sync || sync === this.lastHealthSync) return;
    this.lastHealthSync = sync;
    const submission = this.pending.get(api.baseUrl);
    this.baseline ??= submission?.baseline ?? sync.completed_sync_id;
    if (submission) submission.baseline ??= this.baseline;
    if (sync.completed_sync_id < this.baseline) {
      // The server restarted and its ids began again.
      this.pending.delete(api.baseUrl);
      this.baseline = sync.completed_sync_id;
    }
    if (sync.status === 'in_progress' || sync.completed_sync_id > this.baseline) this.poll();
  }

  private poll(): void {
    if (this.polling) return;
    this.polling = true;
    this.clearTimer();
    void this.observe(api.getModelSyncStatus(), outcome => {
      this.polling = false;
      if ('error' in outcome) {
        this.timer = setTimeout(() => this.poll(), RETRY_MS);
        this.set({ error: outcome.error });
        return;
      }
      const { status } = outcome;
      if (status.status === 'in_progress') {
        this.timer = setTimeout(() => this.poll(), POLL_MS);
        this.set({ active: status, error: null });
        return;
      }
      const completed = status.completed_sync_id ?? status.sync_id;
      const isNews = this.baseline === null || completed > this.baseline || this.state.active !== null;
      const submission = this.pending.get(api.baseUrl);
      if (submission && (submission.baseline === null || completed > submission.baseline)) {
        this.pending.delete(api.baseUrl);
      }
      this.baseline = completed;
      this.set({
        active: null,
        error: null,
        result: isNews && TERMINAL.has(status.status) ? status : this.state.result,
      });
      void api.refresh();
    });
  }

  private reset(): void {
    this.connection++;
    this.polling = false;
    this.clearTimer();
    this.baseline = null;
    this.lastHealthSync = undefined;
    if (this.state.active || this.state.submitting || this.state.result || this.state.error) {
      this.set({ active: null, result: null, submitting: false, error: null });
    }
  }

  private clearTimer(): void {
    if (this.timer === null) return;
    clearTimeout(this.timer);
    this.timer = null;
  }

  private set(patch: Partial<ModelSyncSnapshot>): void {
    this.state = { ...this.state, ...patch };
    this.listeners.forEach(listener => { try { listener(this.state); } catch {} });
  }
}

export const modelSyncStore = new ModelSyncStore();
