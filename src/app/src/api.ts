/**
 * Lemonade API client — typed wrapper around the lemond HTTP server.
 * Handles connection management, SSE streaming for chat completions
 * and model downloads, and health polling.
 */

import type { RecipeOptions } from './modelConfiguration';
import { COLLECTION_IMAGE_SIZE } from './features/collections/collectionImageConfig';
import {
  resumeVideoJob,
  runVideoJob,
  videoFileExtension,
  type VideoJobOptions,
  type VideoJobRecord,
  type VideoJobTransport,
} from './features/videoGeneration/videoJob';
import { buildChatContextUsage, collectChatTokenCounts, estimateChatContextUsage, newChatTokenCounts, withGeneratedContextUsage, type ChatContextUsage } from './features/chat/contextUsage';

function detectDefaultBaseUrl(): string {
  if (typeof window !== 'undefined' && window.location) {
    // When served by lemond at /app, window.location.origin IS the API server.
    // Detect this by checking for the lemond-injected window.api shim or /app path.
    const servedByLemond = window.location.pathname.startsWith('/app')
      || (window as any).api?.getServerPort;
    if (servedByLemond && window.location.port) {
      return `${window.location.protocol}//${window.location.hostname}:${window.location.port}`;
    }
  }
  return 'http://127.0.0.1:13305';
}

const DEFAULT_BASE_URL = process.env.LEMONADE_BASE_URL || detectDefaultBaseUrl();
const LS_BASE_URL = 'lemonade_base_url';
const LS_API_KEY = 'lemonade_api_key';

export interface ConnectionSnapshot {
  readonly apiUrl: string;
  readonly authenticationGeneration: number;
  readonly generation: number;
}

export class ObsoleteConnectionError extends Error {
  constructor() { super('Server connection changed; reopen the model options.'); }
}

export interface LemonadeRequestError extends Error {
  status?: number;
  url?: string;
  endpoint?: string;
  userMessage?: string;
  serverMessage?: string;
}

function isObject(value: unknown): value is Record<string, unknown> {
  return !!value && typeof value === 'object' && !Array.isArray(value);
}

/**
 * Generate the per-client session identifier using a cryptographically secure
 * source on every supported browser/WebView. randomUUID is preferred, while
 * getRandomValues provides a standards-compliant UUID v4 fallback.
 */
export function createSecureClientSessionId(): string {
  const cryptoApi = globalThis.crypto;
  if (!cryptoApi || typeof cryptoApi.getRandomValues !== 'function') {
    throw new Error('Secure random number generation is unavailable.');
  }
  if (typeof cryptoApi.randomUUID === 'function') {
    return cryptoApi.randomUUID();
  }

  const bytes = new Uint8Array(16);
  cryptoApi.getRandomValues(bytes);
  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;

  const hex = Array.from(bytes, byte => byte.toString(16).padStart(2, '0')).join('');
  return `${hex.slice(0, 8)}-${hex.slice(8, 12)}-${hex.slice(12, 16)}-${hex.slice(16, 20)}-${hex.slice(20)}`;
}

export function normalizeBaseUrl(raw: string): string {
  const trimmed = raw.trim();
  if (!trimmed) throw new Error('Server URL is required.');
  let parsed: URL;
  try {
    parsed = new URL(trimmed);
  } catch {
    throw new Error(`Invalid server URL: ${trimmed}`);
  }
  if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') {
    throw new Error('Server URL must start with http:// or https://.');
  }
  return parsed.toString().replace(/\/+$/, '');
}

export function friendlyErrorMessage(err: unknown): string {
  const e = err as LemonadeRequestError;
  if (e?.userMessage) return e.userMessage;
  if (e?.message) return e.message;
  return String(err || 'Unknown error');
}

function serverErrorMessage(responseText: string): string {
  const fallback = responseText.trim();
  if (!fallback) return '';

  try {
    const parsed = JSON.parse(responseText);
    if (typeof parsed?.error === 'string') return parsed.error;
    if (isObject(parsed?.error) && typeof parsed.error.message === 'string') {
      return parsed.error.message;
    }
    if (typeof parsed?.message === 'string') return parsed.message;
  } catch {
    // Plain-text server response.
  }

  return fallback;
}

function currentGuiOrigin(): string | null {
  if (typeof window === 'undefined' || !window.location) return null;
  const origin = String(window.location.origin || '').trim();
  return origin && origin !== 'null' ? origin : null;
}

export function originNotAllowedMessage(serverUrl: string, guiOrigin = currentGuiOrigin()): string {
  const originLabel = guiOrigin ? `"${guiOrigin}"` : 'this GUI origin';
  const setting = guiOrigin
    ? `LEMONADE_ALLOWED_ORIGINS=${guiOrigin}`
    : 'LEMONADE_ALLOWED_ORIGINS=<full GUI origin>';

  return `Lemonade Server at ${serverUrl} does not allow requests from ${originLabel}. `
    + `On the server, set ${setting} (including scheme, host, and port) and restart lemond. `
    + 'If the variable already contains origins, add this origin to its comma-separated list. '
    + 'Avoid "*" except in an isolated development environment.';
}

function normalizeLoadedModel(model: unknown): LoadedModel | null {
  if (!isObject(model)) return null;
  const modelName = String(model.model_name || model.name || '').trim();
  if (!modelName) return null;
  const launchCommand = Array.isArray(model.launch_command)
    ? model.launch_command.filter((value): value is string => typeof value === 'string')
    : [];
  return {
    model_name: modelName,
    checkpoint: String(model.checkpoint || ''),
    recipe: String(model.recipe || ''),
    device: String(model.device || ''),
    backend_url: String(model.backend_url || ''),
    pid: Number(model.pid || 0),
    type: String(model.type || 'unknown').toLowerCase(),
    last_use: Number(model.last_use || Date.now()),
    labels: Array.isArray(model.labels) ? model.labels.filter((value): value is string => typeof value === 'string') : undefined,
    capabilities: Array.isArray(model.capabilities) ? model.capabilities.filter((value): value is string => typeof value === 'string') : undefined,
    reasoning_effort_levels: Array.isArray(model.reasoning_effort_levels) ? model.reasoning_effort_levels.filter((value): value is string => typeof value === 'string') : undefined,
    input_modalities: Array.isArray(model.input_modalities) ? model.input_modalities.filter((value): value is string => typeof value === 'string') : undefined,
    output_modalities: Array.isArray(model.output_modalities) ? model.output_modalities.filter((value): value is string => typeof value === 'string') : undefined,
    recipe_options: isObject(model.recipe_options) ? model.recipe_options : undefined,
    launch_command: launchCommand.length > 0 ? launchCommand : undefined,
    pinned: typeof model.pinned === 'boolean' ? model.pinned : undefined,
  };
}

function normalizeHealth(data: unknown): HealthData {
  const obj = isObject(data) ? data : {};
  const loadedRaw = Array.isArray(obj.all_models_loaded) ? obj.all_models_loaded : [];
  const loaded = loadedRaw.map(normalizeLoadedModel).filter((m): m is LoadedModel => !!m);
  return {
    status: String(obj.status || 'unknown'),
    version: String(obj.version || 'unknown'),
    model_loaded: typeof obj.model_loaded === 'string' ? obj.model_loaded : null,
    websocket_port: Number(obj.websocket_port || 0),
    all_models_loaded: loaded,
    max_models: isObject(obj.max_models) ? obj.max_models as Record<string, number> : {},
    high_security: typeof obj.high_security === 'boolean' ? obj.high_security : undefined,
    model_sync: isObject(obj.model_sync) ? {
      status: String(obj.model_sync.status || 'idle') as HealthModelSync['status'],
      sync_id: Number(obj.model_sync.sync_id || 0),
      completed_sync_id: Number(obj.model_sync.completed_sync_id || 0),
    } : undefined,
    models_generation: typeof obj.models_generation === 'number' ? obj.models_generation : undefined,
  };
}

function normalizeModels(data: unknown): ModelsData {
  const obj = isObject(data) ? data : {};
  const rows = Array.isArray(data)
    ? data
    : (Array.isArray(obj.data) ? obj.data : []);

  const models = rows
    .filter(isObject)
    .map((raw): ModelInfo => {
      const model = { ...raw } as ModelInfo;
      const name = String((raw as any).model_name || raw.name || raw.id || '').trim();
      const labels = Array.isArray(raw.labels)
        ? raw.labels.map(label => String(label).trim().toLowerCase()).filter(Boolean)
        : [];
      const source = String((raw as any).source || (raw as any).registry_source || '').trim().toLowerCase();
      const serverOwnedCustom = name.startsWith('user.')
        || labels.includes('custom')
        || source === 'user'
        || source === 'user_models'
        || source === 'custom';

      if ((raw as any).custom === true || serverOwnedCustom) {
        (model as any).custom = true;
      }
      return model;
    });

  return { data: models };
}

function modelInfoKey(model: ModelInfo | null | undefined): string {
  if (!model) return '';
  return String((model as any).model_name || model.name || model.id || '').trim();
}


export function blobFromDataUrl(dataUrl: string): Blob {
  const match = /^data:([^;,]+)?(;base64)?,(.*)$/s.exec(dataUrl);
  if (!match) throw new Error('Expected an image data URL for editing.');
  const mime = match[1] || 'image/png';
  const isBase64 = Boolean(match[2]);
  const payload = match[3] || '';
  const binary = isBase64 ? atob(payload) : decodeURIComponent(payload);
  const bytes = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
  return new Blob([bytes], { type: mime });
}

export type ConnectionStatus = 'disconnected' | 'connecting' | 'connected';
export type ModelLoadArgumentSource = 'local-overrides' | 'server-config';

export interface HealthData {
  status: string;
  version: string;
  model_loaded: string | null;
  websocket_port: number;
  all_models_loaded: LoadedModel[];
  max_models: Record<string, number>;
  high_security?: boolean;
  model_sync?: HealthModelSync;
  models_generation?: number;
}

export interface LoadedModel {
  model_name: string;
  checkpoint: string;
  recipe: string;
  device: string;
  backend_url: string;
  pid: number;
  type: string;
  last_use: number;
  labels?: string[];
  capabilities?: string[];
  reasoning_effort_levels?: string[];
  input_modalities?: string[];
  output_modalities?: string[];
  recipe_options?: Record<string, unknown>;
  launch_command?: string[];
  pinned?: boolean;
}

/** Response shape of GET/POST/DELETE /api/v1/models/{id}/options. */
export interface ModelOptions {
  model_name: string;
  recipe: string;
  saved: Record<string, unknown>;
  effective: Record<string, unknown>;
  defaults: Record<string, unknown>;
  resolved_ctx_size: number;
  load_command: string;
}

export interface ModelInfo {
  id: string;
  name?: string;
  display_name?: string;
  labels?: string[];
  supported_backends?: string[];
  user_registered?: boolean;
  size?: number;
  recipes?: Record<string, unknown>[];
  [key: string]: unknown;
}

export interface ModelsData {
  data: ModelInfo[];
}

/** Server-owned update job; unrelated to /api/v1/pull download jobs. */
export interface ModelSyncStatus {
  status: 'idle' | 'in_progress' | 'success' | 'failed' | 'not_found';
  sync_id: number;
  completed_sync_id?: number;
  failed_models?: Record<string, string>;
  terminal_error?: string;
  progress?: { current_model?: string; percent?: number };
}

/** The `/health` summary of the server's model sync. */
export interface HealthModelSync {
  status: ModelSyncStatus['status'];
  sync_id: number;
  completed_sync_id: number;
}

/**
 * Canonical renderer-side snapshot of the server model registry and loaded
 * model state. Components subscribe to this instead of maintaining independent
 * copies and issuing their own startup requests.
 */
export interface ModelStateSnapshot {
  status: ConnectionStatus;
  health: HealthData | null;
  models: ModelsData | null;
  refreshing: boolean;
  error: string | null;
}

/** One physical file backing a model (from GET /api/v1/models/{id}/files). */
export interface ModelFileInfo {
  name: string;
  role: string;
  size_bytes: number;
  exists: boolean;
  path?: string;
}

/** Response shape of GET /api/v1/models/{id}/files. */
export interface ModelFilesResponse {
  model_id: string;
  files: ModelFileInfo[];
}

/** Real disk usage for the model-storage drive (bytes). */
export interface StorageInfo {
  usedBytes: number;
  totalBytes: number;
}

export interface CloudProviderRow {
  name: string;
  base_url: string;
  env_var: string;
  env_var_set: boolean;
  runtime_key_set: boolean;
  models_discovered: number;
  allow_insecure_http: boolean;
}

export interface DirectorySettings {
  modelsDir: string;
  extraModelsDir: string;
  canPersist: boolean;
}

export interface ChatCompletionStats {
  content: string;
  reasoning: string;
  /** Backend stop reason (e.g. "stop", "tool_calls", "length"). */
  finishReason?: string | null;
  id: string | null;
  tps: string;
  tpsEstimated?: boolean;
  ttft: string | null;
  tokens: number;
  reasoningTokens: number;
  reasoningElapsedMs: number | null;
  context?: ChatContextUsage;
  route?: Record<string, unknown> | null;
}

export interface LiveStreamStats {
  context?: ChatContextUsage;
  tps: number;
  tpsEstimated?: boolean;
  tokens: number;
  reasoningTokens: number;
  reasoningElapsedMs: number | null;
  elapsed: number;
  ttft: number | null;
}

export interface ChatCompletionCallbacks {
  onToken?: (token: string, fullContent: string) => void;
  onReasoning?: (token: string, fullReasoning: string) => void;
  onStats?: (stats: LiveStreamStats) => void;
  onDone?: (stats: ChatCompletionStats) => void;
  /** Request backend token usage. */
  includeUsage?: boolean;
  onToolCalls?: (toolCalls: Array<{ id: string; type: 'function'; function: { name: string; arguments: string } }>) => void;
  onError?: (err: Error) => void;
  params?: Record<string, unknown>;
  tools?: Array<Record<string, unknown>>;
  signal?: AbortSignal;
}

export interface PullCallbacks {
  onProgress?: (data: { percent?: number; [key: string]: unknown }) => void;
  onComplete?: (data: Record<string, unknown>) => void;
  onError?: (err: Error) => void;
  signal?: AbortSignal;
}

export interface DownloadProgressEvent {
  id?: string;
  type?: 'model' | 'backend' | string;
  model_name?: string;
  name?: string;
  status?: 'downloading' | 'paused' | 'completed' | 'error' | 'cancelled' | string;
  running?: boolean;
  created_at?: number | string;
  createdAt?: number | string;
  started_at?: number | string;
  startedAt?: number | string;
  start_time?: number | string;
  startTime?: number | string;
  file?: string;
  file_index?: number;
  total_files?: number;
  bytes_downloaded?: number;
  bytes_total?: number;
  percent?: number;
  total_download_size?: number;
  cumulative_bytes_downloaded?: number;
  overall_bytes_downloaded?: number;
  completed_files_bytes?: number;
  complete?: boolean;
  error?: string;
  [key: string]: unknown;
}

function downloadPayloadStatus(data: unknown): string {
  if (!isObject(data)) return '';
  return String(data.status || '').toLowerCase();
}

function downloadPayloadErrorMessage(data: unknown): string | null {
  if (!isObject(data)) return null;
  const status = downloadPayloadStatus(data);
  const message = data.message || data.detail;
  const statusCode = Number(
    data.status_code
    ?? data.statusCode
    ?? data.http_status
    ?? data.httpStatus
    ?? data.code
    ?? data.error_code
    ?? data.errorCode
    ?? (/^\d{3}$/.test(status) ? status : NaN),
  );
  const messageText = typeof message === 'string' ? message.trim() : '';

  const rawError = data.error;
  let errorText = '';
  if (typeof rawError === 'string' && rawError.trim()) {
    errorText = rawError.trim();
  } else if (isObject(rawError)) {
    const nested = rawError.message || rawError.error || rawError.detail;
    if (typeof nested === 'string' && nested.trim()) errorText = nested.trim();
  }

  const textLooksLike404 = /(^|\D)404(\D|$)|not[ _-]?found/i.test(`${status} ${messageText} ${errorText}`);
  const failed = Boolean(errorText)
    || status === 'error'
    || status === 'failed'
    || status === 'failure'
    || status === 'not_found'
    || status === 'not-found'
    || data.ok === false
    || (Number.isFinite(statusCode) && statusCode >= 400)
    || textLooksLike404;

  if (!failed) return null;
  const detail = errorText || messageText;
  if (Number.isFinite(statusCode) && statusCode >= 400) {
    if (detail && !new RegExp(`(^|\\D)${statusCode}(\\D|$)`).test(detail)) {
      return `HTTP ${statusCode}: ${detail}`;
    }
    return detail || `Download failed with HTTP ${statusCode}.`;
  }
  return detail || 'Download failed.';
}

function downloadPayloadCompleted(data: unknown): boolean {
  if (!isObject(data)) return false;
  if (downloadPayloadErrorMessage(data)) return false;
  const status = downloadPayloadStatus(data);
  return data.complete === true || status === 'completed' || status === 'complete' || status === 'success' || status === 'done';
}

export interface PullVariant {
  name: string;
  primary_file: string;
  draft_file?: string;
  files: string[];
  sharded: boolean;
  size_bytes: number;
}

export type ModelRegistryProvider = 'huggingface' | 'modelscope';

export interface PullVariantsResult {
  checkpoint: string;
  source?: ModelRegistryProvider;
  recipe: string;
  repo_kind: string;
  suggested_name: string;
  suggested_labels: string[];
  mmproj_files: string[];
  variants: PullVariant[];
  capabilities?: string[];
  input_modalities?: string[];
  output_modalities?: string[];
  metadata?: Record<string, unknown>;
  gguf_metadata?: Record<string, unknown>;
}

export interface StatsData {
  input_tokens: number;
  output_tokens: number;
  time_to_first_token: number;
  tokens_per_second: number;
  request_count_total?: number;
  decode_token_times: number[];
  prompt_tokens: number;
  live?: {
    active_requests: number;
    estimated_tokens_per_second: number;
  };
}

export interface SystemGpuStats {
  id: string;
  vendor: string;
  name: string;
  memory_type: 'dedicated' | 'shared' | 'unknown';
  gpu_percent: number | null;
  memory_total_gb: number | null;
  memory_used_gb: number | null;
}

export interface SystemStatsData {
  cpu_percent: number | null;
  memory_gb: number | null;
  gpu_percent: number | null;
  vram_gb: number | null;
  npu_percent: number | null;
  primary_gpu_id?: string | null;
  gpus?: SystemGpuStats[];
}

export interface SlotTimings {
  prompt_n: number;
  prompt_ms: number;
  prompt_per_token_ms: number;
  prompt_per_second: number;
  predicted_n: number;
  predicted_ms: number;
  predicted_per_token_ms: number;
  predicted_per_second: number;
}

export type JobStatus = 'queued' | 'running' | 'paused' | 'interrupted' | 'completed' | 'failed';

export interface JobStep {
  id: string;
  op: string;
  status: 'pending' | 'running' | 'completed' | 'failed' | 'skipped' | string;
  duration_ms?: number;
  error?: string;
  output?: unknown;
}

export interface JobRecord {
  id: string;
  name: string;
  status: JobStatus;
  inputs?: Record<string, unknown>;
  context: Record<string, unknown>;
  cursor?: string;
  steps: JobStep[];
  created_at?: string;
}

export interface SlotData {
  id: number;
  n_ctx: number;
  n_decoded?: number;
  next_token?: { n_decoded?: number } | Array<{ n_decoded?: number }>;
  n_prompt_tokens: number;
  n_prompt_tokens_processed: number;
  state: number | string;
  is_processing?: boolean;
  model: string;
  temperature: number;
  top_k: number;
  top_p: number;
  cache_tokens?: number[] | number;
  n_cache_tokens?: number;
  timings?: SlotTimings;
  prompt: string;
  truncated: boolean;
  stopped_eos: boolean;
  stopped_word: boolean;
  stopped_limit: boolean;
}

export interface LogEntry {
  seq: number;
  timestamp: string;
  severity: string;
  tag: string;
  line: string;
}

export interface LogStreamCallbacks {
  onConnected?: () => void;
  onDisconnected?: () => void;
  onError?: (message: string) => void;
  onSnapshot?: (entries: LogEntry[]) => void;
  onEntry?: (entry: LogEntry) => void;
}

export interface LogStreamHandle {
  close: () => void;
}

export interface RealtimeTranscriptionCallbacks {
  onConnected?: () => void;
  onDisconnected?: () => void;
  onError?: (message: string) => void;
  onSpeechEvent?: (event: 'started' | 'stopped') => void;
  onTranscription?: (text: string, isFinal: boolean) => void;
  onAudioBufferCleared?: () => void;
}

export interface RealtimeTranscriptionHandle {
  sendAudio: (base64Audio: string) => void;
  commitAudio: () => void;
  clearAudio: () => void;
  close: () => void;
  isConnected: () => boolean;
}


export type McpTransport = 'streamable-http' | 'stdio' | 'builtin';

export interface McpToolDefinition {
  name: string;
  title?: string;
  description?: string;
  inputSchema?: Record<string, unknown>;
}

export interface McpServerConfig {
  id: string;
  name: string;
  transport: McpTransport;
  url?: string;
  bearer_token?: string;
  allow_insecure_http?: boolean;
  command?: string;
  args?: string[];
  env?: Record<string, string>;
  working_dir?: string;
  timeout_ms?: number;
  enabled?: boolean;
}

export interface McpServerState extends McpServerConfig {
  status: string;
  connected: boolean;
  last_error?: string;
  protocol_version?: string;
  server_info?: Record<string, unknown>;
  capabilities?: Record<string, unknown>;
  tools?: McpToolDefinition[];
}

export interface McpToolCatalogEntry {
  server_id: string;
  server_name: string;
  name: string;
  chat_name: string;
  title?: string;
  description?: string;
  inputSchema?: Record<string, unknown>;
  tool?: McpToolDefinition;
  openai_tool?: Record<string, unknown>;
}

export interface McpToolCallResponse {
  server_id: string;
  tool: string;
  result: Record<string, unknown>;
}

export type LemonadeRequestInit = Omit<RequestInit, 'body'> & {
  body?: unknown;
  includeSessionHeaders?: boolean;
  /** Select which Lemonade credential is sent. Internal control routes use admin auth. */
  auth?: 'api' | 'admin' | 'none';
  /** Send the request to this server instead of the current connection settings. */
  server?: LemonadeServerTarget;
};

export interface LemonadeServerTarget {
  baseUrl: string;
  apiKey: string;
}

/** Enough to find a video job again on the server that created it. */
export interface VideoJobRef {
  id: string;
  baseUrl: string;
  model: string;
}

export type VideoGenerationControl = Pick<VideoJobOptions, 'signal' | 'onStatus'> & {
  onJob?: (job: VideoJobRef) => void;
};

export interface VideoGenerationResult {
  url: string;
  blob: Blob;
  filename: string;
  record: VideoJobRecord;
}

function videoJobKey(baseUrl: string, id: string): string {
  return `${baseUrl}\n${id}`;
}

export type LemonadeContextDefault = number | 'auto';

export type ChatMessageContent = string | null | Array<
  | { type: 'text'; text: string }
  | { type: 'image_url'; image_url: { url: string } }
  | { type: 'input_audio'; input_audio: { data: string; format: string } }
>;

export interface ChatMessage {
  role: 'system' | 'user' | 'assistant' | 'tool';
  content: ChatMessageContent;
  tool_calls?: Array<{
    id: string;
    type: 'function';
    function: { name: string; arguments: string };
  }>;
  tool_call_id?: string;
}

type StatusListener = (status: ConnectionStatus) => void;
type ModelStateListener = () => void;


type HostSettingsApi = {
  isWebApp?: boolean;
  getSettings?: () => Promise<unknown>;
  saveSettings?: (settings: unknown) => Promise<unknown>;
  getServerBaseUrl?: () => Promise<string | null | undefined>;
  getServerAPIKey?: () => Promise<string | null | undefined>;
};

function getHostSettingsApi(): HostSettingsApi | null {
  if (typeof window === 'undefined') return null;
  return ((window as unknown as { api?: HostSettingsApi }).api || null);
}

async function waitForHostSettingsApi(): Promise<HostSettingsApi | null> {
  for (let i = 0; i < 20; i++) {
    const hostApi = getHostSettingsApi();
    if (hostApi) return hostApi;
    await new Promise(resolve => setTimeout(resolve, 50));
  }
  return null;
}

function safeGetLocalStorage(key: string): string | null {
  try {
    return typeof localStorage !== 'undefined' ? localStorage.getItem(key) : null;
  } catch {
    return null;
  }
}

function safeSetLocalStorage(key: string, value: string): boolean {
  try {
    if (typeof localStorage === 'undefined') return false;
    localStorage.setItem(key, value);
    return true;
  } catch {
    return false;
  }
}

function safeRemoveLocalStorage(key: string): boolean {
  try {
    if (typeof localStorage === 'undefined') return true;
    localStorage.removeItem(key);
    return localStorage.getItem(key) === null;
  } catch {
    return false;
  }
}

function typedStringSetting(value: string): { value: string; useDefault: boolean } {
  return { value, useDefault: value.trim().length === 0 };
}

function typedSettingString(settings: unknown, key: string): string {
  if (!isObject(settings)) return '';
  const raw = settings[key];
  if (!isObject(raw)) return '';
  return typeof raw.value === 'string' ? raw.value : '';
}

function mergeConnectionSettings(settings: unknown, baseUrl: string, apiKey: string): Record<string, unknown> {
  const current = isObject(settings) ? { ...settings } : {};
  return {
    ...current,
    baseURL: typedStringSetting(baseUrl),
    apiKey: typedStringSetting(apiKey),
  };
}

function normalizeCloudProviderRow(value: unknown): CloudProviderRow | null {
  if (!isObject(value)) return null;
  const name = String(value.name || '').trim();
  if (!name) return null;
  return {
    name,
    base_url: typeof value.base_url === 'string' ? value.base_url : '',
    env_var: typeof value.env_var === 'string' ? value.env_var : '',
    env_var_set: value.env_var_set === true,
    runtime_key_set: value.runtime_key_set === true,
    models_discovered: typeof value.models_discovered === 'number' ? value.models_discovered : 0,
    allow_insecure_http: value.allow_insecure_http === true,
  };
}

export interface ConnectionSettingsSaveResult {
  apiKeyPersisted: boolean;
}

class LemonadeAPI {
  private _status: ConnectionStatus = 'disconnected';
  private _lastConnectionError: string | null = null;
  private _listeners: StatusListener[] = [];
  private _modelStateListeners = new Set<ModelStateListener>();
  private _modelsChangedListeners: Array<() => void> = [];
  private _healthData: HealthData | null = null;
  private _healthDataSignature = '';
  private _serverModelsGeneration: number | null = null;
  private _modelsData: ModelsData | null = null;
  private _modelsDataSignature = '';
  private _modelsFetchRevision = 0;
  private _systemInfoData: Record<string, unknown> | null = null;
  private _systemInfoFetchedAt = 0;
  private _systemInfoListeners = new Set<(info: Record<string, unknown>) => void>();
  private _systemInfoInFlight: Promise<Record<string, unknown>> | null = null;
  private _systemInfoGeneration = 0;
  private _systemInfoServer: string | null = null;
  private _serverChangeListeners = new Set<() => void>();
  private _connectionId = 0;
  private _modelStateSnapshot: ModelStateSnapshot = {
    status: 'disconnected',
    health: null,
    models: null,
    refreshing: false,
    error: null,
  };
  private _modelsRequestInFlight = new Map<
    boolean,
    { mutationRevision: number; request: Promise<ModelsData> }
  >();
  private _modelsMutationRevision = 0;
  private _refreshInFlight: Promise<{ health: HealthData; models: ModelsData } | null> | null = null;
  private _refreshGenerationInFlight = -1;
  private _connectInFlight: Promise<boolean> | null = null;
  private _refreshQueued = false;
  private _modelStateGeneration = 0;
  private _pollTimer: ReturnType<typeof setInterval> | null = null;
  private _sessionApiKey = '';
  private _sessionAdminApiKey = '';
  private _apiKeyPersisted = false;
  private _videoJobKeys = new Map<string, string>();
  private _hostBaseUrl: string | null = null;
  private _connectionSettingsPromise: Promise<void> | null = null;
  private _connectionGeneration = 0;
  private _authenticationGeneration = 0;
  private _connectionApiUrl: string | null = null;
  private _connectionCredential = '';
  private _connectionListeners = new Set<(snapshot: ConnectionSnapshot) => void>();
  public readonly clientSessionId: string = createSecureClientSessionId();
  public sessionHeadersEnabled = false;
  public onSessionHeadersFailed?: () => void;

  // ── Config ──────────────────────────────────────────────────────
  // Remembered browser API keys belong to this browser origin's localStorage.
  // The desktop app continues to use native app settings for remembered keys.
  // Neither kind of client writes its connection key to the lemond server.

  get baseUrl(): string {
    try {
      const hasExplicitUrl = Boolean(this._hostBaseUrl || safeGetLocalStorage(LS_BASE_URL));
      const raw = normalizeBaseUrl(this._hostBaseUrl || safeGetLocalStorage(LS_BASE_URL) || DEFAULT_BASE_URL);
      // On mobile, window.location.hostname is the PC's LAN IP (e.g. 192.168.3.35).
      // Substitute it when the configured host is localhost/127.0.0.1 so that all
      // API calls and WebSocket connections resolve to the serving machine, not the phone.
      // *.localhost is always loopback; Tauri on Windows serves the UI from tauri.localhost
      // and intercepts every request to that host, so substituting it would never reach lemond.
      const parsed = new URL(raw);
      const hasBuildTimeOverride = Boolean(process.env.LEMONADE_BASE_URL);
      if (!hasExplicitUrl && !hasBuildTimeOverride && (parsed.hostname === 'localhost' || parsed.hostname === '127.0.0.1') && typeof window !== 'undefined') {
        const winHost = window.location.hostname;
        if (winHost && winHost !== 'localhost' && !winHost.endsWith('.localhost') && winHost !== '127.0.0.1' && winHost !== '[::1]' && winHost !== '::1') {
          parsed.hostname = winHost;
        }
      }
      return parsed.toString().replace(/\/+$/, '');
    } catch {
      return DEFAULT_BASE_URL;
    }
  }

  set baseUrl(url: string) {
    const previous = this.baseUrl;
    const normalized = normalizeBaseUrl(url);
    this._hostBaseUrl = normalized;
    safeSetLocalStorage(LS_BASE_URL, normalized);
    this._noteServerChange(previous);
    this._syncConnection();
  }

  get connectionId(): number { return this._connectionId; }

  onServerChange(fn: () => void): () => void {
    this._serverChangeListeners.add(fn);
    return () => { this._serverChangeListeners.delete(fn); };
  }

  private _noteServerChange(previous: string, previousKey = this._sessionApiKey): void {
    if (this.baseUrl === previous && this._sessionApiKey === previousKey) return;
    this._connectionId++;
    this._systemInfoGeneration++;
    this._systemInfoInFlight = null;
    this._systemInfoFetchedAt = 0;
    this._serverChangeListeners.forEach(fn => { try { fn(); } catch {} });
  }

  private _syncConnection(): void {
    const apiUrl = `${this.baseUrl}/api/v1`;
    const credential = this._sessionApiKey;
    const first = this._connectionApiUrl === null;
    const urlChanged = apiUrl !== this._connectionApiUrl;
    const credentialChanged = credential !== this._connectionCredential;
    this._connectionApiUrl = apiUrl;
    this._connectionCredential = credential;
    if (first || (!urlChanged && !credentialChanged)) return;
    if (credentialChanged) this._authenticationGeneration += 1;
    this._connectionGeneration += 1;
    this._systemInfoGeneration++;
    this._systemInfoInFlight = null;
    this._systemInfoData = null;
    this._systemInfoFetchedAt = 0;
    this._modelsRequestInFlight.clear();
    const snapshot = this.connectionSnapshot();
    this._connectionListeners.forEach(listener => { try { listener(snapshot); } catch {} });
  }

  connectionSnapshot(): ConnectionSnapshot {
    this._syncConnection();
    return Object.freeze({
      apiUrl: this._connectionApiUrl as string,
      authenticationGeneration: this._authenticationGeneration,
      generation: this._connectionGeneration,
    });
  }

  assertCurrentConnection(snapshot: ConnectionSnapshot): void {
    if (!this.isCurrentConnection(snapshot)) throw new ObsoleteConnectionError();
  }

  isCurrentConnection(snapshot: ConnectionSnapshot): boolean {
    const current = this.connectionSnapshot();
    return snapshot.generation === current.generation && snapshot.apiUrl === current.apiUrl
      && snapshot.authenticationGeneration === current.authenticationGeneration;
  }

  onConnectionChange(listener: (snapshot: ConnectionSnapshot) => void): () => void {
    this._connectionListeners.add(listener);
    return () => { this._connectionListeners.delete(listener); };
  }

  async fetchForConnection(snapshot: ConnectionSnapshot, endpoint: string, options?: RequestInit): Promise<Response> {
    this.assertCurrentConnection(snapshot);
    const headers = new Headers(options?.headers);
    if (this.apiKey) headers.set('Authorization', `Bearer ${this.apiKey}`);
    const response = await fetch(`${snapshot.apiUrl}/${endpoint.replace(/^\/+/, '')}`, { ...options, headers });
    this.assertCurrentConnection(snapshot);
    return response;
  }

  get apiKey(): string {
    return this._sessionApiKey;
  }

  set apiKey(key: string) {
    this.setSessionApiKey(key);
  }

  /**
   * Credential for /internal/* routes. Lemonade defaults the server-side admin
   * key to the regular API key, so an empty explicit admin key intentionally
   * falls back to the current API key.
   */
  get adminApiKey(): string {
    return this._sessionAdminApiKey || this._sessionApiKey;
  }

  get explicitAdminApiKey(): string {
    return this._sessionAdminApiKey;
  }

  setSessionAdminApiKey(key: string): void {
    this._sessionAdminApiKey = key.trim();
  }

  get isApiKeyPersisted(): boolean {
    return this._apiKeyPersisted;
  }

  get canPersistApiKey(): boolean {
    const hostApi = getHostSettingsApi();
    if (hostApi && hostApi.isWebApp !== true) {
      return Boolean(hostApi.getSettings && hostApi.saveSettings);
    }
    try {
      if (typeof window === 'undefined' || typeof localStorage === 'undefined') return false;
      localStorage.getItem(LS_API_KEY); // Storage access may throw in restricted browsers.
      return true;
    } catch {
      return false;
    }
  }

  async loadConnectionSettings(): Promise<void> {
    if (this._connectionSettingsPromise) return this._connectionSettingsPromise;

    this._connectionSettingsPromise = (async () => {
      const hostApi = await waitForHostSettingsApi();
      if (!hostApi || hostApi.isWebApp) {
        this.setSessionApiKey(safeGetLocalStorage(LS_API_KEY) || '');
        this._apiKeyPersisted = Boolean(this._sessionApiKey);
      } else {
        // Native clients must continue to use their host settings, not browser storage.
        safeRemoveLocalStorage(LS_API_KEY);
      }
      if (!hostApi) return;

      if (hostApi.getSettings) {
        const settings = await hostApi.getSettings();
        const baseUrl = typedSettingString(settings, 'baseURL');
        const apiKey = typedSettingString(settings, 'apiKey');
        // Fallback: web-app mock provides apiUrl as a plain string (not typed setting)
        const fallbackUrl = !baseUrl.trim() && isObject(settings) && typeof (settings as any).apiUrl === 'string'
          ? (settings as any).apiUrl.trim()
          : '';
        const resolvedUrl = baseUrl.trim() || fallbackUrl;
        if (resolvedUrl) {
          const previous = this.baseUrl;
          this._hostBaseUrl = normalizeBaseUrl(resolvedUrl);
          safeSetLocalStorage(LS_BASE_URL, this._hostBaseUrl);
          this._noteServerChange(previous);
        }
        // The lemond browser shim stores settings in localStorage. Remove any
        // key saved by an earlier GUI version, but preserve non-secret settings.
        if (hostApi.isWebApp && apiKey && hostApi.saveSettings) {
          await hostApi.saveSettings(mergeConnectionSettings(settings, resolvedUrl, ''));
        }
        if (!hostApi.isWebApp) {
          this.setSessionApiKey(apiKey);
          this._apiKeyPersisted = Boolean(apiKey);
        }
        return;
      }

      if (hostApi.getServerBaseUrl) {
        const baseUrl = await hostApi.getServerBaseUrl();
        if (typeof baseUrl === 'string' && baseUrl.trim()) {
          const previous = this.baseUrl;
          this._hostBaseUrl = normalizeBaseUrl(baseUrl);
          safeSetLocalStorage(LS_BASE_URL, this._hostBaseUrl);
          this._noteServerChange(previous);
        }
      }
      if (hostApi.getServerAPIKey && !hostApi.isWebApp) {
        const apiKey = await hostApi.getServerAPIKey();
        this.setSessionApiKey(typeof apiKey === 'string' ? apiKey : '');
        this._apiKeyPersisted = Boolean(this._sessionApiKey);
      }
    })().catch(err => {
      this._connectionSettingsPromise = null;
      throw err;
    });

    return this._connectionSettingsPromise;
  }

  async saveConnectionSettings(baseUrl: string, apiKey: string, rememberApiKey: boolean): Promise<ConnectionSettingsSaveResult> {
    const previous = this.baseUrl;
    const previousKey = this._sessionApiKey;
    const normalized = normalizeBaseUrl(baseUrl);
    this._hostBaseUrl = normalized;
    this._sessionApiKey = apiKey;
    safeSetLocalStorage(LS_BASE_URL, normalized);
    this._noteServerChange(previous, previousKey);

    const hostApi = await waitForHostSettingsApi();
    if (!hostApi || hostApi.isWebApp) {
      // Browser secrets are opt-in and local to this browser origin. Never put
      // them in the web host shim's general "lemonade-settings" object.
      const saved = rememberApiKey && Boolean(apiKey) && this.canPersistApiKey
        ? safeSetLocalStorage(LS_API_KEY, apiKey)
        : false;
      if (!saved && !safeRemoveLocalStorage(LS_API_KEY) && this._apiKeyPersisted) {
        throw new Error('Could not remove the remembered API key from browser storage. Re-enable site storage or clear browser site data.');
      }
      this._apiKeyPersisted = saved;
      if (hostApi?.getSettings && hostApi.saveSettings) {
        const currentSettings = await hostApi.getSettings();
        await hostApi.saveSettings(mergeConnectionSettings(currentSettings, normalized, ''));
      }
      return { apiKeyPersisted: saved };
    }

    safeRemoveLocalStorage(LS_API_KEY);
    if (!hostApi.getSettings || !hostApi.saveSettings) {
      this._apiKeyPersisted = false;
      return { apiKeyPersisted: false };
    }
    const persistedApiKey = rememberApiKey ? apiKey : '';
    const currentSettings = await hostApi.getSettings();
    await hostApi.saveSettings(mergeConnectionSettings(currentSettings, normalized, persistedApiKey));
    this._apiKeyPersisted = Boolean(persistedApiKey);
    return { apiKeyPersisted: this._apiKeyPersisted };
  }

  async clearConnectionSettings(): Promise<void> {
    const previous = this.baseUrl;
    const previousKey = this._sessionApiKey;
    this._hostBaseUrl = null;
    this._sessionApiKey = '';
    this._sessionAdminApiKey = '';
    this._apiKeyPersisted = false;
    safeRemoveLocalStorage(LS_BASE_URL);
    safeRemoveLocalStorage(LS_API_KEY);
    this._noteServerChange(previous, previousKey);

    const hostApi = await waitForHostSettingsApi();
    if (hostApi?.getSettings && hostApi?.saveSettings) {
      const currentSettings = await hostApi.getSettings();
      await hostApi.saveSettings(mergeConnectionSettings(currentSettings, '', ''));
    }
  }

  async loadDirectorySettings(): Promise<DirectorySettings> {
    const config = await this.getRuntimeConfig();
    const configuredModelsDir = typeof config.models_dir === 'string' ? config.models_dir : '';
    return {
      modelsDir: configuredModelsDir === 'auto' ? '' : configuredModelsDir,
      extraModelsDir: typeof config.extra_models_dir === 'string' ? config.extra_models_dir : '',
      canPersist: true,
    };
  }

  async saveDirectorySettings(modelsDir: string, extraModelsDir: string): Promise<DirectorySettings> {
    await this._json('/internal/set', {
      method: 'POST',
      body: {
        models_dir: modelsDir.trim() ? modelsDir : 'auto',
        extra_models_dir: extraModelsDir.trim() ? extraModelsDir : '',
      },
    });
    await this.refresh();
    return { modelsDir, extraModelsDir, canPersist: true };
  }

  setSessionApiKey(key: string): void {
    const previousKey = this._sessionApiKey;
    this._sessionApiKey = key;
    this._noteServerChange(this.baseUrl, previousKey);
  }

  clearStoredApiKey(): void {
    safeRemoveLocalStorage(LS_API_KEY);
  }

  // ── Connection status ───────────────────────────────────────────

  get status(): ConnectionStatus { return this._status; }
  get lastConnectionError(): string | null { return this._lastConnectionError; }
  get isConnected(): boolean { return this._status === 'connected'; }
  get healthData(): HealthData | null { return this._healthData; }
  get highSecurity(): boolean | undefined { return this._healthData?.high_security; }
  get modelsData(): ModelsData | null { return this._modelsData; }
  get systemInfoData(): Record<string, unknown> | null {
    return this._systemInfoServer === this.baseUrl ? this._systemInfoData : null;
  }
  get modelStateSnapshot(): ModelStateSnapshot { return this._modelStateSnapshot; }

  get loadedModels(): LoadedModel[] {
    return Array.isArray(this._healthData?.all_models_loaded) ? this._healthData!.all_models_loaded : [];
  }

  get allModels(): ModelInfo[] {
    return Array.isArray(this._modelsData?.data) ? this._modelsData!.data : [];
  }

  onStatusChange(fn: StatusListener): () => void {
    this._listeners.push(fn);
    return () => { this._listeners = this._listeners.filter(f => f !== fn); };
  }

  onModelStateChange(fn: ModelStateListener): () => void {
    this._modelStateListeners.add(fn);
    return () => { this._modelStateListeners.delete(fn); };
  }

  onModelsChanged(fn: () => void): () => void {
    this._modelsChangedListeners.push(fn);
    return () => { this._modelsChangedListeners = this._modelsChangedListeners.filter(f => f !== fn); };
  }

  onSystemInfoChange(fn: (info: Record<string, unknown>) => void): () => void {
    this._systemInfoListeners.add(fn);
    return () => { this._systemInfoListeners.delete(fn); };
  }

  private _notifyModelsChanged(): void {
    this._modelsMutationRevision += 1;
    this._modelStateGeneration += 1;
    this._modelsChangedListeners.forEach(fn => { try { fn(); } catch {} });
    if (this.isConnected) void this.refresh();
  }

  private _setStatus(s: ConnectionStatus): void {
    const changed = this._status !== s;
    this._status = s;
    if (changed && s === 'disconnected') {
      this._serverModelsGeneration = null;
      this._systemInfoGeneration++;
      this._systemInfoInFlight = null;
      this._systemInfoFetchedAt = 0;
    }
    if (changed) this._listeners.forEach(fn => { try { fn(s); } catch {} });
    this._publishModelState();
  }

  private _setModelStateRefreshing(refreshing: boolean): void {
    if (this._modelStateSnapshot.refreshing === refreshing) return;
    this._modelStateSnapshot = { ...this._modelStateSnapshot, refreshing };
    this._modelStateListeners.forEach(fn => { try { fn(); } catch {} });
  }

  private _publishModelState(): void {
    const next: ModelStateSnapshot = {
      status: this._status,
      health: this._healthData,
      models: this._modelsData,
      refreshing: this._modelStateSnapshot.refreshing,
      error: this._lastConnectionError,
    };
    const current = this._modelStateSnapshot;
    if (
      current.status === next.status
      && current.health === next.health
      && current.models === next.models
      && current.refreshing === next.refreshing
      && current.error === next.error
    ) return;
    this._modelStateSnapshot = next;
    this._modelStateListeners.forEach(fn => { try { fn(); } catch {} });
  }

  // ── Fetch wrapper ───────────────────────────────────────────────

  private _headers(
    extra?: Record<string, string>,
    includeSessionHeaders?: boolean,
    auth: 'api' | 'admin' | 'none' = 'api',
    server?: LemonadeServerTarget,
  ): Record<string, string> {
    const h: Record<string, string> = { ...(extra || {}) };
    const apiKey = server ? server.apiKey : this.apiKey;
    const credential = auth === 'admin' ? this.adminApiKey : auth === 'api' ? apiKey : '';
    if (credential) h['Authorization'] = `Bearer ${credential}`;

    if (includeSessionHeaders && this.sessionHeadersEnabled) {
      h['X-Client-Session-Id'] = this.clientSessionId;

    }

    return h;
  }

  private async _fetch(path: string, opts: LemonadeRequestInit = {}): Promise<Response> {
    const endpoint = path.startsWith('/') ? path : `/${path}`;
    const { includeSessionHeaders, auth = 'api', server, ...requestOpts } = opts;
    const url = `${server ? server.baseUrl : this.baseUrl}${endpoint}`;
    const extraHeaders = requestOpts.headers instanceof Headers
      ? Object.fromEntries(requestOpts.headers.entries())
      : (Array.isArray(requestOpts.headers) ? Object.fromEntries(requestOpts.headers) : (requestOpts.headers as Record<string, string> | undefined));
    const headers = this._headers(extraHeaders, includeSessionHeaders, auth, server);
    const method = (requestOpts.method || 'GET').toUpperCase();

    let processedOpts: Omit<LemonadeRequestInit, 'includeSessionHeaders' | 'auth'> = { ...requestOpts };
    if (requestOpts.body && typeof requestOpts.body === 'object' &&
        !(requestOpts.body instanceof FormData) &&
        !(requestOpts.body instanceof ReadableStream) &&
        !(requestOpts.body instanceof Blob)) {
      headers['Content-Type'] = headers['Content-Type'] || 'application/json';
      processedOpts = { ...requestOpts, body: JSON.stringify(requestOpts.body) };
    }

    let resp: Response;
    try {
      resp = await fetch(url, { ...processedOpts, headers } as RequestInit);
    } catch (cause) {
      if (processedOpts.signal?.aborted) {
        throw cause;
      }
      if (includeSessionHeaders && this.sessionHeadersEnabled
          && (method === 'GET' || method === 'HEAD' || method === 'OPTIONS')) {
        try {
          const fallbackHeaders = this._headers(extraHeaders, false, auth, server);
          if (processedOpts.body && headers['Content-Type'] === 'application/json') {
            fallbackHeaders['Content-Type'] = 'application/json';
          }
          resp = await fetch(url, { ...processedOpts, headers: fallbackHeaders } as RequestInit);
          if (resp.ok) {
            this.sessionHeadersEnabled = false;
            this.onSessionHeadersFailed?.();
          }
        } catch {
          const err = new Error(`${method} ${url} could not be reached. ${cause instanceof Error ? cause.message : String(cause)}`) as LemonadeRequestError;
          err.url = url;
          err.endpoint = endpoint;
          err.userMessage = `Could not reach ${url}. Check that lemond is running and the URL is correct.`;
          throw err;
        }
      } else {
        const err = new Error(`${method} ${url} could not be reached. ${cause instanceof Error ? cause.message : String(cause)}`) as LemonadeRequestError;
        err.url = url;
        err.endpoint = endpoint;
        err.userMessage = `Could not reach ${url}. Check that lemond is running and the URL is correct.`;
        throw err;
      }
    }

    if (!resp.ok && includeSessionHeaders && this.sessionHeadersEnabled
        && (resp.status === 400 || resp.status === 401 || resp.status === 403 || resp.status === 405)) {
      // Do not replay non-idempotent requests for ordinary validation/auth errors.
      // Only an explicit complaint about our custom header warrants a fallback.
      const errorBody = await resp.clone().text().catch(() => '');
      if (/x[-_]client[-_]session[-_]id|client[-_]session[-_]id/i.test(errorBody)) {
        try {
          const fallbackHeaders = this._headers(extraHeaders, false, auth, server);
          if (processedOpts.body && headers['Content-Type'] === 'application/json') {
            fallbackHeaders['Content-Type'] = 'application/json';
          }
          const retryResp = await fetch(url, { ...processedOpts, headers: fallbackHeaders } as RequestInit);
          if (retryResp.ok) {
            resp = retryResp;
            this.sessionHeadersEnabled = false;
            this.onSessionHeadersFailed?.();
          }
        } catch {}
      }
    }

    if (!resp.ok) {
      const text = await resp.text().catch(() => '');
      const serverMessage = serverErrorMessage(text);
      const statusText = resp.statusText || `HTTP ${resp.status}`;
      const err = new Error(`${method} ${url} failed with ${resp.status} ${statusText}${serverMessage ? `: ${serverMessage}` : ''}`) as LemonadeRequestError;
      err.status = resp.status;
      err.url = url;
      err.endpoint = endpoint;
      if (resp.status === 401) {
        err.userMessage = auth === 'admin'
          ? 'The server rejected the admin API key. Enter the matching admin key in the MCP panel.'
          : 'The server requires an API key or rejected the current one. Enter the matching key in Settings, then reconnect.';
      } else if (resp.status === 403 && serverMessage.toLowerCase() === 'origin not allowed') {
        err.userMessage = originNotAllowedMessage(this.baseUrl);
      } else {
        err.serverMessage = serverMessage.trimStart().startsWith('<') ? '' : serverMessage.trim();
        err.userMessage = `${url} returned ${resp.status} ${statusText}${serverMessage ? `: ${serverMessage}` : ''}`;
      }
      throw err;
    }
    return resp;
  }

  // A request pinned to an explicit server outlives changes to the connection
  // settings, so its answer is never dropped as stale.
  private async _json<T = unknown>(path: string, opts?: LemonadeRequestInit): Promise<T> {
    const connection = opts?.server ? null : this.connectionSnapshot();
    const resp = await this._fetch(path, opts);
    const data = await resp.json() as T;
    if (connection) this.assertCurrentConnection(connection);
    return data;
  }

  private async _blob(path: string, opts?: LemonadeRequestInit): Promise<Blob> {
    const connection = opts?.server ? null : this.connectionSnapshot();
    const resp = await this._fetch(path, opts);
    const blob = await resp.blob();
    if (connection) this.assertCurrentConnection(connection);
    return blob;
  }

  private async _readForConnection(
    connection: ConnectionSnapshot,
    reader: ReadableStreamDefaultReader<Uint8Array>,
  ): Promise<ReadableStreamReadResult<Uint8Array>> {
    const chunk = await reader.read();
    if (!this.isCurrentConnection(connection)) {
      await reader.cancel().catch(() => undefined);
      throw new ObsoleteConnectionError();
    }
    return chunk;
  }

  private _bindSocketToConnection(socket: WebSocket, connection: ConnectionSnapshot): () => boolean {
    const release = this.onConnectionChange(() => {
      release();
      socket.close(1000, 'OK');
    });
    socket.addEventListener('close', release);
    return () => this.isCurrentConnection(connection);
  }

  private _buildWebSocketUrl(path: string, port?: number, query?: URLSearchParams): string {
    const url = new URL(this.baseUrl);
    url.protocol = url.protocol === 'https:' ? 'wss:' : 'ws:';
    if (port !== undefined) url.port = String(port);
    url.pathname = path.startsWith('/') ? path : `/${path}`;

    const params = new URLSearchParams(query);
    params.set('client_session_id', this.clientSessionId);
    url.search = params.toString();
    return url.toString();
  }

  private _webSocketProtocols(): string[] | undefined {
    const apiKey = this.apiKey;
    if (!apiKey) return undefined;
    let binary = '';
    for (const byte of new TextEncoder().encode(apiKey)) {
      binary += String.fromCharCode(byte);
    }
    const credential = btoa(binary).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
    return ['lemonade-realtime', `bearer.${credential}`];
  }

  private _openRealtimeSocket(
    wsUrl: string,
    model: string,
    callbacks: RealtimeTranscriptionCallbacks,
    connection: ConnectionSnapshot,
    timeoutMs = 5000,
  ): Promise<RealtimeTranscriptionHandle> {
    return new Promise((resolve, reject) => {
      this.assertCurrentConnection(connection);
      let opened = false;
      let settled = false;
      const socket = new WebSocket(wsUrl, this._webSocketProtocols());
      const current = this._bindSocketToConnection(socket, connection);
      const send = (msg: object) => {
        if (socket.readyState === WebSocket.OPEN) socket.send(JSON.stringify(msg));
      };
      const handle: RealtimeTranscriptionHandle = {
        sendAudio: base64Audio => send({ type: 'input_audio_buffer.append', audio: base64Audio }),
        commitAudio: () => send({ type: 'input_audio_buffer.commit' }),
        clearAudio: () => send({ type: 'input_audio_buffer.clear' }),
        close: () => socket.close(1000, 'OK'),
        isConnected: () => socket.readyState === WebSocket.OPEN,
      };

      const timer = window.setTimeout(() => {
        if (settled) return;
        settled = true;
        socket.close();
        reject(new Error(`WebSocket connect timeout: ${wsUrl}`));
      }, timeoutMs);

      socket.addEventListener('open', () => {
        opened = true;
        if (!settled) {
          settled = true;
          window.clearTimeout(timer);
          resolve(handle);
        }
        send({ type: 'session.update', session: { model } });
      });

      socket.addEventListener('message', event => {
        if (!current()) return;
        try {
          const msg = JSON.parse(event.data);
          switch (msg.type) {
            case 'session.created':
              callbacks.onConnected?.();
              break;
            case 'input_audio_buffer.speech_started':
              callbacks.onSpeechEvent?.('started');
              break;
            case 'input_audio_buffer.speech_stopped':
              callbacks.onSpeechEvent?.('stopped');
              break;
            case 'input_audio_buffer.cleared':
              callbacks.onAudioBufferCleared?.();
              break;
            case 'conversation.item.input_audio_transcription.delta':
              if (typeof msg.delta === 'string') callbacks.onTranscription?.(msg.delta, false);
              break;
            case 'conversation.item.input_audio_transcription.completed':
              if (typeof msg.transcript === 'string') callbacks.onTranscription?.(msg.transcript, true);
              break;
            case 'error':
              callbacks.onError?.(msg.error?.message || 'Server error');
              break;
          }
        } catch (err) {
          callbacks.onError?.(`Invalid realtime payload: ${String(err)}`);
        }
      });

      socket.addEventListener('error', () => {
        if (!opened && !settled) {
          settled = true;
          window.clearTimeout(timer);
          reject(new Error(`WebSocket connect failed: ${wsUrl}`));
          return;
        }
        if (opened) callbacks.onError?.('WebSocket error');
      });

      socket.addEventListener('close', event => {
        if (!opened && !settled) {
          settled = true;
          window.clearTimeout(timer);
          reject(new Error(`WebSocket closed before opening: ${wsUrl}`));
          return;
        }
        if (opened && event.code !== 1000) {
          callbacks.onError?.(`WebSocket closed (code=${event.code}).`);
        }
        callbacks.onDisconnected?.();
      });
    });
  }

  private _openLogSocket(
    wsUrl: string,
    callbacks: LogStreamCallbacks,
    connection: ConnectionSnapshot,
    afterSeq?: number | null,
    suppressPreOpenErrors = false,
  ): Promise<WebSocket> {
    return new Promise((resolve, reject) => {
      this.assertCurrentConnection(connection);
      let opened = false;
      let settled = false;
      const socket = new WebSocket(wsUrl, this._webSocketProtocols());
      const current = this._bindSocketToConnection(socket, connection);
      const timer = window.setTimeout(() => {
        if (settled) return;
        settled = true;
        socket.close();
        reject(new Error(`WebSocket connect timeout: ${wsUrl}`));
      }, 5000);

      socket.addEventListener('open', () => {
        opened = true;
        if (!settled) {
          settled = true;
          window.clearTimeout(timer);
          resolve(socket);
        }
        socket.send(JSON.stringify({
          type: 'logs.subscribe',
          after_seq: afterSeq ?? null,
        }));
        callbacks.onConnected?.();
      });

      socket.addEventListener('message', (event) => {
        if (!current()) return;
        try {
          const msg = JSON.parse(event.data);
          if (msg.type === 'logs.snapshot') {
            callbacks.onSnapshot?.(msg.entries ?? []);
          } else if (msg.type === 'logs.entry' && msg.entry) {
            callbacks.onEntry?.(msg.entry);
          } else if (msg.type === 'error') {
            callbacks.onError?.(msg.error?.message || 'Server error');
          }
        } catch {}
      });

      socket.addEventListener('error', () => {
        if (!opened && !settled) {
          settled = true;
          window.clearTimeout(timer);
          reject(new Error(`WebSocket connect failed: ${wsUrl}`));
          return;
        }
        if (!suppressPreOpenErrors || opened) callbacks.onError?.('WebSocket error');
      });

      socket.addEventListener('close', () => {
        if (!opened && !settled) {
          settled = true;
          window.clearTimeout(timer);
          reject(new Error(`WebSocket closed before opening: ${wsUrl}`));
          return;
        }
        if (opened) callbacks.onDisconnected?.();
      });
    });
  }

  // ── Endpoints ───────────────────────────────────────────────────

  async webSearch(
    args: Record<string, unknown>,
    signal?: AbortSignal,
  ): Promise<{ query: string; search_type?: 'web' | 'news'; results: Array<{
    title: string; url: string; snippet: string; source?: string; published_at?: string;
  }>; truncated: boolean }> {
    const envelope = await this._json<Record<string, unknown>>('/mcp', {
      method: 'POST',
      body: {
        jsonrpc: '2.0', id: 'web-search', method: 'tools/call',
        params: { name: 'lemonade_web_search', arguments: args },
      },
      signal,
    });
    const rpcError = isObject(envelope?.error) ? envelope.error : null;
    if (rpcError) throw new Error(String(rpcError.message || 'Web search MCP request failed.'));
    const result = isObject(envelope?.result) ? envelope.result : null;
    if (!result) throw new Error('Web search returned no MCP result.');
    const blocks = Array.isArray(result.content) ? result.content : [];
    const texts = blocks.filter(isObject).filter(block => block.type === 'text' && typeof block.text === 'string')
      .map(block => String(block.text));
    if (result.isError === true) throw new Error(texts.join('\n').trim() || 'Web search failed.');
    let payload: unknown = result.structuredContent;
    if (payload === undefined) {
      // Older servers may only provide JSON text blocks, not structuredContent.
      for (const text of texts) {
        try { payload = JSON.parse(text); break; } catch { /* try the next block */ }
      }
    }
    if (!isObject(payload) || typeof payload.query !== 'string' ||
        !Array.isArray(payload.results) || typeof payload.truncated !== 'boolean' || payload.results.length > 5) {
      throw new Error('Web search returned an invalid result format.');
    }
    if (payload.search_type !== undefined && payload.search_type !== 'web' && payload.search_type !== 'news') {
      throw new Error('Web search returned an invalid search type.');
    }
    const results = payload.results.map((entry: unknown) => {
      if (!isObject(entry) || typeof entry.title !== 'string' ||
          typeof entry.url !== 'string' || typeof entry.snippet !== 'string') {
        throw new Error('Web search returned an invalid result entry.');
      }
      try {
        if (new URL(entry.url).protocol !== 'https:') throw new Error();
      } catch { throw new Error('Web search returned a non-HTTPS result URL.'); }
      if ((entry.source !== undefined && typeof entry.source !== 'string') ||
          (entry.published_at !== undefined && typeof entry.published_at !== 'string')) {
        throw new Error('Web search returned invalid article metadata.');
      }
      return { title: entry.title, url: entry.url, snippet: entry.snippet,
        ...(entry.source ? { source: entry.source } : {}),
        ...(entry.published_at ? { published_at: entry.published_at } : {}) };
    });
    return { query: payload.query, search_type: payload.search_type as 'web' | 'news' | undefined,
      results, truncated: payload.truncated };
  }

  async health(): Promise<HealthData> {
    this._syncConnection();
    const data = normalizeHealth(await this._json<unknown>('/api/v1/health'));
    const signature = JSON.stringify(data);
    if (!this._healthData || signature !== this._healthDataSignature) {
      this._healthData = data;
      this._healthDataSignature = signature;
    }
    const generation = data.models_generation;
    if (generation !== undefined) {
      const previous = this._serverModelsGeneration;
      this._serverModelsGeneration = generation;
      if (previous !== null && previous !== generation && this._modelsData) {
        void this.models(true).catch(() => undefined);
      }
    }
    this._lastConnectionError = null;
    this._setStatus('connected');
    return this._healthData;
  }

  async models(showAll = true): Promise<ModelsData> {
    const mutationRevision = this._modelsMutationRevision;
    const existing = this._modelsRequestInFlight.get(showAll);
    if (existing && existing.mutationRevision === mutationRevision) {
      return existing.request;
    }

    const request = (async () => {
      const qs = showAll ? '?show_all=true' : '';
      const data = normalizeModels(await this._json<unknown>(`/api/v1/models${qs}`));
      if (showAll) {
        // A registry read that began before a successful model write
        // may complete later. Return it to its original caller, but
        // never publish it or reuse it for post-write verification.
        if (mutationRevision !== this._modelsMutationRevision) return data;

        const signature = JSON.stringify(data);
        if (!this._modelsData || signature !== this._modelsDataSignature) {
          this._modelsData = data;
          this._modelsDataSignature = signature;
        }
        this._modelsFetchRevision += 1;
        this._lastConnectionError = null;
        this._publishModelState();
        return this._modelsData;
      }
      return data;
    })();

    const entry = { mutationRevision, request };
    this._modelsRequestInFlight.set(showAll, entry);
    try {
      return await request;
    } finally {
      if (this._modelsRequestInFlight.get(showAll) === entry) {
        this._modelsRequestInFlight.delete(showAll);
      }
    }
  }

  async modelDetail(id: string): Promise<ModelInfo> {
    return this._json<ModelInfo>(`/api/v1/models/${encodeURIComponent(id)}`);
  }

  /**
   * List the physical files backing a model (main weights, mmproj, tokenizer, …).
   * Returns null when the endpoint is unreachable or the model is unknown, so the
   * UI can fall back to an empty/error state instead of throwing.
   */
  async getModelFiles(id: string): Promise<ModelFilesResponse | null> {
    try {
      const data = await this._json<ModelFilesResponse>(
        `/api/v1/models/${encodeURIComponent(id)}/files?include_paths=true`,
      );
      if (!data || !Array.isArray(data.files)) return null;
      return data;
    } catch {
      return null;
    }
  }

  private _modelOptionsPath(modelName: string): string {
    return `/api/v1/models/${encodeURIComponent(modelName)}/options`;
  }

  async getModelOptions(modelName: string): Promise<ModelOptions> {
    return this._json<ModelOptions>(this._modelOptionsPath(modelName));
  }

  async saveModelOptions(
    modelName: string,
    changes: Record<string, unknown>,
    options: { dryRun?: boolean } = {},
  ): Promise<ModelOptions> {
    const connection = this.connectionSnapshot();
    const result = await this._json<ModelOptions>(this._modelOptionsPath(modelName), {
      method: 'POST',
      body: options.dryRun ? { ...changes, dry_run: true } : changes,
    });
    this.assertCurrentConnection(connection);
    if (!options.dryRun) this._notifyModelsChanged();
    return result;
  }

  async validateModelOptions(modelName: string, changes: Record<string, unknown>): Promise<ModelOptions> {
    return this.saveModelOptions(modelName, changes, { dryRun: true });
  }

  async loadModelForConnection(
    connection: ConnectionSnapshot,
    modelName: string,
    body: Record<string, unknown>,
  ): Promise<void> {
    this.assertCurrentConnection(connection);
    let stopDownloadWatch: (() => void) | undefined;
    try {
      const { downloadStore } = await import(
        /* webpackChunkName: "download-store" */ './features/downloadManager/downloadStore'
      );
      stopDownloadWatch = downloadStore.watchForModelLoad();
    } catch (error) {
      console.warn('Could not watch model load progress:', error);
    }
    try {
      const response = await this.fetchForConnection(connection, '/load', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ...body, model_name: modelName, save_options: false }),
      });
      if (!response.ok) {
        const message = serverErrorMessage(await response.text().catch(() => ''));
        throw new Error(message
          ? `The selected server rejected the model load: ${message}`
          : 'The selected server rejected the model load.');
      }
      this._notifyModelsChanged();
    } finally {
      stopDownloadWatch?.();
    }
  }

  async resetModelOptions(modelName: string): Promise<ModelOptions> {
    const result = await this._json<ModelOptions>(this._modelOptionsPath(modelName), {
      method: 'DELETE',
    });
    this._notifyModelsChanged();
    return result;
  }

  async loadModel(
    modelName: string,
    recipeOptions?: Record<string, unknown>,
    modelInfo?: ModelInfo | null,
    argumentSource: ModelLoadArgumentSource = 'local-overrides',
    expectedBaseUrl?: string,
  ): Promise<unknown> {
    return this._loadModel(modelName, recipeOptions, modelInfo, argumentSource, false, expectedBaseUrl);
  }

  private async _loadModel(
    modelName: string,
    recipeOptions: Record<string, unknown> | undefined,
    modelInfo: ModelInfo | null | undefined,
    argumentSource: ModelLoadArgumentSource,
    restart: boolean,
    expectedBaseUrl?: string,
  ): Promise<unknown> {
    await this._assertModelNotDownloading(modelName);
    const target = modelName.trim().toLowerCase();
    const cachedModelInfo = modelInfo || this.allModels.find(model => modelInfoKey(model).toLowerCase() === target) || null;
    const cachedRecipe = String((cachedModelInfo as any)?.recipe || '').trim().toLowerCase();
    if (cachedRecipe === 'collection.router' || cachedRecipe.startsWith('collection.router.')) {
      // Router definitions are server-owned. "Load" is a readiness operation only;
      // never write a possibly stale cached definition back to /models/register here.
      return { model_name: modelName, status: 'ready', mode: 'router', virtual: true };
    }
    const { catalogRecipe } = await import(
      /* webpackChunkName: "model-configuration" */ './features/backends/catalogState'
    );
    const catalogRow = catalogRecipe(cachedRecipe);
    if (catalogRow?.source === 'external') {
      const { loadThroughCatalog } = await import(
        /* webpackChunkName: "model-configuration" */ './features/backends/catalogLoad'
      );
      if (await loadThroughCatalog(modelName, cachedModelInfo, recipeOptions)) {
        return { model_name: modelName, status: 'success' };
      }
    }
    const { recipeOptionsForModel } = await import(
      /* webpackChunkName: "model-configuration" */ './modelConfiguration'
    );
    // A connection change drops the cached system info, and without it the
    // session argument override has no option to land in.
    const systemInfo = this.systemInfoData ?? await this.systemInfo().catch(() => null);
    const stagedOptions = recipeOptionsForModel(modelName, cachedModelInfo, recipeOptions as RecipeOptions | undefined, systemInfo);
    if (argumentSource === 'server-config' && stagedOptions) {
      // An explicit panel payload must not regain hidden privileged overrides.
      for (const key of Object.keys(stagedOptions)) {
        if ((key.endsWith('_args') || key === 'merge_args')
          && !Object.prototype.hasOwnProperty.call(recipeOptions ?? {}, key)) {
          delete (stagedOptions as Record<string, unknown>)[key];
        }
      }
    }
    const { recipeBackendOptionName } = await import(
      /* webpackChunkName: "model-configuration" */ './features/backends/recipeMetadata'
    );
    // A load carries whatever the panel currently shows, saved or not, so it must
    // not write those options back as the model's stored defaults.
    const body: Record<string, unknown> = {
      model_name: modelName,
      ...(stagedOptions || {}),
      ...recipeOptions,
      save_options: false,
    };
    if (catalogRow?.source === 'builtin') {
      const { prepareBuiltinLoad } = await import(
        /* webpackChunkName: "model-configuration" */ './features/backends/catalogLoad'
      );
      await prepareBuiltinLoad(modelName, cachedModelInfo, body);
    }
    let stopDownloadWatch: (() => void) | undefined;
    try {
      const { downloadStore } = await import(
        /* webpackChunkName: "download-store" */ './features/downloadManager/downloadStore'
      );
      stopDownloadWatch = downloadStore.watchForModelLoad();
    } catch (error) {
      console.warn('Could not watch model load progress:', error);
    }
    try {
      if (restart) {
        if (Object.keys(body).some(key => key.endsWith('_args'))) {
          // Use the load credential to check admin access before stopping the
          // model. HEAD checks the route without transferring the configuration.
          const server = this.baseUrl;
          const credential = this.apiKey;
          await this._fetch('/internal/config', { method: 'HEAD', cache: 'no-store' });
          if (this.baseUrl !== server || this.apiKey !== credential) {
            throw new Error('Connection changed while authorizing the model reload');
          }
        }
        await this.unloadModel(modelName);
      }
      // The awaits above can span a connection change, so the server is checked
      // again right before the load is sent.
      if (expectedBaseUrl !== undefined && this.baseUrl !== expectedBaseUrl) {
        throw new Error('Connection changed before the model load was sent');
      }
      const result = await this._json('/api/v1/load', { method: 'POST', body });
      this._notifyModelsChanged();
      return result;
    } finally {
      stopDownloadWatch?.();
      const loadedRecipe = String(body.recipe || cachedRecipe).trim().toLowerCase();
      this._refreshBackendStatusAfterLoad(
        loadedRecipe, body, recipeBackendOptionName(this._systemInfoData, loadedRecipe));
    }
  }

  private _refreshBackendStatusAfterLoad(
    recipe: string,
    options: Record<string, unknown>,
    backendOption: string | null,
  ): void {
    const recipes = (this.systemInfoData as any)?.recipes;
    if (!isObject(recipes)) return;
    const recipeInfo = Object.prototype.hasOwnProperty.call(recipes, recipe) ? recipes[recipe] : undefined;
    if (!isObject(recipeInfo) || !isObject(recipeInfo.backends)) return;
    const requested = String((backendOption ? options[backendOption] : '') || options.backend || '').trim().toLowerCase();
    const selected = requested && requested !== 'auto'
      ? requested : String(recipeInfo.default_backend || '').trim().toLowerCase();
    const backendInfo = recipeInfo.backends[selected];
    const state = isObject(backendInfo) ? String(backendInfo.state || '').trim().toLowerCase() : '';
    if (state !== 'installed' && state !== 'unsupported') {
      void this.systemInfo({ afterPending: true }).catch(() => undefined);
    }
  }

  async unloadModel(modelName?: string): Promise<unknown> {
    if (modelName) {
      const target = modelName.trim().toLowerCase();
      const info = this.allModels.find(model => modelInfoKey(model).toLowerCase() === target) || null;
      const recipe = String((info as any)?.recipe || '').trim().toLowerCase();
      if (recipe === 'collection.router' || recipe.startsWith('collection.router.')) {
        return { model_name: modelName, status: 'not_applicable', mode: 'router', virtual: true };
      }
    }
    const body = modelName ? { model_name: modelName } : {};
    const result = await this._json('/api/v1/unload', { method: 'POST', body });
    this._notifyModelsChanged();
    return result;
  }

  async setModelPinned(
    modelName: string,
    pinned: boolean,
  ): Promise<{ status: string; model_name: string; pinned: boolean }> {
    const result = await this._json<{ status: string; model_name: string; pinned: boolean }>(
      '/internal/pin',
      { method: 'POST', body: { model_name: modelName, pinned } },
    );
    this._notifyModelsChanged();
    return result;
  }

  async loadedModelContextSize(model: LoadedModel): Promise<number | null> {
    const configured = Number(model.recipe_options?.ctx_size);
    if (Number.isFinite(configured) && configured > 0) return configured;
    try {
      const runtime = await this._json<{ ctx_size?: unknown }>(
        `/api/v1/models/${encodeURIComponent(model.model_name)}/runtime`,
      );
      const contextSize = Number(runtime.ctx_size);
      return Number.isFinite(contextSize) && contextSize > 0 ? contextSize : null;
    } catch {
      return null;
    }
  }

  async reloadModel(
    modelName: string,
    recipeOptions?: Record<string, unknown>,
    modelInfo?: ModelInfo | null,
    argumentSource: ModelLoadArgumentSource = 'local-overrides',
  ): Promise<unknown> {
    return this._loadModel(modelName, recipeOptions, modelInfo, argumentSource, true);
  }

  async deleteModel(modelName: string): Promise<unknown> {
    const result = await this._json('/api/v1/delete', {
      method: 'POST',
      body: { model_name: modelName },
    });
    this._notifyModelsChanged();
    return result;
  }

  async systemInfo(options: { afterPending?: boolean; maxAgeMs?: number } = {}): Promise<Record<string, unknown>> {
    // Several views use the same expensive system-info endpoint. A workspace
    // preload and the view's first effect can overlap, so share the in-flight
    // request instead of making the server do the same discovery twice.
    const cached = this.systemInfoData;
    if (options.maxAgeMs !== undefined && cached
      && Date.now() - this._systemInfoFetchedAt < options.maxAgeMs) {
      return cached;
    }
    this._syncConnection();
    const generation = this._systemInfoGeneration;
    const server = this.baseUrl;
    if (options.afterPending && this._systemInfoInFlight) {
      await this._systemInfoInFlight.catch(() => undefined);
      if (generation !== this._systemInfoGeneration) {
        throw new Error('Connection changed while waiting for system info');
      }
    }
    if (this._systemInfoInFlight) return this._systemInfoInFlight;

    const request = this._json<Record<string, unknown>>(
      '/api/v1/system-info',
      { cache: 'no-store' } as LemonadeRequestInit,
    ).then(data => {
      if (generation !== this._systemInfoGeneration || server !== this.baseUrl) return data;
      this._systemInfoData = data;
      this._systemInfoServer = server;
      this._systemInfoFetchedAt = Date.now();
      this._systemInfoListeners.forEach(fn => { try { fn(data); } catch {} });
      return data;
    }).finally(() => {
      if (this._systemInfoInFlight === request) this._systemInfoInFlight = null;
    });

    this._systemInfoInFlight = request;
    return request;
  }

  /**
   * Real used/total bytes of the drive where models are stored.
   *
   * POC LIMITATION (fl0rianr #2424): lemond is OFF LIMITS and exposes no
   * disk-usage field today (verified: /system-info and /system-stats lack it).
   * This probes system-info for a future `storage` / `disk` shape so the meter
   * lights up the moment the backend team adds it — no client changes needed.
   * Returns null when no real source is reachable, letting the UI fall back to a
   * derived estimate instead of a hardcoded mock.
   */
  async getStorageInfo(): Promise<StorageInfo | null> {
    try {
      const info = await this.systemInfo();
      const candidates = [
        (info as any).storage,
        (info as any).disk,
        (info as any).model_storage,
        (info as any).Storage,
      ];
      for (const c of candidates) {
        if (!isObject(c)) continue;
        const total = Number((c as any).total_bytes ?? (c as any).totalBytes ?? (c as any).total);
        const used = Number((c as any).used_bytes ?? (c as any).usedBytes ?? (c as any).used);
        if (Number.isFinite(total) && total > 0 && Number.isFinite(used) && used >= 0) {
          return { usedBytes: used, totalBytes: total };
        }
      }
    } catch {
      /* unreachable in the browser-served POC — fall through to null */
    }
    return null;
  }


  async cloudProviders(): Promise<CloudProviderRow[]> {
    const info = await this.systemInfo();
    const cloud = isObject(info.cloud) ? info.cloud : {};
    const providers = Array.isArray(cloud.providers) ? cloud.providers : [];
    return providers.map(normalizeCloudProviderRow).filter((row): row is CloudProviderRow => Boolean(row));
  }

  async installCloudProvider(
    provider: string,
    baseUrl: string,
    apiKey?: string,
    allowInsecureHttp = false,
  ): Promise<Record<string, unknown>> {
    const body: Record<string, string | boolean> = {
      backend: 'cloud',
      provider: provider.trim(),
      base_url: baseUrl.trim(),
      allow_insecure_http: allowInsecureHttp,
    };
    if (apiKey?.trim()) body.api_key = apiKey.trim();
    const result = await this._json<Record<string, unknown>>('/api/v1/install', { method: 'POST', body });
    this._notifyModelsChanged();
    return result;
  }

  async setCloudProviderAuth(provider: string, apiKey: string): Promise<Record<string, unknown>> {
    const result = await this._json<Record<string, unknown>>('/api/v1/cloud/auth', {
      method: 'POST',
      body: { provider: provider.trim(), api_key: apiKey.trim() },
    });
    this._notifyModelsChanged();
    return result;
  }

  async clearCloudProviderAuth(provider: string): Promise<void> {
    await this._fetch(`/api/v1/cloud/auth/${encodeURIComponent(provider.trim())}`, { method: 'DELETE' });
    this._notifyModelsChanged();
  }

  async uninstallCloudProvider(provider: string): Promise<void> {
    await this._fetch('/api/v1/uninstall', {
      method: 'POST',
      body: { backend: 'cloud', provider: provider.trim() },
    });
    this._notifyModelsChanged();
  }

  // ── External MCP client ─────────────────────────────────────────

  async listMcpServers(): Promise<McpServerState[]> {
    return [];
  }

  async probeMcpAccess(): Promise<{ ok: true; servers: McpServerState[] } | { ok: false; status: number }> {
    return { ok: false, status: 0 };
  }

  async saveMcpServer(
    server: Omit<McpServerConfig, 'id' | 'transport'> & {
      id?: string;
      transport: Exclude<McpTransport, 'builtin'>;
    },
  ): Promise<McpServerConfig> {
    void server;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async testMcpServer(
    server: Omit<McpServerConfig, 'id' | 'transport'> & {
      id?: string;
      transport: Exclude<McpTransport, 'builtin'>;
    },
  ): Promise<McpServerState> {
    void server;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async removeMcpServer(id: string): Promise<void> {
    void id;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async connectMcpServer(id: string): Promise<McpServerState> {
    void id;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async disconnectMcpServer(id: string): Promise<McpServerState> {
    void id;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async refreshMcpServerTools(id: string): Promise<McpServerState> {
    void id;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  async listMcpTools(): Promise<McpToolCatalogEntry[]> {
    return [];
  }

  async callMcpTool(
    serverId: string,
    name: string,
    args: Record<string, unknown>,
    timeoutMs?: number,
  ): Promise<McpToolCallResponse> {
    void serverId;
    void name;
    void args;
    void timeoutMs;
    throw new Error('External MCP connections are temporarily unavailable.');
  }

  // ── Capability-specific inference endpoints ────────────────────

  async imageGeneration(model: string, prompt: string, opts: Record<string, unknown> = {}): Promise<string[]> {
    const requestedSize = typeof opts.size === 'string' && opts.size.trim() ? opts.size.trim() : COLLECTION_IMAGE_SIZE;
    const data = await this._json<Record<string, any>>('/api/v1/images/generations', {
      method: 'POST',
      body: {
        ...opts,
        model,
        prompt,
        size: requestedSize,
        response_format: 'b64_json',
      },
      includeSessionHeaders: true,
    });
    const items = Array.isArray(data.data) ? data.data : [];
    const images = items
      .map((item: any) => item?.b64_json ? `data:image/png;base64,${item.b64_json}` : item?.url)
      .filter((url: unknown): url is string => typeof url === 'string' && url.length > 0);
    if (images.length === 0) throw new Error('Image endpoint returned no image data.');
    return images;
  }

  async audioGeneration(
    model: string,
    prompt: string,
    opts: Record<string, unknown> = {},
  ): Promise<{ url: string; blob: Blob; filename: string }> {
    const blob = await this._blob('/api/v1/audio/generations', {
      method: 'POST',
      body: {
        ...opts,
        model,
        prompt,
        response_format: 'wav',
      },
      includeSessionHeaders: true,
    });
    if (blob.size === 0) throw new Error('Audio generation endpoint returned an empty file.');
    return { blob, url: URL.createObjectURL(blob), filename: `${model}.wav` };
  }

  async model3dGeneration(
    model: string,
    image: string,
    opts: Record<string, unknown> = {},
  ): Promise<{ url: string; blob: Blob; filename: string }> {
    const blob = await this._blob('/api/v1/3d/generations', {
      method: 'POST',
      body: {
        ...opts,
        model,
        image,
        response_format: 'glb',
      },
      includeSessionHeaders: true,
    });
    if (blob.size === 0) throw new Error('3D generation endpoint returned an empty model.');
    return { blob, url: URL.createObjectURL(blob), filename: `${model}.glb` };
  }

  private _videoTransport(server: LemonadeServerTarget): VideoJobTransport {
    const videoPath = (id: string) => `/api/v1/videos/${encodeURIComponent(id)}`;
    return {
      create: body => this._json<VideoJobRecord>('/api/v1/videos', {
        method: 'POST',
        body,
        includeSessionHeaders: true,
        server,
      }),
      get: (id, signal) => this._json<VideoJobRecord>(videoPath(id), {
        cache: 'no-store',
        signal,
        server,
      }),
      content: async (id, signal) => (await this._fetch(`${videoPath(id)}/content`, { signal, server })).blob(),
      cancel: async (id, signal) => {
        await this._fetch(`${videoPath(id)}/cancel`, { method: 'POST', signal, server });
      },
    };
  }

  private _videoResult(model: string, record: VideoJobRecord, blob: Blob): VideoGenerationResult {
    return {
      record,
      blob,
      url: URL.createObjectURL(blob),
      filename: `${model}.${videoFileExtension(record)}`,
    };
  }

  async videoGeneration(
    model: string,
    prompt: string,
    opts: Record<string, unknown> = {},
    control: VideoGenerationControl = {},
  ): Promise<VideoGenerationResult> {
    // A job lives on the server that created it, so a later change to the
    // connection settings must not send its polls or cancel elsewhere.
    const server: LemonadeServerTarget = { baseUrl: this.baseUrl, apiKey: this.apiKey };
    const transport = this._videoTransport(server);
    let jobKey = '';
    const { record, blob } = await runVideoJob({
      ...transport,
      create: async body => {
        const created = await transport.create(body);
        jobKey = videoJobKey(server.baseUrl, created.id);
        this._videoJobKeys.set(jobKey, server.apiKey);
        control.onJob?.({ id: created.id, baseUrl: server.baseUrl, model });
        return created;
      },
    }, { ...opts, model, prompt }, control);
    this._videoJobKeys.delete(jobKey);
    return this._videoResult(model, record, blob);
  }

  // The current key is sent only to the server it belongs to, and wins there
  // so a key fixed in Settings after a 401 is used. Another server gets the
  // key the job was created with, which stays in memory only.
  private _videoJobServer(job: VideoJobRef): LemonadeServerTarget {
    const apiKey = job.baseUrl === this.baseUrl
      ? this.apiKey
      : (this._videoJobKeys.get(videoJobKey(job.baseUrl, job.id)) ?? '');
    return { baseUrl: job.baseUrl, apiKey };
  }

  async resumeVideoGeneration(
    job: VideoJobRef,
    control: VideoGenerationControl = {},
  ): Promise<VideoGenerationResult> {
    const { record, blob } = await resumeVideoJob(
      this._videoTransport(this._videoJobServer(job)),
      { id: job.id, status: 'running' },
      control,
    );
    this._videoJobKeys.delete(videoJobKey(job.baseUrl, job.id));
    return this._videoResult(job.model, record, blob);
  }

  async cancelVideoJob(job: VideoJobRef): Promise<void> {
    await this._videoTransport(this._videoJobServer(job)).cancel(job.id, AbortSignal.timeout?.(15000));
    this._videoJobKeys.delete(videoJobKey(job.baseUrl, job.id));
  }

  async imageUpscale(model: string, imageUrl: string, upscaleFactor?: number): Promise<string> {
    const image = imageUrl.replace(/^data:image\/[^;]+;base64,/, '');
    const data = await this._json<Record<string, any>>('/api/v1/images/upscale', {
      method: 'POST',
      body: { model, image, ...(upscaleFactor === undefined ? {} : { upscale_factor: upscaleFactor }) },
    });
    const item = Array.isArray(data.data) ? data.data[0] : null;
    const url = item?.b64_json ? `data:image/png;base64,${item.b64_json}` : item?.url;
    if (typeof url !== 'string' || url.length === 0) throw new Error('Upscale endpoint returned no image data.');
    return url;
  }

  async textToSpeech(model: string, input: string, voice = 'alloy', opts: Record<string, unknown> = {}): Promise<{ url: string; blob: Blob }> {
    const body: Record<string, unknown> = { ...opts, model, input };
    if (voice.trim()) body.voice = voice.trim();
    const blob = await this._blob('/api/v1/audio/speech', {
      method: 'POST',
      body,
      includeSessionHeaders: true,
    });
    if (blob.size === 0) throw new Error('Speech endpoint returned an empty audio file.');
    return { blob, url: URL.createObjectURL(blob) };
  }

  async imageEdit(
    model: string, prompt: string, source: string | Blob | readonly (string | Blob)[],
    opts: Record<string, unknown> = {},
  ): Promise<string[]> {
    const requestedSize = typeof opts.size === 'string' && opts.size.trim() ? opts.size.trim() : '';
    const sources: readonly (string | Blob)[] = typeof source === 'string' || source instanceof Blob ? [source] : source;
    if (sources.length === 0) throw new Error('Image edit requires at least one source image.');
    const form = new FormData();
    form.append('model', model);
    form.append('prompt', prompt);
    if (requestedSize) form.append('size', requestedSize);
    form.append('response_format', 'b64_json');
    form.append('n', String(typeof opts.n === 'number' ? opts.n : 1));
    ['steps', 'cfg_scale', 'seed', 'sample_method', 'flow_shift'].forEach(key => {
      const value = opts[key];
      if (typeof value === 'number' || (typeof value === 'string' && value.trim())) {
        form.append(key, String(value));
      }
    });
    const maxRequestBytes = 128 * 1024 * 1024;
    let requestBytes = 0;
    const fieldName = sources.length === 1 ? 'image' : 'image[]';
    sources.forEach((sourceImage, index) => {
      const blob = typeof sourceImage === 'string' ? blobFromDataUrl(sourceImage) : sourceImage;
      if (!(blob instanceof Blob) || !blob.type.startsWith('image/') || blob.size === 0) {
        throw new Error(`Invalid image edit reference ${index + 1}.`);
      }
      requestBytes += blob.size;
      if (requestBytes > maxRequestBytes) {
        throw new Error('Image edit source images exceed the 128 MiB per-request limit.');
      }
      const extension = ({
        'image/jpeg': 'jpg', 'image/png': 'png', 'image/webp': 'webp',
        'image/gif': 'gif', 'image/bmp': 'bmp', 'image/avif': 'avif',
      } as Record<string, string>)[blob.type.toLowerCase()] || 'img';
      const filename = blob instanceof File && blob.name ? blob.name : `reference-${index + 1}.${extension}`;
      form.append(fieldName, blob, filename);
    });

    const data = await this._json<Record<string, any>>('/api/v1/images/edits', {
      method: 'POST',
      body: form,
    });
    const items = Array.isArray(data.data) ? data.data : [];
    const images = items
      .map((item: any) => item?.b64_json ? `data:image/png;base64,${item.b64_json}` : item?.url)
      .filter((url: unknown): url is string => typeof url === 'string' && url.length > 0);
    if (images.length === 0) throw new Error('Image edit endpoint returned no image data.');
    return images;
  }

  async audioTranscription(model: string, file: File, language?: string): Promise<string> {
    const form = new FormData();
    form.append('file', file);
    form.append('model', model);
    if (language && language.trim()) form.append('language', language.trim());
    const data = await this._json<Record<string, unknown>>('/api/v1/audio/transcriptions', {
      method: 'POST',
      body: form,
      includeSessionHeaders: true,
    });
    const text = typeof data.text === 'string' ? data.text : '';
    if (!text) throw new Error('Transcription endpoint returned no text.');
    return text;
  }

  // ── Monitor data ──────────────────────────────────────────────

  async stats(): Promise<StatsData> {
    return this._json<StatsData>('/api/v1/stats');
  }

  async systemStats(): Promise<SystemStatsData> {
    return this._json<SystemStatsData>('/api/v1/system-stats');
  }

  async slots(signal?: AbortSignal): Promise<SlotData[]> {
    const data = await this._json<unknown>('/api/v1/slots', { signal });
    if (Array.isArray(data)) return data as SlotData[];
    if (isObject(data) && Array.isArray(data.slots)) return data.slots as SlotData[];
    return [];
  }

  // ── Runtime config ─────────────────────────────────────────────

  async getRuntimeConfig(): Promise<Record<string, unknown>> {
    return this._json<Record<string, unknown>>('/internal/config');
  }

  async setRuntimeConfig(changes: Record<string, unknown>): Promise<Record<string, unknown>> {
    return this._json<Record<string, unknown>>('/internal/set', {
      method: 'POST',
      body: changes,
    });
  }

  async getDefaultContextSize(): Promise<LemonadeContextDefault | undefined> {
    const data = await this.getRuntimeConfig();
    const n = Number(data.ctx_size);

    if (!Number.isFinite(n)) return undefined;
    if (n === -1) return 'auto';
    if (n > 0) return Math.round(n);

    return undefined;
  }

  // ── Log level ───────────────────────────────────────────────────

  async getLogLevel(): Promise<string> {
    const data = await this.getRuntimeConfig();
    return (data.log_level as string) || 'info';
  }

  async setLogLevel(level: string): Promise<{ status: string; level: string }> {
    const response = await this.setRuntimeConfig({ log_level: level });
    const updated = isObject(response.updated) ? response.updated : {};
    return {
      status: typeof response.status === 'string' ? response.status : 'success',
      level: typeof updated.log_level === 'string' ? updated.log_level : level,
    };
  }

  // ── Log stream (WebSocket) ──────────────────────────────────────

  connectLogStream(callbacks: LogStreamCallbacks, afterSeq?: number | null): LogStreamHandle {
    let closed = false;
    let socket: WebSocket | null = null;
    const connection = this.connectionSnapshot();

    const tryFallback = () => {
      if (!this.isCurrentConnection(connection)) {
        if (!closed) callbacks.onDisconnected?.();
        return;
      }
      // Fall back to the dedicated websocket_port from /health (legacy port ~9000).
      // This handles stale-binary scenarios where the main port doesn't yet support
      // WebSocket upgrades. /logs/stream is served on both the main port and this port.
      const fallbackPort = this._healthData?.websocket_port;
      if (!fallbackPort) {
        if (!closed) callbacks.onError?.('Could not connect to log stream.');
        return;
      }
      const fallbackUrl = this._buildWebSocketUrl('/logs/stream', fallbackPort);
      this._openLogSocket(fallbackUrl, callbacks, connection, afterSeq)
        .then(openedSocket => {
          if (closed) { openedSocket.close(1000, 'OK'); return; }
          socket = openedSocket;
        })
        .catch(() => {
          if (!closed) callbacks.onError?.('Could not connect to log stream.');
        });
    };

    const wsUrl = this._buildWebSocketUrl('/logs/stream');
    this._openLogSocket(wsUrl, callbacks, connection, afterSeq, true)
      .then(openedSocket => {
        if (closed) {
          openedSocket.close(1000, 'OK');
          return;
        }
        socket = openedSocket;
      })
      .catch(() => {
        if (!closed) tryFallback();
      });

    return {
      close: () => {
        closed = true;
        socket?.close(1000, 'OK');
      },
    };
  }

  async connectRealtimeTranscription(model: string, callbacks: RealtimeTranscriptionCallbacks = {}): Promise<RealtimeTranscriptionHandle> {
    const query = new URLSearchParams({ model });
    const connection = this.connectionSnapshot();
    const mainUrl = this._buildWebSocketUrl('/v1/realtime', undefined, query);
    try {
      return await this._openRealtimeSocket(mainUrl, model, callbacks, connection);
    } catch {
      this.assertCurrentConnection(connection);
      const health = this._healthData || await this.health();
      this.assertCurrentConnection(connection);
      if (!health.websocket_port) throw new Error('Server did not advertise a realtime WebSocket port.');
      const legacyUrl = this._buildWebSocketUrl('/realtime', health.websocket_port, query);
      return this._openRealtimeSocket(legacyUrl, model, callbacks, connection);
    }
  }

  // ── Backend management ──────────────────────────────────────────

  async installBackend(
    recipe: string,
    backend: string,
    callbacks?: { onProgress?: (data: Record<string, unknown>) => void; onComplete?: () => void; onError?: (err: Error) => void },
  ): Promise<void> {
    const completeBackendInstall = () => {
      callbacks?.onComplete?.();
      this._notifyModelsChanged();
    };
    const connection = this.connectionSnapshot();

    try {
      const resp = await this._fetch('/api/v1/install', {
        method: 'POST',
        body: { recipe, backend, stream: true, subscribe: false },
        cache: 'no-store',
      });
      this.assertCurrentConnection(connection);

      const contentType = resp.headers.get('content-type') || '';
      if (!contentType.includes('text/event-stream')) {
        const data = await resp.json().catch(() => ({} as Record<string, unknown>)) as Record<string, unknown>;
        this.assertCurrentConnection(connection);
        const error = downloadPayloadErrorMessage(data);
        if (error) throw new Error(error);
        callbacks?.onProgress?.(data);
        if (downloadPayloadCompleted(data) || (data as any).action) {
          completeBackendInstall();
          return;
        }
      } else {
        const reader = resp.body?.getReader();
        if (!reader) throw new Error('No response body');
        const dec = new TextDecoder();
        let buf = '';
        let currentEventType = 'progress';
        let sawTerminal = false;

        while (true) {
          const { done, value } = await this._readForConnection(connection, reader);
          if (done) break;
          buf += dec.decode(value, { stream: true });
          const lines = buf.split('\n');
          buf = lines.pop() || '';
          for (const line of lines) {
            if (line.startsWith('event:')) {
              currentEventType = line.substring(6).trim() || 'progress';
              continue;
            }
            if (!line.startsWith('data:')) continue;
            const d = JSON.parse(line.substring(5).trim()) as Record<string, unknown>;
            const eventError = currentEventType === 'error'
              ? (d.error || d.message || d.detail || 'Unknown backend install error')
              : downloadPayloadErrorMessage(d);
            if (eventError) throw new Error(String(eventError));
            callbacks?.onProgress?.(d);
            const progressData = currentEventType === 'complete'
              ? {
                  ...d,
                  status: 'completed',
                  complete: true,
                  running: false,
                }
              : d;

            callbacks?.onProgress?.(progressData);

            if (currentEventType === 'complete' || downloadPayloadCompleted(progressData)) {
              sawTerminal = true;
            }
          }
        }

        if (sawTerminal) {
          completeBackendInstall();
          return;
        }
      }

      const downloadName = `${recipe}:${backend}`;
      const match = (await this.downloads().catch(() => []))
        .find(download => String(download.id || '') === `backend:${downloadName}` || String(download.model_name || download.name || '') === downloadName);
      this.assertCurrentConnection(connection);
      const matchError = downloadPayloadErrorMessage(match);
      if (matchError) throw new Error(matchError);
      if (match && downloadPayloadCompleted(match) && match.running !== true) {
        completeBackendInstall();
        return;
      }

      completeBackendInstall();
    } catch (err) {
      callbacks?.onError?.(err as Error);
      if (!(err instanceof ObsoleteConnectionError)) this._notifyModelsChanged();
    }
  }

  async uninstallBackend(recipe: string, backend: string): Promise<unknown> {
    const result = await this._json('/api/v1/uninstall', {
      method: 'POST',
      body: { recipe, backend },
    });
    this._notifyModelsChanged();
    return result;
  }

  // ── Persistent downloads ───────────────────────────────────────

  async downloads(): Promise<DownloadProgressEvent[]> {
    const data = await this._json<unknown>('/api/v1/downloads', { cache: 'no-store' } as LemonadeRequestInit);
    if (Array.isArray(data)) return data as DownloadProgressEvent[];
    if (isObject(data) && Array.isArray(data.downloads)) return data.downloads as DownloadProgressEvent[];
    return [];
  }


  async createJob(name: string, steps: unknown[], inputs: Record<string, unknown> = {}): Promise<{ id: string }> {
    return this._json<{ id: string }>('/api/v1/jobs', {
      method: 'POST',
      body: { name, definition: { steps }, inputs },
    });
  }

  async getJob(id: string, signal?: AbortSignal): Promise<JobRecord> {
    return this._json<JobRecord>(`/api/v1/jobs/${encodeURIComponent(id)}`, {
      cache: 'no-store',
      signal,
    } as LemonadeRequestInit);
  }

  async listJobs(): Promise<JobRecord[]> {
    const data = await this._json<unknown>('/api/v1/jobs', { cache: 'no-store' } as LemonadeRequestInit);
    if (Array.isArray(data)) return data as JobRecord[];
    if (isObject(data) && Array.isArray(data.jobs)) return data.jobs as JobRecord[];
    return [];
  }

  async interruptJob(id: string): Promise<void> {
    await this._fetch(`/api/v1/jobs/${encodeURIComponent(id)}/interrupt`, { method: 'POST' });
  }

  async pauseJob(id: string): Promise<void> {
    await this._fetch(`/api/v1/jobs/${encodeURIComponent(id)}/pause`, { method: 'POST' });
  }

  async resumeJob(id: string): Promise<void> {
    await this._fetch(`/api/v1/jobs/${encodeURIComponent(id)}/resume`, { method: 'POST' });
  }

  async deleteJob(id: string): Promise<void> {
    await this._fetch(`/api/v1/jobs/${encodeURIComponent(id)}`, { method: 'DELETE' });
  }

  async controlDownload(downloadId: string, action: 'pause' | 'cancel' | 'remove'): Promise<unknown> {
    const result = await this._json('/api/v1/downloads/control', {
      method: 'POST',
      body: { id: downloadId, action },
    });
    this._notifyModelsChanged();
    return result;
  }

  private _downloadModelName(download: DownloadProgressEvent): string {
    const id = typeof download.id === 'string' ? download.id : '';
    const modelName = String(download.model_name || download.name || '').trim();
    if (modelName) return modelName;
    return id.startsWith('model:') ? id.slice('model:'.length) : id;
  }

  private _isMatchingModelDownload(download: DownloadProgressEvent, modelName: string): boolean {
    const target = modelName.trim().toLowerCase();
    const candidate = this._downloadModelName(download).trim().toLowerCase();
    const id = String(download.id || '').toLowerCase();
    const type = String(download.type || '').toLowerCase();
    if (id.startsWith('backend:') || (type && type !== 'model')) return false;
    return candidate === target || id === `model:${target}` || id.endsWith(`:${target}`);
  }

  /**
   * Refuse a load while lemond still owns an active/paused/finalizing download
   * for the same model. Some registry snapshots expose `downloaded: true` as
   * soon as the destination file exists, before the download is complete; a
   * load request at that point can wait behind the server download lock and
   * make an ordinary UI action look hung.
   *
   * The check is best-effort for older/unreachable download endpoints: only a
   * positively identified in-progress job blocks the load.
   */
  private async _assertModelNotDownloading(modelName: string): Promise<void> {
    let downloads: DownloadProgressEvent[];
    try {
      downloads = await this.downloads();
    } catch {
      return;
    }

    const match = downloads.find(download => this._isMatchingModelDownload(download, modelName));
    if (!match) return;

    const status = downloadPayloadStatus(match);
    const stopped = match.running !== true;
    const stoppedTerminal = stopped && (
      downloadPayloadCompleted(match)
      || Boolean(downloadPayloadErrorMessage(match))
      || status === 'cancelled'
      || status === 'canceled'
    );
    if (stoppedTerminal) return;

    throw new Error(`Model "${modelName}" is still downloading. Wait for the download to finish before loading it.`);
  }

  private async _waitForModelDownloadTerminal(
    modelName: string,
    signal: AbortSignal | undefined,
    onProgress: PullCallbacks['onProgress'] | undefined,
    initialJobSeen = false,
    connection: ConnectionSnapshot = this.connectionSnapshot(),
  ): Promise<DownloadProgressEvent | null> {
    const started = performance.now();
    let sawServerJob = initialJobSeen;
    let consecutiveMissingSnapshots = 0;
    let snapshotErrorsStartedAt: number | undefined;
    const snapshotErrorTimeoutMs = 300_000;

    while (!signal?.aborted) {
      this.assertCurrentConnection(connection);
      let downloads: DownloadProgressEvent[] = [];
      try {
        downloads = await this.downloads();
        snapshotErrorsStartedAt = undefined;
      } catch (error) {
        this.assertCurrentConnection(connection);
        const timestamp = Date.now();
        snapshotErrorsStartedAt ??= timestamp;
        if (timestamp - snapshotErrorsStartedAt >= snapshotErrorTimeoutMs) {
          throw new Error(`Timed out refreshing server download state: ${error instanceof Error ? error.message : 'Unknown error'}`);
        }
        await new Promise(resolve => setTimeout(resolve, 500));
        continue;
      }

      const match = downloads.find(download => this._isMatchingModelDownload(download, modelName));
      if (match) {
        sawServerJob = true;
        consecutiveMissingSnapshots = 0;
        const matchError = downloadPayloadErrorMessage(match);
        onProgress?.(match);
        if (matchError) throw new Error(matchError);

        const stopped = match.running !== true;
        const status = String(match.status || '').toLowerCase();
        if ((status === 'paused' || status === 'cancelled' || status === 'canceled') && stopped) return null;
        if (downloadPayloadCompleted(match) && stopped) return match;
      } else if (sawServerJob) {
        consecutiveMissingSnapshots += 1;
        if (consecutiveMissingSnapshots >= 10) {
          // Do not infer completion from `/models`. During a pull the registry
          // may report `downloaded: true` as soon as a partial destination file
          // exists. Only an explicit terminal download snapshot/SSE event is a
          // safe completion signal.
          throw new Error(`Download for ${modelName} disappeared before completion.`);
        }
      } else if (performance.now() - started > 30000) {
        throw new Error(`Download did not appear in the server download list for ${modelName}.`);
      }

      await new Promise(resolve => setTimeout(resolve, 500));
    }

    return null;
  }

  // ── Pull variants (HF model file discovery) ────────────────────

  async pullVariants(
    checkpoint: string,
    source: ModelRegistryProvider = 'huggingface',
    signal?: AbortSignal,
  ): Promise<PullVariantsResult> {
    const params = new URLSearchParams({ checkpoint, source });
    return this._json(`/api/v1/pull/variants?${params}`, { signal });
  }

  async registrySearch(
    source: ModelRegistryProvider,
    query: string,
    limit = 14,
    signal?: AbortSignal,
  ): Promise<RegistrySearchResponse> {
    const search = (format: 'gguf' | 'loom') => this._json<RegistrySearchResponse>(
      `/api/v1/registry/search?${new URLSearchParams({ source, query, limit: String(limit), format })}`,
      { signal },
    );
    if (source !== 'huggingface') return search('gguf');

    // Loom bundles are a separate Hugging Face tag; a failure there must not
    // take the GGUF results down with it.
    const [gguf, loom] = await Promise.all([search('gguf'), search('loom').catch(() => null)]);
    const seen = new Set((gguf.results || []).map(result => result.repository_id));
    const extra = (loom?.results || []).filter(result => !seen.has(result.repository_id));
    return { ...gguf, results: [...(gguf.results || []), ...extra] };
  }

  // ── Model registration / pull ───────────────────────────────────

  /**
   * Persist a user model or collection definition without downloading weights.
   */
  async registerModelDefinition(modelName: string, opts?: Record<string, unknown>): Promise<Record<string, unknown>> {
    const result = await this._json<Record<string, unknown>>('/api/v1/models/register', {
      method: 'POST',
      body: {
        ...(opts || {}),
        model_name: modelName,
      },
      cache: 'no-store',
    });
    this._notifyModelsChanged();
    return result;
  }

  // Model updates are checked and selected by lemond, not the GUI.
  async startModelSync(models?: string[]): Promise<ModelSyncStatus> {
    return this._json<ModelSyncStatus>('/internal/models/sync', {
      method: 'POST',
      body: { async: true, ...(models ? { models } : {}) },
      auth: 'admin',
      cache: 'no-store',
    });
  }

  async getModelSyncStatus(): Promise<ModelSyncStatus> {
    return this._json<ModelSyncStatus>('/internal/models/sync/status', {
      auth: 'admin',
      cache: 'no-store',
    });
  }

  // ── SSE: Pull (model download) ──────────────────────────────────

  async pullModel(modelName: string, callbacks: PullCallbacks = {}, opts?: Record<string, unknown>): Promise<void> {
    const { onProgress, onComplete, onError, signal } = callbacks;
    const connection = this.connectionSnapshot();
    try {
      const body: Record<string, unknown> = {
        ...(opts || {}),
        model_name: modelName,
        stream: true,
        // Let lemond own the download. The UI observes /downloads, just like
        // Lemonade main, instead of deciding completion from a renderer stream.
        subscribe: false,
      };

      const resp = await this._fetch('/api/v1/pull', {
        method: 'POST',
        body,
        signal,
        cache: 'no-store',
      });
      this.assertCurrentConnection(connection);

      const contentType = resp.headers.get('content-type') || '';
      if (contentType.includes('text/event-stream')) {
        const reader = resp.body?.getReader();
        if (!reader) throw new Error('No response body');

        const dec = new TextDecoder();
        let buf = '';
        let currentEventType = 'progress';
        let terminalPayload: DownloadProgressEvent | null = null;

        try {
          while (true) {
            if (signal?.aborted) {
              await reader.cancel();
              return;
            }
            const { done, value } = await this._readForConnection(connection, reader);
            if (done) break;
            buf += dec.decode(value, { stream: true });
            const lines = buf.split('\n');
            buf = lines.pop() || '';

            for (const line of lines) {
              if (line.startsWith('event:')) {
                currentEventType = line.substring(6).trim() || 'progress';
                continue;
              }
              if (!line.startsWith('data:')) continue;

              const data = JSON.parse(line.substring(5).trim()) as DownloadProgressEvent;
              const eventError = currentEventType === 'error'
                ? (data.error || data.message || data.detail || 'Unknown download error')
                : downloadPayloadErrorMessage(data);
              if (eventError) throw new Error(String(eventError));

              onProgress?.(data);
              if (currentEventType === 'complete' || downloadPayloadCompleted(data)) {
                terminalPayload = data;
              }
            }
          }
        } finally {
          if (signal?.aborted) reader.cancel().catch(() => undefined);
        }

        // Prefer the server registry as the source of truth, so a 404/failed job
        // cannot become completed merely because an SSE response ended.
        const terminal = await this._waitForModelDownloadTerminal(
          modelName,
          signal,
          onProgress,
          terminalPayload != null,
          connection,
        ).catch(async error => {
          if (error instanceof ObsoleteConnectionError) throw error;
          if (terminalPayload && downloadPayloadCompleted(terminalPayload) && terminalPayload.running !== true) {
            return terminalPayload;
          }
          throw error;
        });
        if (terminal) {
          onComplete?.(terminal);
          this._notifyModelsChanged();
        }
        return;
      }

      const startedSnapshot = await resp.json().catch(() => ({} as DownloadProgressEvent)) as DownloadProgressEvent;
      this.assertCurrentConnection(connection);
      const initialError = downloadPayloadErrorMessage(startedSnapshot);
      if (initialError) throw new Error(initialError);
      onProgress?.(startedSnapshot);

      const terminal = downloadPayloadCompleted(startedSnapshot) && startedSnapshot.running !== true
        ? startedSnapshot
        : await this._waitForModelDownloadTerminal(modelName, signal, onProgress, true, connection);

      if (terminal) {
        const terminalError = downloadPayloadErrorMessage(terminal);
        if (terminalError) throw new Error(terminalError);
        onComplete?.(terminal);
        this._notifyModelsChanged();
      }
    } catch (err) {
      if ((err as Error).name === 'AbortError') return;
      onError?.(err as Error);
    }
  }

  // ── SSE: Chat completions ───────────────────────────────────────

  async chatCompletion(
    model: string,
    messages: ChatMessage[],
    callbacks: ChatCompletionCallbacks = {}
  ): Promise<void> {
    const { onToken, onReasoning, onStats, onDone, onToolCalls, onError, params, tools, signal, includeUsage } = callbacks;
    const t0 = performance.now();
    let firstTokenTime: number | null = null;
    let lastTokenTime: number | null = null;
    let reasoningStartTime: number | null = null;
    let reasoningEndTime: number | null = null;
    let reasoningClosed = false;
    let routeDecision: Record<string, unknown> | null = null;
    let finishReason: string | null = null;
    const tokenCounts = newChatTokenCounts();
    const initialContext = estimateChatContextUsage(messages, tools);
    let streamedAnswerLength = 0;
    let streamedThinkingLength = 0;
    let firstReadLength = 0;
    const completionCount = () => {
      const { usageCompletion, timingCompletion } = tokenCounts;
      if (usageCompletion !== null && usageCompletion > 0) return usageCompletion;
      if (timingCompletion !== null && timingCompletion > 0) return timingCompletion;
      return streamedAnswerLength + streamedThinkingLength > 0 ? null : usageCompletion ?? timingCompletion;
    };
    let measuredContext: ChatContextUsage | null = null;
    let lastMeasuredPrompt: number | null = null;
    let lastMeasuredCache: number | null = null;
    const currentContext = (): ChatContextUsage => {
      // llama.cpp prompt_n excludes cached tokens; usage.prompt_tokens does not.
      const timingPrompt = tokenCounts.timingProcessed === null
        ? null : tokenCounts.timingProcessed + (tokenCounts.timingCache ?? 0);
      const prompt = tokenCounts.usagePrompt ?? timingPrompt;
      const cached = tokenCounts.usageCache ?? tokenCounts.timingCache;
      if (prompt !== null && (prompt !== lastMeasuredPrompt || cached !== lastMeasuredCache)) {
        measuredContext = buildChatContextUsage(messages, tools, prompt, null, cached);
        lastMeasuredPrompt = prompt;
        lastMeasuredCache = cached;
      }
      return withGeneratedContextUsage(
        measuredContext ?? initialContext,
        streamedAnswerLength,
        streamedThinkingLength,
        completionCount(),
        tokenCounts.usageReasoning,
      );
    };

    const streamStats = () => {
      const context = currentContext();
      const reportedTps = tokenCounts.timingDecodeTps ?? tokenCounts.usageDecodeTps;
      const timedTokens = tokenCounts.timingCompletion || completionCount() || 0;
      const timedTps = tokenCounts.timingDecodeMs !== null && timedTokens > 0
        ? timedTokens * 1000 / tokenCounts.timingDecodeMs : null;
      const backendTps = reportedTps ?? timedTps;
      const decodeMs = firstTokenTime !== null && lastTokenTime !== null ? lastTokenTime - firstTokenTime : 0;
      const outputLength = streamedAnswerLength + streamedThinkingLength;
      const tokensAfterFirst = outputLength > firstReadLength
        ? (context.completionTokens ?? 0) * (outputLength - firstReadLength) / outputLength : 0;
      return {
        tps: backendTps ?? (decodeMs >= 1 ? tokensAfterFirst * 1000 / decodeMs : 0),
        tpsEstimated: backendTps === null,
        ttft: firstTokenTime !== null ? firstTokenTime - t0 : null,
        tokens: context.answerTokens ?? 0,
        reasoningTokens: context.thinkingTokens ?? 0,
        context,
      };
    };

    const reasoningElapsedMs = (now: number): number | null => {
      if (reasoningStartTime == null) return null;
      return Math.max(0, (reasoningEndTime ?? now) - reasoningStartTime);
    };

    const buildDoneStats = (now: number, full: string, reasoning: string, respId: string | null): ChatCompletionStats => {
      if (reasoningStartTime != null && !reasoningClosed) {
        reasoningEndTime = now;
        reasoningClosed = true;
      }
      const stats = streamStats();
      return {
        ...stats,
        content: full,
        reasoning,
        finishReason,
        id: respId,
        tps: stats.tps > 0 ? stats.tps.toFixed(1) : '0',
        ttft: stats.ttft?.toFixed(0) ?? null,
        reasoningElapsedMs: reasoningElapsedMs(now),
        route: routeDecision,
      };
    };

    const emitStats = () => {
      const now = performance.now();
      onStats?.({
        ...streamStats(),
        reasoningElapsedMs: reasoningElapsedMs(now),
        elapsed: now - t0,
      });
    };

    // Timer-based stats: update every 200ms so display stays live even between tokens
    const statsInterval = onStats ? setInterval(emitStats, 200) : undefined;

    try {
      const { samplingForModel } = await import(
        /* webpackChunkName: "model-configuration" */ './modelConfiguration'
      );
      const requestModelInfo = this.allModels.find(candidate => modelInfoKey(candidate).toLowerCase() === model.trim().toLowerCase()) || null;
      const requestRecipe = String((requestModelInfo as any)?.recipe || '').trim().toLowerCase();
      const isRouterRequest = requestRecipe === 'collection.router' || requestRecipe.startsWith('collection.router.');
      const body: Record<string, unknown> = { model, messages, ...samplingForModel(model, requestModelInfo), ...(params || {}), stream: true };
      if (isRouterRequest && body.route_trace === undefined) body.route_trace = true;
      if (tools && tools.length > 0) body.tools = tools;
      if (includeUsage) {
        const options = isObject(body.stream_options) ? body.stream_options : {};
        body.stream_options = { ...options, include_usage: true };
      }
      const connection = this.connectionSnapshot();
      const resp = await this._fetch('/api/v1/chat/completions', {
        method: 'POST',
        body,
        signal,
        includeSessionHeaders: true,
      });
      this.assertCurrentConnection(connection);

      const reader = resp.body!.getReader();
      const dec = new TextDecoder();
      let buf = '';
      let full = '';
      let reasoning = '';
      let respId: string | null = null;
      const pendingToolCalls: Map<number, { id: string; type: 'function'; function: { name: string; arguments: string } }> = new Map();

      while (true) {
        const { done, value } = await reader.read();
        if (!this.isCurrentConnection(connection)) {
          await reader.cancel().catch(() => undefined);
          throw new ObsoleteConnectionError();
        }
        if (done) break;
        const receivedAt = performance.now();
        buf += dec.decode(value, { stream: true });
        const lines = buf.split('\n');
        buf = lines.pop()!;

        for (const line of lines) {
          const t = line.trim();
          if (!t.startsWith('data:')) continue;
          const payload = t.slice(5).trimStart();
          if (payload === '[DONE]') {
            clearInterval(statsInterval);
            // A length-limited stream may contain an incomplete function call.
            // Let the caller report the limit instead of executing it.
            if (pendingToolCalls.size > 0 && finishReason !== 'length') {
              onToolCalls?.(Array.from(pendingToolCalls.values()));
              return;
            }
            const now = performance.now();
            onDone?.(buildDoneStats(now, full, reasoning, respId));
            return;
          }
          try {
            const chunk = JSON.parse(payload);
            collectChatTokenCounts(tokenCounts, chunk);
            if (isObject(chunk.x_lemonade_route)) routeDecision = { ...chunk.x_lemonade_route };
            // If the Router already selected a candidate, keep that attribution in surfaced errors.
            if (chunk.error) {
              clearInterval(statsInterval);
              const baseMessage = chunk.error.message || 'Server streaming error';
              const routeTo = String(routeDecision?.route_to || '').trim();
              onError?.(new Error(routeTo ? `${baseMessage} (Router selected ${routeTo}.)` : baseMessage));
              return;
            }
            respId = chunk.id || respId;
            const choice = chunk.choices?.[0];
            if (typeof choice?.finish_reason === 'string') finishReason = choice.finish_reason;
            const delta = choice?.delta;
            const before = streamedAnswerLength + streamedThinkingLength;
            // Handle reasoning/thinking tokens (Qwen3.5, etc.)
            if (delta?.reasoning_content) {
              reasoningStartTime ??= receivedAt;
              reasoningEndTime = receivedAt;
              reasoningClosed = false;
              streamedThinkingLength += delta.reasoning_content.length;
              reasoning += delta.reasoning_content;
              onReasoning?.(delta.reasoning_content, reasoning);
            }
            if (delta?.content) {
              if (reasoningStartTime != null && !reasoningClosed) {
                reasoningEndTime = receivedAt;
                reasoningClosed = true;
              }
              streamedAnswerLength += delta.content.length;
              full += delta.content;
              onToken?.(delta.content, full);
            }
            // Accumulate tool calls (streamed incrementally)
            if (delta?.tool_calls) {
              for (const tc of delta.tool_calls) {
                const idx = tc.index ?? 0;
                if (!pendingToolCalls.has(idx)) {
                  pendingToolCalls.set(idx, {
                    id: tc.id || '',
                    type: 'function',
                    function: { name: '', arguments: '' },
                  });
                }
                const entry = pendingToolCalls.get(idx)!;
                if (tc.id) entry.id = tc.id;
                if (tc.function?.name) {
                  streamedAnswerLength += tc.function.name.length - entry.function.name.length;
                  entry.function.name = tc.function.name;
                }
                if (tc.function?.arguments) {
                  streamedAnswerLength += tc.function.arguments.length;
                  entry.function.arguments += tc.function.arguments;
                }
              }
            }
            const addedLength = streamedAnswerLength + streamedThinkingLength - before;
            if (addedLength > 0) {
              firstTokenTime ??= receivedAt;
              if (firstTokenTime === receivedAt) firstReadLength += addedLength;
              lastTokenTime = receivedAt;
            }
            if (onStats && (isObject(chunk.usage) || isObject(chunk.timings))) emitStats();
          } catch {}
        }
      }
      // Accept an explicit final [DONE] even without the usual trailing newline.
      if (/^data: *\[DONE\]$/.test(buf.trim())) {
        clearInterval(statsInterval);
        if (pendingToolCalls.size > 0 && finishReason !== 'length') {
          onToolCalls?.(Array.from(pendingToolCalls.values()));
        } else {
          onDone?.(buildDoneStats(performance.now(), full, reasoning, respId));
        }
        return;
      }
      // An incomplete SSE transport is not a successful completion, even if
      // some content or tool-call arguments were already streamed.
      clearInterval(statsInterval);
      onError?.(new Error('Chat stream ended before [DONE]; the response may be incomplete.'));
    } catch (err) {
      clearInterval(statsInterval);
      onError?.(err as Error);
    }
  }

  async chatCompletionOnce(
    model: string,
    messages: ChatMessage[],
    params: Record<string, unknown> = {},
    signal?: AbortSignal,
  ): Promise<string> {
    if (signal?.aborted) throw new DOMException('Chat completion was cancelled.', 'AbortError');
    const { samplingForModel } = await import(
      /* webpackChunkName: "model-configuration" */ './modelConfiguration'
    );
    const data = await this._json<Record<string, any>>('/api/v1/chat/completions', {
      method: 'POST',
      body: { model, messages, stream: false, ...samplingForModel(model, this.allModels.find(candidate => modelInfoKey(candidate).toLowerCase() === model.trim().toLowerCase()) || null), ...params },
      includeSessionHeaders: true,
      signal,
    });
    if (data.error) {
      throw new Error(data.error?.message || 'Chat completion failed');
    }
    const message = data.choices?.[0]?.message;
    const content = message?.content;
    if (typeof content === 'string') return content;
    if (Array.isArray(content)) {
      return content.map((part: any) => typeof part?.text === 'string' ? part.text : '').join('').trim();
    }
    return '';
  }

  // ── Connection management ───────────────────────────────────────

  async connect(): Promise<boolean> {
    if (this._connectInFlight) return this._connectInFlight;

    this._setStatus('connecting');
    const request = (async () => Boolean(await this.refresh()))();
    this._connectInFlight = request;
    try {
      return await request;
    } finally {
      if (this._connectInFlight === request) this._connectInFlight = null;
    }
  }

  /**
   * Revalidate an established connection without publishing a transient
   * "connecting" state. Background polling used to call `connect()` every
   * 15 seconds, which made the whole React tree observe
   * connected -> connecting -> connected even when nothing changed. Besides
   * the visible status flicker, dependent views re-fetched and re-rendered,
   * interrupting text selection in Chat and making otherwise static controls
   * in Models/Connect appear to refresh periodically.
   */
  private async _pollConnection(): Promise<boolean> {
    try {
      await this.health();
      return true;
    } catch (err) {
      if (err instanceof ObsoleteConnectionError) return false;
      this._lastConnectionError = friendlyErrorMessage(err);
      this._healthData = null;
      this._healthDataSignature = '';
      this._setStatus('disconnected');
      return false;
    }
  }

  async ensureModelState(): Promise<{ health: HealthData; models: ModelsData } | null> {
    if (this._healthData && this._modelsData) {
      return { health: this._healthData, models: this._modelsData };
    }
    return this.refresh();
  }

  async refresh(): Promise<{ health: HealthData; models: ModelsData } | null> {
    if (this._refreshInFlight) {
      if (this._refreshGenerationInFlight !== this._modelStateGeneration) {
        this._refreshQueued = true;
      }
      const current = this._refreshInFlight;
      const result = await current;
      const followUp = this._refreshInFlight;
      if (followUp && followUp !== current) return followUp;
      if (this._refreshQueued && this._refreshInFlight === null) {
        this._refreshQueued = false;
        return this.refresh();
      }
      return result;
    }

    const generationAtStart = this._modelStateGeneration;
    const modelsRevisionAtStart = this._modelsFetchRevision;
    this._refreshGenerationInFlight = generationAtStart;
    this._setModelStateRefreshing(true);
    const request = (async (): Promise<{ health: HealthData; models: ModelsData } | null> => {
      for (let attempt = 0; ; attempt += 1) try {
        const health = await this.health();
        let models: ModelsData;
        try {
          models = this._modelsData && this._modelsFetchRevision > modelsRevisionAtStart
            ? this._modelsData
            : await this.models(true);
        } catch (err) {
          if (err instanceof ObsoleteConnectionError) throw err;
          // Health is the connection source of truth. Some tests and lightweight
          // servers expose health/MCP before the model registry is available; do
          // not flip the whole app back to disconnected merely because /models
          // failed after /health succeeded. Keep the previous registry if present,
          // otherwise use an empty one until the next refresh.
          this._lastConnectionError = friendlyErrorMessage(err);
          models = this._modelsData || { data: [] };
          if (!this._modelsData) {
            this._modelsData = models;
            this._modelsDataSignature = JSON.stringify(models);
          }
          this._publishModelState();
        }
        return { health, models };
      } catch (err) {
        // The connection changed under this attempt, so its answer belongs to
        // the previous server; ask the current one instead of reporting a failure.
        if (err instanceof ObsoleteConnectionError && attempt < 2) continue;
        this._lastConnectionError = friendlyErrorMessage(err);
        this._healthData = null;
        this._healthDataSignature = '';
        this._setStatus('disconnected');
        return null;
      }
    })();

    this._refreshInFlight = request;
    try {
      return await request;
    } finally {
      if (this._refreshInFlight === request) this._refreshInFlight = null;
      if (this._refreshGenerationInFlight === generationAtStart) this._refreshGenerationInFlight = -1;
      const needsFollowUp = this._refreshQueued || generationAtStart !== this._modelStateGeneration;
      this._refreshQueued = false;
      if (needsFollowUp) void this.refresh();
      else this._setModelStateRefreshing(false);
    }
  }

  startPolling(ms = 15000): void {
    this.stopPolling();
    this._pollTimer = setInterval(() => { void this._pollConnection(); }, ms);
  }

  stopPolling(): void {
    if (this._pollTimer) {
      clearInterval(this._pollTimer);
      this._pollTimer = null;
    }
  }
}

// Singleton export
export const api = new LemonadeAPI();
if (typeof window !== 'undefined') {
  (window as any).apiClient = api;
}
export default api;

/* ── HuggingFace search (standalone — external API) ────────── */

export interface RegistrySearchResult {
  repository_id?: string;
  display_name?: string;
  source?: string;
  description?: string;
  tags?: string[];
  task?: string;
  downloads?: number;
  likes?: number;
  has_gguf?: boolean;
  capabilities?: string[];
  input_modalities?: string[];
  output_modalities?: string[];
  model_type?: string;
  architecture?: string;
  library_name?: string;
  metadata?: Record<string, unknown>;
}

export interface RegistrySearchResponse {
  results?: RegistrySearchResult[];
  error?: string | { message?: string; path?: string };
}

export interface HFModelResult {
  id: string;           // e.g. "TheBloke/Llama-2-7B-GGUF"
  modelId: string;
  likes: number;
  downloads: number;
  tags: string[];
  createdAt?: string;
  pipeline_tag?: string;
  source?: ModelRegistryProvider;
  capabilities?: string[];
  input_modalities?: string[];
  output_modalities?: string[];
  model_type?: string;
  architecture?: string;
  library_name?: string;
  metadata?: Record<string, unknown>;
}

export async function searchHuggingFace(
  query: string,
  signal?: AbortSignal,
): Promise<HFModelResult[]> {
  const { filterHuggingFaceSearchResults, HUGGING_FACE_SEARCH_LIMIT } = await import(
    /* webpackChunkName: "huggingface-search-utils" */ './features/models/huggingFaceSearch'
  );
  if (typeof navigator !== 'undefined' && navigator.onLine === false) {
    throw new Error('Browser is offline; HuggingFace search is unavailable.');
  }
  const params = new URLSearchParams({
    search: query,
    filter: 'gguf',
    sort: 'downloads',
    direction: '-1',
    limit: String(HUGGING_FACE_SEARCH_LIMIT),
  });
  // Variant/file details are fetched on demand via pullVariants()
  const resp = await fetch(
    `https://huggingface.co/api/models?${params}`,
    { signal },
  );
  if (!resp.ok) {
    throw new Error(`HuggingFace search failed with HTTP ${resp.status}`);
  }
  const data = await resp.json();
  return Array.isArray(data)
    ? filterHuggingFaceSearchResults(data)
      .map((item: HFModelResult) => ({ ...item, source: 'huggingface' as const }))
    : [];
}

export async function searchModelScope(
  query: string,
  signal?: AbortSignal,
): Promise<HFModelResult[]> {
  const payload = await api.registrySearch('modelscope', query, 14, signal);
  if (payload.error) {
    const message = typeof payload.error === 'string'
      ? payload.error
      : payload.error.message || 'ModelScope registry search failed';
    throw new Error(message);
  }
  const deduplicated = new Map<string, HFModelResult>();
  for (const result of Array.isArray(payload.results) ? payload.results : []) {
    const id = typeof result.repository_id === 'string' ? result.repository_id.trim() : '';
    const source = typeof result.source === 'string' ? result.source.toLowerCase() : 'modelscope';
    if (!id || (source !== 'modelscope' && source !== 'ms')) continue;
    if (!deduplicated.has(id)) {
      deduplicated.set(id, {
        id,
        modelId: id,
        likes: typeof result.likes === 'number' ? result.likes : 0,
        downloads: typeof result.downloads === 'number' ? result.downloads : 0,
        tags: Array.isArray(result.tags) ? result.tags : [],
        pipeline_tag: typeof result.task === 'string' ? result.task : undefined,
        capabilities: Array.isArray(result.capabilities) ? result.capabilities : undefined,
        input_modalities: Array.isArray(result.input_modalities) ? result.input_modalities : undefined,
        output_modalities: Array.isArray(result.output_modalities) ? result.output_modalities : undefined,
        model_type: typeof result.model_type === 'string' ? result.model_type : undefined,
        architecture: typeof result.architecture === 'string' ? result.architecture : undefined,
        library_name: typeof result.library_name === 'string' ? result.library_name : undefined,
        metadata: isObject(result.metadata) ? result.metadata : undefined,
        source: 'modelscope',
      });
    }
  }
  return [...deduplicated.values()];
}
