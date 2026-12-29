import React, { Suspense, lazy, useState, useRef, useCallback, useEffect, useMemo } from 'react';
import type { ChatMessage, ChatCompletionStats, ConnectionStatus, LoadedModel, ModelInfo, ModelsData, RealtimeTranscriptionHandle } from '../api';
import { blobFromDataUrl } from '../api';
import { copyTextToClipboard } from '../clipboard';
import { downloadBlob } from '../download';
import { Icon, CapabilityIcon } from './Icon';

import WorkspaceMobileMenuButton from './WorkspaceMobileMenuButton';
import WorkspaceRailHeader from './WorkspaceRailHeader';
import { WorkspaceList, WorkspaceListRow } from './WorkspacePanels';
import { backendCompactLabel, capabilityColor } from '../modelPresentation';
import { scheduleIdleWork } from '../startupScheduler';
import { useI18n, type Translate } from '../i18n';
import ChatReadinessProgress from './ChatReadinessProgress';
import ContextMeter from './ContextMeter';

type HostModel = { name: string; recipe?: string; loaded: boolean; info: ModelInfo };
type HostModelList = { models?: HostModel[]; error?: string; connecting?: boolean };
// Rows of another host's models share the picker list with this host's options, whose row
// ids are bare model names.
const HOST_MODEL_ROW_PREFIX = 'host:';
const HOST_MODEL_ROW_SEPARATOR = ':';
const hostModelRowId = (hostId: string, name: string) => `${HOST_MODEL_ROW_PREFIX}${hostId}${HOST_MODEL_ROW_SEPARATOR}${name}`;
const parseHostModelRowId = (rowId: string): { hostId: string; name: string } | undefined => {
  if (!rowId.startsWith(HOST_MODEL_ROW_PREFIX)) return undefined;
  const separator = rowId.indexOf(HOST_MODEL_ROW_SEPARATOR, HOST_MODEL_ROW_PREFIX.length);
  if (separator <= HOST_MODEL_ROW_PREFIX.length) return undefined;
  return { hostId: rowId.slice(HOST_MODEL_ROW_PREFIX.length, separator), name: rowId.slice(separator + HOST_MODEL_ROW_SEPARATOR.length) };
};
// The first request after a lemond restart or over a freshly formed mesh path often gets
// no answer; about 22 s covers a device whose connection is still forming when the picker
// opens.
const HOST_MODEL_RETRY_MS = [1500, 3000, 6000, 12000];

const Model3DResult = lazy(() => import(/* webpackChunkName: "chat-model3d" */ './Model3DResult'));
const LogViewer = lazy(() => import(/* webpackChunkName: "chat-logs" */ './LogViewer'));
const EffectiveSettingsModal = lazy(() => import(/* webpackChunkName: "chat-effective-settings" */ './EffectiveSettingsModal'));
const LazyMarkdownMessage = lazy(() => import(/* webpackChunkName: "markdown-renderer" */ './MarkdownMessage'));
const MarkdownMessage: React.FC<React.ComponentProps<typeof LazyMarkdownMessage>> = props => (
  <Suspense fallback={<div className="message__content message__content--loading" aria-busy="true" />}>
    <LazyMarkdownMessage {...props} />
  </Suspense>
);
import { useChatStreaming, ToolCallEntry, ChatToolRuntime, ToolArtifact, type ChatThinkingMode } from '../hooks/useChatStreaming';
import { chatThinkingModesForModel, resolveChatThinkingMode, chatThinkingLabel, chatThinkingDescription } from '../features/chat/thinkingMode';
import { useAudioCapture } from '../hooks/useAudioCapture';
import { useFocusTrap } from '../hooks/useFocusTrap';
import {
  canSelectInComposer,
  capabilityBadge,
  capabilityFromLoaded,
  capabilityFromModelInfo,
  capabilityLabel,
  modelDisplayName,
  modelInitial,
  modelSupportsChatAudioInput,
  modelSupportsChatImageInput,
  ModelCapability,
  ModelSnapshot,
  selectPreferredLoadedModel,
  snapshotFromLoaded,
  snapshotFromModelInfo,
  snapshotFromName,
  snapshotIdentity,
  identityFor,
  isComposerSelectableCapability,
  isOnDemandModelInfo,
  isRouterRecipe,
  modelStructure,
} from '../modelCapabilities';
import { storageKey } from '../storage';
import { captureBrowserDraftSend, hasBrowserPromptContext, readBrowserPromptDraft, saveBrowserPromptDraft } from '../features/browserPrompt';
import {
  CHAT_HISTORY_PREFERENCE_EVENT,
  conversationVersion,
  deletedConversationIds,
  loadChatHistoryPreference,
  removeDeletedConversations,
  saveChatHistoryPreference,
  storedConversationId,
  storedConversationIds,
  tryWriteChatHistoryPreference,
} from '../features/chatHistory/historySettings';
import { prepareToolCallsForStorage } from '../features/chatHistory/toolCallPersistence';
import { ConversationImageRegistry } from '../features/images/imageRegistry';
import type { DownloadListItem } from '../features/downloadManager/downloadStore';
import { findModelInfoByName, getAudioTranscriptionComponent, getPrimaryChatComponent, getVisionChatComponent, isCollectionModel, virtualLoadedCollection } from '../features/collections/collectionModels';
import { LEMONADE_MCP_SERVER_ID, LEMONADE_MCP_TOOL_COUNT, MAX_MCP_SERVER_SELECTION, WEB_SEARCH_TOOL_NAME, isDefaultMcpTool, type McpServerToolOption } from '../tools/mcpMetadata';
import { isRouterModelInfo, preflightRouter, routerPreflightError } from '../features/router/routerRuntime';
import { NEXUS_CONNECTION_LABELS, NEXUS_LOCAL_HOST, nexusHostErrorRetryable, nexusHostRequest, nexusLemonadeServers, nexusServerUnavailable, selectNexusLemonadeServer, useNexusNetwork } from '../features/nexus/nexus';
import { LEMONADE_API_ROUTES } from '../features/nexus/protocol';
import { TTS_SETTINGS_EVENT, loadTtsPlaybackSettings, ttsVoiceFromRecipeOptions } from '../features/audio/ttsSettings';
import { selectDictationModel, updateDraftWithDictation } from '../features/audio/dictationModels';
import {
  LEMONADE_DEFAULT_CHAT_MODELS,
  lemonadeDefaultModel,
  lemonadeDefaultModelInfo,
  loadLastReadyModelName,
  loadPreferredDefaultModelName,
  modelInfoName,
  modelIsDownloaded,
  resolveLastReadyChatModel,
  saveLastReadyModelName,
  savePreferredDefaultModelName,
} from '../features/chatDefaultModels';
import { activateConversationModel, releaseConversationModel } from '../features/chatModelOverride';
import {
  GLOBAL_MODEL_SETTINGS_EVENT,
  loadGlobalModelSettings,
} from '../features/modelSettings/globalModelSettings';
import type { VideoGenerationControl, VideoGenerationResult, VideoJobRef } from '../api';
import {
  isVideoJobCanceled,
  isVideoJobStopUnconfirmed,
  parseVideoJobRef,
  recoverableVideoJobId,
  VideoJobDownloadError,
} from '../features/videoGeneration/videoJob';

interface Message {
  role: 'user' | 'assistant';
  content: string;
  images?: string[];  // transient display/vision representations, never persisted
  imageIds?: string[]; // stable within this session, never persisted
  imageMessageId?: string; // scoped upload ordering, never persisted
  generatedImages?: string[]; // transient generated image data URLs
  generatedImageNames?: string[];
  audioUrl?: string; // transient object URL for TTS output
  audioName?: string;
  model3dUrl?: string; // transient generated GLB object URL
  model3dName?: string;
  videoUrl?: string; // transient generated clip object URL
  videoName?: string;
  videoJob?: VideoJobRef; // a clip the chat lost track of; cleared once it is resumed
  thinking?: string;
  stats?: ChatCompletionStats;
  toolCalls?: ToolCallEntry[];
  model?: ModelSnapshot | null;
  isError?: boolean;
  completionWarning?: string;
  fromBrowserPrompt?: boolean;
}

interface Conversation {
  id: string;
  title: string;
  model: ModelSnapshot | null;
  messages: Message[];
  updatedAt: number;
  schemaVersion?: number;
  branchedFrom?: string;
}

const STORAGE_KEY = 'conversations';
const ACTIVE_KEY = 'active_conversation';
const STORAGE_VERSION = 3;

// Keep aligned with modelConfiguration.ts without pulling that feature module into the cold chat chunk.
const DEFAULT_CONTEXT_SIZE = 4096;

let apiClientPromise: Promise<(typeof import('../api'))['default']> | null = null;
function getApiClient(): Promise<(typeof import('../api'))['default']> {
  if (!apiClientPromise) {
    apiClientPromise = import(/* webpackChunkName: "api-client" */ '../api').then(module => module.default);
  }
  return apiClientPromise;
}

let downloadStoreModulePromise: Promise<typeof import('../features/downloadManager/downloadStore')> | null = null;
function getDownloadStoreModule(): Promise<typeof import('../features/downloadManager/downloadStore')> {
  if (!downloadStoreModulePromise) {
    downloadStoreModulePromise = import(
      /* webpackChunkName: "download-store" */ '../features/downloadManager/downloadStore'
    );
  }
  return downloadStoreModulePromise;
}

const CHAT_LOGS_WIDTH_KEY = 'chat_logs_split_width';
const CHAT_THINKING_MODE_KEY = 'chat_thinking_mode';
const CHAT_COMPOSER_INPUT_MIN_HEIGHT = 40;
const CHAT_COMPOSER_INPUT_MAX_HEIGHT = 200;
const CHAT_SCROLL_BOTTOM_THRESHOLD_PX = 12;

const CHAT_LOGS_DEFAULT_WIDTH = 520;
const CHAT_LOGS_DEFAULT_EDGE_RATIO = 0.60;
const CHAT_LOGS_MAX_EDGE_RATIO = 0.70;
const CHAT_LOGS_MIN_WIDTH = 340;
const CHAT_LOGS_MAX_WIDTH = 1280;
const CHAT_LOGS_MIN_REVEALED_CHAT_WIDTH = 360;
const CHAT_LOGS_RESIZER_WIDTH = 12;
const CHAT_RAIL_COLLAPSED_WIDTH = 56;
const CHAT_RAIL_EXPANDED_WIDTH = 248;
const CHAT_MOBILE_BREAKPOINT = 768;

function chatRailWidth(railExpanded = true): number {
  if (typeof window !== 'undefined' && window.innerWidth <= CHAT_MOBILE_BREAKPOINT) return 0;
  return railExpanded ? CHAT_RAIL_EXPANDED_WIDTH : CHAT_RAIL_COLLAPSED_WIDTH;
}

function chatLogsResizerWidth(): number {
  if (typeof window !== 'undefined' && window.innerWidth <= CHAT_MOBILE_BREAKPOINT) return 0;
  return CHAT_LOGS_RESIZER_WIDTH;
}

function maxChatLogsWidthForLayout(containerWidth: number, railExpanded = true): number {
  const railWidth = chatRailWidth(railExpanded);
  const resizerWidth = chatLogsResizerWidth();
  const availableWidth = Math.max(0, containerWidth - railWidth - resizerWidth);
  const chatWidthMax = availableWidth - CHAT_LOGS_MIN_REVEALED_CHAT_WIDTH;
  const edgeMax = Math.round(containerWidth * CHAT_LOGS_MAX_EDGE_RATIO) - railWidth - resizerWidth;
  const layoutMax = Math.min(chatWidthMax, edgeMax);
  return Math.max(CHAT_LOGS_MIN_WIDTH, Math.min(CHAT_LOGS_MAX_WIDTH, layoutMax));
}

function clampChatLogsWidth(width: number, containerWidth: number, railExpanded = true): number {
  return Math.max(
    CHAT_LOGS_MIN_WIDTH,
    Math.min(maxChatLogsWidthForLayout(containerWidth, railExpanded), Math.round(width)),
  );
}

function defaultChatLogsWidth(containerWidth: number, railExpanded = false): number {
  const railWidth = chatRailWidth(railExpanded);
  const resizerWidth = chatLogsResizerWidth();
  const edgeTarget = Math.round(containerWidth * CHAT_LOGS_DEFAULT_EDGE_RATIO);
  const layoutTarget = edgeTarget - railWidth - resizerWidth;
  return clampChatLogsWidth(
    Math.max(CHAT_LOGS_DEFAULT_WIDTH, layoutTarget),
    containerWidth,
    railExpanded,
  );
}

function initialChatLayoutWidth(): number {
  if (typeof window === 'undefined') return 1280;
  return Math.max(0, Math.round(window.innerWidth));
}

function loadChatLogsWidth(): number {
  const initialWidth = initialChatLayoutWidth();
  if (typeof window === 'undefined') return defaultChatLogsWidth(initialWidth, false);
  try {
    const raw = window.localStorage.getItem(scopedKey(CHAT_LOGS_WIDTH_KEY));
    const stored = raw === null ? Number.NaN : Number(raw);
    return Number.isFinite(stored)
      ? Math.max(CHAT_LOGS_MIN_WIDTH, Math.min(CHAT_LOGS_MAX_WIDTH, Math.round(stored)))
      : defaultChatLogsWidth(initialWidth, false);
  } catch {
    return defaultChatLogsWidth(initialWidth, false);
  }
}

function persistChatLogsWidth(width: number): void {
  try {
    window.localStorage.setItem(scopedKey(CHAT_LOGS_WIDTH_KEY), String(Math.round(width)));
  } catch {
    // Non-critical: split-pane width persistence is best-effort only.
  }
}

function generateId(): string {
  return Date.now().toString(36) + Math.random().toString(36).slice(2, 8);
}

function scopedKey(key: string): string {
  return storageKey(key);
}

function loadScopedStringArray(key: string): string[] | null {
  try {
    const raw = localStorage.getItem(scopedKey(key));
    if (!raw) return null;
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? parsed.map(value => String(value)).filter(Boolean) : null;
  } catch {
    return null;
  }
}

function saveScopedStringArray(key: string, values: string[] | null): void {
  try {
    if (values === null) localStorage.removeItem(scopedKey(key));
    else localStorage.setItem(scopedKey(key), JSON.stringify([...new Set(values.filter(Boolean))]));
  } catch {
    // Non-critical UI preference persistence.
  }
}

function loadChatThinkingMode(modelName: string): string {
  try {
    return localStorage.getItem(scopedKey(CHAT_THINKING_MODE_KEY + ':' + modelName))
      ?? localStorage.getItem(scopedKey(CHAT_THINKING_MODE_KEY)) ?? 'normal';
  } catch {
    return 'normal';
  }
}

function saveChatThinkingMode(modelName: string, mode: ChatThinkingMode): void {
  try {
    localStorage.setItem(scopedKey(CHAT_THINKING_MODE_KEY + ':' + modelName), mode);
  } catch {
    // Non-critical UI preference persistence.
  }
}

function resizeChatComposerInput(textarea: HTMLTextAreaElement | null): void {
  if (!textarea) return;

  // Measure from the content each time so the field can both grow and shrink.
  // This JS path is intentional instead of field-sizing: content so WebKit/Safari
  // gets the same behavior as Chromium.
  textarea.style.height = 'auto';
  const contentHeight = textarea.scrollHeight;
  const height = Math.min(
    CHAT_COMPOSER_INPUT_MAX_HEIGHT,
    Math.max(CHAT_COMPOSER_INPUT_MIN_HEIGHT, contentHeight),
  );
  textarea.style.height = `${height}px`;
  textarea.style.overflowY = contentHeight > CHAT_COMPOSER_INPUT_MAX_HEIGHT ? 'auto' : 'hidden';
}

function loadPersistencePreference(): boolean {
  return loadChatHistoryPreference();
}

function normalizeSnapshot(raw: unknown): ModelSnapshot | null {
  if (!raw) return null;
  if (typeof raw === 'string') {
    return { name: raw, type: 'unknown', capability: 'unknown' };
  }
  if (typeof raw !== 'object') return null;
  const obj = raw as Record<string, unknown>;
  const name = typeof obj.name === 'string' ? obj.name : (typeof obj.model_name === 'string' ? obj.model_name : '');
  if (!name) return null;
  const capability = typeof obj.capability === 'string' ? obj.capability as ModelCapability : 'unknown';
  return {
    name,
    type: typeof obj.type === 'string' ? obj.type : 'unknown',
    capability,
    recipe: typeof obj.recipe === 'string' ? obj.recipe : undefined,
    device: typeof obj.device === 'string' ? obj.device : undefined,
    checkpoint: typeof obj.checkpoint === 'string' ? obj.checkpoint : undefined,
  };
}

// Retry and Edit & Resend drop every message from `from` on, which would lose
// a job that can still be resumed.
function holdsVideoJob(messages: Message[], from: number): boolean {
  return messages.slice(from).some(m => m.videoJob);
}

function normalizeConversation(raw: unknown, stableId?: string): Conversation | null {
  if (!raw || typeof raw !== 'object') return null;
  const obj = raw as Record<string, unknown>;
  const id = stableId ?? storedConversationId(raw) ?? generateId();
  const messagesRaw = Array.isArray(obj.messages) ? obj.messages : [];
  const messages = messagesRaw
    .filter((m): m is Record<string, unknown> => !!m && typeof m === 'object')
    .map(m => ({
      role: m.role === 'assistant' ? 'assistant' as const : 'user' as const,
      content: typeof m.content === 'string' ? m.content : '',
      thinking: typeof m.thinking === 'string' ? m.thinking : undefined,
      stats: m.stats as ChatCompletionStats | undefined,
      toolCalls: Array.isArray(m.toolCalls) ? m.toolCalls as ToolCallEntry[] : undefined,
      model: normalizeSnapshot(m.model),
      videoJob: parseVideoJobRef(m.videoJob),
      isError: !m.completionWarning && (m.isError === true || (typeof m.content === 'string' && /^Error:/i.test(m.content))),
      completionWarning: typeof m.completionWarning === 'string' ? m.completionWarning : undefined,
      fromBrowserPrompt: m.fromBrowserPrompt === true || undefined,
    }));
  return {
    id,
    title: typeof obj.title === 'string' && obj.title.trim() ? obj.title : deriveTitle(messages),
    model: normalizeSnapshot(obj.model),
    messages,
    updatedAt: typeof obj.updatedAt === 'number' ? obj.updatedAt : Date.now(),
    schemaVersion: STORAGE_VERSION,
    branchedFrom: typeof obj.branchedFrom === 'string' && obj.branchedFrom ? obj.branchedFrom : undefined,
  };
}

function tryReadStoredConversations(): unknown[] | null {
  try {
    const raw = localStorage.getItem(scopedKey(STORAGE_KEY));
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    if (Array.isArray(parsed)) return parsed;
    if (Array.isArray(parsed?.conversations)) return parsed.conversations;
  } catch { /* ignore */ }
  return null;
}

function readStoredConversations(): unknown[] {
  return tryReadStoredConversations() ?? [];
}

function writeStoredConversations(list: unknown[]): boolean {
  try {
    localStorage.setItem(scopedKey(STORAGE_KEY), JSON.stringify({ version: STORAGE_VERSION, conversations: list }));
    return true;
  } catch {
    return false;
  }
}

function loadConversations(): Conversation[] {
  const stored = readStoredConversations();
  const ids = storedConversationIds(stored);
  return stored.map((entry, index) => normalizeConversation(entry, ids[index])).filter((c): c is Conversation => !!c);
}

function removeSavedConversations(deletedIds: ReadonlySet<string>): boolean {
  const stored = tryReadStoredConversations();
  if (stored === null) return false;
  const kept = removeDeletedConversations(stored, deletedIds);
  return kept.length === stored.length || writeStoredConversations(kept);
}

function saveConversations(convos: Conversation[]): boolean {
  // Strip transient/generated media before persisting. Image prompts are redacted
  // so private context around an image does not leak into localStorage.
  const stripped = convos.map(c => ({
    ...c,
    schemaVersion: STORAGE_VERSION,
    messages: c.messages.map(m => ({
      ...m,
      content: m.images?.length ? '[image prompt not persisted]' : m.content,
      images: undefined,
      imageIds: undefined,
      imageMessageId: undefined,
      generatedImages: undefined,
      generatedImageNames: undefined,
      audioUrl: undefined,
      audioName: undefined,
      model3dUrl: undefined,
      model3dName: undefined,
      videoUrl: undefined,
      videoName: undefined,
      toolCalls: prepareToolCallsForStorage(m.toolCalls),
    })),
  }));
  return writeStoredConversations(stripped);
}

function loadActiveId(): string | null {
  try { return localStorage.getItem(scopedKey(ACTIVE_KEY)); } catch { return null; }
}

function saveActiveId(id: string | null) {
  try {
    if (id) {
      localStorage.setItem(scopedKey(ACTIVE_KEY), id);
    } else {
      localStorage.removeItem(scopedKey(ACTIVE_KEY));
    }
  } catch { /* ignore */ }
}

/**
 * Chat only needs to know whether a model is blocked by a non-terminal
 * download. Progress/speed updates arrive every second and must not rerender
 * completed message markup while a user is selecting text to copy.
 */
function isDownloadTerminal(download: Pick<DownloadListItem, 'status' | 'running'>): boolean {
  return download.running !== true && (
    download.status === 'completed'
    || download.status === 'error'
    || download.status === 'cancelled'
  );
}

function downloadsForModel(downloads: DownloadListItem[], modelName: string): DownloadListItem[] {
  const target = modelName.trim().toLowerCase();
  return downloads.filter(download => {
    if (download.downloadType !== 'model') return false;
    const name = download.modelName.trim().toLowerCase();
    const id = download.id.trim().toLowerCase();
    return name === target || id === `model:${target}` || id.endsWith(`:${target}`);
  });
}

function activeDownloadForModel(downloads: DownloadListItem[], modelName: string): DownloadListItem | undefined {
  return downloadsForModel(downloads, modelName).find(download => !isDownloadTerminal(download));
}

function chatBlockingDownloads(downloads: DownloadListItem[]): DownloadListItem[] {
  return downloads.filter(download => !isDownloadTerminal(download));
}

function chatBlockingDownloadsKey(downloads: DownloadListItem[]): string {
  return downloads
    .map(download => `${download.downloadType}:${download.id}:${download.modelName}`)
    .sort()
    .join('|');
}

function titleFromInput(text: string, hasImages: boolean, audioFiles: File[] = []): string {
  const clean = text.trim();
  if (clean) return clean.slice(0, 50) + (clean.length > 50 ? '…' : '');
  if (audioFiles.length > 0) return `Audio: ${audioFiles[0].name}`.slice(0, 50);
  if (hasImages) return 'Image conversation';
  return 'New conversation';
}

function mcpToolNamesForServers(servers: McpServerToolOption[], serverIds: string[]): string[] {
  const selected = new Set(serverIds);
  return servers
    .filter(server => selected.has(server.id))
    .flatMap(server => server.toolOptions.map(tool => tool.runtimeName).filter(isDefaultMcpTool));
}

function modelModeBadge(capability: ModelCapability, recipe?: string | null): string {
  return capabilityBadge(identityFor(capability, recipe));
}

const ModelModeIcons: React.FC<{
  capability: ModelCapability;
  recipe?: string | null;
  audioInput?: boolean;
  size?: number;
}> = ({ capability, recipe, audioInput = false, size = 14 }) => {
  const identity = identityFor(capability, recipe);
  if (identity !== capability) {
    return <CapabilityIcon capability={identity} size={size} aria-hidden="true" />;
  }
  const showAudio = audioInput && capability === 'chat';
  return (
    <span className="capability-icon-pair" aria-hidden="true">
      <CapabilityIcon capability={capability} size={size} />
      {showAudio && <CapabilityIcon capability="audio" size={Math.max(11, size - 1)} />}
    </span>
  );
};

function modelModeLabel(capability: ModelCapability, audioInput = false): string {
  return audioInput && capability === 'chat'
    ? 'Chat + Audio'
    : capabilityLabel(capability);
}

function modelModeDisplayLabel(capability: ModelCapability, audioInput = false, recipe?: string | null): string {
  const identity = identityFor(capability, recipe);
  return identity === capability ? modelModeLabel(capability, audioInput) : capabilityLabel(identity);
}

function loadedOverviewSizeLabel(info: ModelInfo | null): string | null {
  const sizeGb = Number(info?.size);
  if (!Number.isFinite(sizeGb) || sizeGb <= 0) return null;
  if (sizeGb >= 1) return `${sizeGb.toFixed(1)} GB`;
  if (sizeGb >= 0.01) return `${(sizeGb * 1000).toFixed(0)} MB`;
  return '< 1 MB';
}

function loadedOverviewDeviceLabel(model: LoadedModel): string | null {
  const device = String(model.device || '').trim();
  return device ? device.toUpperCase() : null;
}

function deriveTitle(messages: Message[]): string {
  const first = messages.find(m => m.role === 'user');
  if (!first) return 'New conversation';
  return titleFromInput(first.content, !!first.images?.length);
}

function branchTitle(title: string, t: Translate): string {
  return t('Branch: {title}', { title });
}

// A branch always ends on a successful assistant reply. Branching from a user
// message keeps only the history before it so the caller can offer that prompt
// for resending; a trailing user or error turn would otherwise be sent as
// consecutive user messages, which many chat templates reject.
function createConversationBranch(source: Conversation, messageIndex: number, t: Translate): Conversation | null {
  const message = source.messages[messageIndex];
  if (!message || message.isError) return null;
  // A resumable video job stays with the source: deleting a conversation cancels
  // the jobs it holds, so a shared job would be cancelled from under the other copy.
  const messages = source.messages
    .slice(0, message.role === 'user' ? messageIndex : messageIndex + 1)
    .map(m => (m.videoJob ? { ...m, videoJob: undefined } : m));
  while (messages.length > 0) {
    const last = messages[messages.length - 1];
    if (last.role === 'assistant' && isPersistableAssistantMessage(last)) break;
    messages.pop();
  }
  return {
    ...source,
    id: generateId(),
    // Stored titles keep the original text; message content may have been
    // redacted when image prompts were persisted.
    title: source.branchedFrom ? source.title : branchTitle(source.title || deriveTitle(source.messages), t),
    model: message.model || source.model,
    messages,
    updatedAt: Date.now(),
    branchedFrom: source.id,
  };
}

function isPersistableAssistantMessage(m: Message): boolean {
  return !m.isError && (Boolean(m.completionWarning) || !/^Error:/i.test(m.content));
}


function formatDurationMs(ms: number | null | undefined): string | null {
  if (!Number.isFinite(Number(ms)) || Number(ms) <= 0) return null;
  const value = Number(ms);
  if (value < 1000) return `${Math.round(value)}ms`;
  const seconds = value / 1000;
  if (seconds < 10) return `${seconds.toFixed(2)}s`;
  if (seconds < 60) return `${seconds.toFixed(1)}s`;
  const minutes = Math.floor(seconds / 60);
  const remainder = Math.round(seconds % 60);
  return `${minutes}m ${remainder}s`;
}

function reasoningSummary(stats: Pick<ChatCompletionStats, 'reasoningTokens' | 'reasoningElapsedMs'> | null | undefined): string {
  const parts: string[] = [];
  if (stats?.reasoningTokens) parts.push(`${stats.reasoningTokens} tokens`);
  const duration = formatDurationMs(stats?.reasoningElapsedMs);
  if (duration) parts.push(duration);
  return parts.length ? ` · ${parts.join(' · ')}` : '';
}

function timeAgo(ts: number): string {
  const diff = Date.now() - ts;
  if (diff < 60000) return 'just now';
  if (diff < 3600000) return `${Math.floor(diff / 60000)}m ago`;
  if (diff < 86400000) return `${Math.floor(diff / 3600000)}h ago`;
  return `${Math.floor(diff / 86400000)}d ago`;
}

interface ChatViewProps {
  isVisible: boolean;
  currentModel: string | null;
  dictationTarget: string | null;
  modelSelectionEpoch: number;
  composerFocusEpoch: number;
  loadedModels: LoadedModel[];
  serverModels: ModelInfo[];
  connectionStatus: ConnectionStatus;
  onModelSelect: (model: string, options?: { navigate?: boolean }) => void;
  onDictationStart: (model: string) => void;
  onDictationEnd: (failed?: boolean) => void;
  onOpenModelDetails: (model: string) => void;
  onRefresh: () => void | Promise<void>;
}

interface ModelPreparationState {
  modelName: string;
  phase: 'waiting' | 'downloading' | 'loading';
}

const MCP_ENABLED_KEY = 'mcp_enabled';
const MCP_SERVER_IDS_KEY = 'mcp_server_ids';
const MCP_TOOL_NAMES_KEY = 'mcp_tool_names';
const LEGACY_TOOLS_KEY = 'use_tools';
const DEFAULT_MCP_SERVER_IDS = [LEMONADE_MCP_SERVER_ID];
const MAX_IMAGE_DIM = 1024;
const MAX_IMAGES = 4;
const IMAGE_SIZE_OPTIONS = [256, 512, 768, 1024, 1536, 2048] as const;

type ImageMode = 'generate' | 'edit';

interface ImageGenerationSettings {
  steps: number;
  cfgScale: number;
  width: number;
  height: number;
  seed: number | '';
  upscaleModel: string;
}

const DEFAULT_IMAGE_SETTINGS: ImageGenerationSettings = {
  steps: 20,
  cfgScale: 7,
  width: 512,
  height: 512,
  seed: -1,
  upscaleModel: '',
};

interface AudioGenerationSettings {
  duration: number;
  steps: number;
  cfg: number;
  seed: number | '';
  lyrics: string;
  vocalLanguage: string;
  sigmaShift: number;
  negativePrompt: string;
}

const DEFAULT_AUDIO_GENERATION_SETTINGS: AudioGenerationSettings = {
  duration: 10,
  steps: 50,
  cfg: 4.5,
  seed: -1,
  lyrics: '',
  vocalLanguage: 'en',
  sigmaShift: 5,
  negativePrompt: '',
};

interface VideoSettings {
  frames: number;
  width: number;
  height: number;
  steps: number;
  seed: number | '';
}

const DEFAULT_VIDEO_SETTINGS: VideoSettings = {
  frames: 33,
  width: 832,
  height: 480,
  steps: 20,
  seed: -1,
};

const OPENMOSS_SFX_DEFAULTS = {
  steps: 100,
  cfg: 4,
  sigmaShift: 5,
};

const OPENMOSS_SFX_SEED_LIMIT = 0x100000000;

type OpenMossMode = 'plain' | 'describe' | 'clone';

interface OpenMossSettings {
  mode: OpenMossMode;
  voiceDescription: string;
}

const DEFAULT_OPENMOSS_SETTINGS: OpenMossSettings = {
  mode: 'plain',
  voiceDescription: '',
};

const OPENMOSS_SPEECH_PARAMS = [
  { key: 'audio_temperature', label: 'Audio temp', min: 0, max: 3, step: 0.05 },
  { key: 'audio_top_p', label: 'Audio top-p', min: 0, max: 1, step: 0.05 },
  { key: 'audio_top_k', label: 'Audio top-k', min: 0, max: 200, step: 1 },
  { key: 'audio_repetition_penalty', label: 'Repetition', min: 1, max: 2, step: 0.05 },
  { key: 'text_temperature', label: 'Text temp', min: 0, max: 3, step: 0.05 },
  { key: 'text_top_p', label: 'Text top-p', min: 0, max: 1, step: 0.05 },
  { key: 'text_top_k', label: 'Text top-k', min: 0, max: 200, step: 1 },
  { key: 'speed', label: 'Speed', min: 0.25, max: 4, step: 0.05 },
] as const;

type Model3DSourceMode = 'image' | 'text';

interface Model3DSettings {
  sourceMode: Model3DSourceMode;
  resolution: 512 | 1024 | 1536;
  octreeResolution: 96 | 192 | 384 | 768 | '';
  triangles: number | '';
  backgroundRemoval: 'birefnet' | 'threshold';
  seed: number | '';
  imageModel: string;
}

const DEFAULT_MODEL3D_SETTINGS: Model3DSettings = {
  sourceMode: 'image',
  resolution: 512,
  octreeResolution: '',
  triangles: '',
  backgroundRemoval: 'birefnet',
  seed: -1,
  imageModel: '',
};

const MODEL3D_REFERENCE_PROMPT =
  'single subject, centered, whole object in frame, three-quarter view from slightly above showing the top and two sides, plain white background, even soft studio lighting, high detail, 3D asset render';

function numberFromUnknown(value: unknown): number | null {
  if (typeof value === 'number' && Number.isFinite(value)) return value;
  if (typeof value === 'string' && value.trim()) {
    const parsed = Number(value);
    return Number.isFinite(parsed) ? parsed : null;
  }
  return null;
}

function intFromUnknown(value: unknown): number | null {
  const number = numberFromUnknown(value);
  return number === null ? null : Math.round(number);
}

function seedFromInput(value: string): number | '' {
  if (value === '') return '';
  const parsed = Number.parseInt(value, 10);
  return Number.isNaN(parsed) ? -1 : Math.max(-1, parsed);
}

function nestedRecord(source: Record<string, unknown> | undefined, key: string): Record<string, unknown> | undefined {
  const value = source?.[key];
  return value && typeof value === 'object' && !Array.isArray(value) ? value as Record<string, unknown> : undefined;
}

function numberAt(source: Record<string, unknown> | undefined, paths: string[][]): number | null {
  for (const path of paths) {
    let cursor: Record<string, unknown> | undefined = source;
    for (let i = 0; i < path.length - 1; i += 1) {
      cursor = nestedRecord(cursor, path[i]);
      if (!cursor) break;
    }
    if (!cursor) continue;
    const value = numberFromUnknown(cursor[path[path.length - 1]]);
    if (value !== null) return value;
  }
  return null;
}

function parseImageSize(value: unknown): Pick<ImageGenerationSettings, 'width' | 'height'> | null {
  if (typeof value !== 'string') return null;
  const match = /^(\d+)\s*x\s*(\d+)$/i.exec(value.trim());
  if (!match) return null;
  return { width: Number(match[1]), height: Number(match[2]) };
}

function nearestImageSize(value: number, fallback: number): number {
  if (!Number.isFinite(value)) return fallback;
  const exact = IMAGE_SIZE_OPTIONS.find(size => size === value);
  if (exact) return exact;
  return IMAGE_SIZE_OPTIONS.reduce((best, size) => (Math.abs(size - value) < Math.abs(best - value) ? size : best), fallback);
}

function partialImageSettingsFromSource(source?: Record<string, unknown> | null): Partial<ImageGenerationSettings> {
  if (!source) return {};
  const next: Partial<ImageGenerationSettings> = {};
  const steps = intFromUnknown(numberAt(source, [['steps'], ['sample_steps'], ['sample_params', 'sample_steps']]));
  if (steps !== null && steps > 0) next.steps = steps;
  const cfgScale = numberAt(source, [['cfg_scale'], ['txt_cfg'], ['guidance'], ['sample_params', 'guidance', 'txt_cfg']]);
  if (cfgScale !== null && cfgScale > 0) next.cfgScale = cfgScale;
  const parsedSize = parseImageSize(source.size);
  const width = parsedSize?.width ?? intFromUnknown(numberAt(source, [['width'], ['image_width']]));
  const height = parsedSize?.height ?? intFromUnknown(numberAt(source, [['height'], ['image_height']]));
  if (width !== null && width !== undefined && width > 0) next.width = nearestImageSize(width, DEFAULT_IMAGE_SETTINGS.width);
  if (height !== null && height !== undefined && height > 0) next.height = nearestImageSize(height, DEFAULT_IMAGE_SETTINGS.height);
  const seed = intFromUnknown(source.seed);
  if (seed !== null) next.seed = Math.max(seed, -1);
  return next;
}

function imageDefaultsForModel(loadedModel: LoadedModel | null, modelInfo: ModelInfo | null, directRecipeOptions?: Record<string, unknown> | null): ImageGenerationSettings {
  const modelRecipeOptions = partialImageSettingsFromSource(modelInfo?.recipe_options as Record<string, unknown> | undefined);
  const loadedRecipeOptions = partialImageSettingsFromSource(loadedModel?.recipe_options);
  const directDefaults = partialImageSettingsFromSource(directRecipeOptions);
  return {
    ...DEFAULT_IMAGE_SETTINGS,
    ...modelRecipeOptions,
    ...loadedRecipeOptions,
    ...directDefaults,
  };
}

function modelSupportsImageEdit(modelName: string | null, modelInfo: ModelInfo | null, loadedModel: LoadedModel | null): boolean {
  const labels = (modelInfo?.labels || []).map(label => label.toLowerCase().trim());
  if (labels.some(label => ['edit', 'image-edit', 'image-editing', 'image-to-image', 'img2img'].includes(label))) return true;

  const haystack = [
    modelName,
    modelInfo?.id,
    modelInfo?.name,
    modelInfo?.display_name,
    String((modelInfo as any)?.model_name || ''),
    loadedModel?.checkpoint,
  ].filter(Boolean).join(' ').toLowerCase();

  return haystack.includes('flux-2-klein')
    || haystack.includes('flux_2_klein')
    || haystack.includes('flux.2.klein')
    || haystack.includes('flux2-klein')
    || haystack.includes('qwen-edit')
    || haystack.includes('image-edit');
}

function modelSupportsRealtimeAudio(modelName: string | null, modelInfo: ModelInfo | null, loadedModel: LoadedModel | null): boolean {
  const labels = (modelInfo?.labels || []).map(label => label.toLowerCase().trim());
  if (labels.some(label => ['realtime-transcription', 'realtime', 'audio-input', 'audio-chat', 'chat-transcription'].includes(label))) return true;

  const recipe = String((modelInfo as any)?.recipe || loadedModel?.recipe || '').toLowerCase();
  if (recipe.includes('moonshine') || recipe.includes('whispercpp')) return true;

  const haystack = [
    modelName,
    modelInfo?.id,
    modelInfo?.name,
    modelInfo?.display_name,
    String((modelInfo as any)?.model_name || ''),
    loadedModel?.model_name,
    loadedModel?.checkpoint,
  ].filter(Boolean).join(' ').toLowerCase();
  return haystack.includes('moonshine') || haystack.includes('whisper') || haystack.includes('realtime') || haystack.includes('audio-chat');
}

function canUseMicrophone(): boolean {
  return typeof window !== 'undefined'
    && window.isSecureContext
    && typeof navigator !== 'undefined'
    && !!navigator.mediaDevices?.getUserMedia;
}

function collectToolArtifacts(toolCalls?: ToolCallEntry[]): ToolArtifact[] {
  return (toolCalls || []).flatMap(call => call.artifacts || []);
}

function summarizeToolOnlyResponse(toolCalls?: ToolCallEntry[]): string {
  const finished = (toolCalls || []).filter(call => call.status === 'done' || call.status === 'error');
  if (finished.length === 0) return '';
  const lines = finished.slice(0, 6).map(call => {
    const label = TOOL_LABELS[call.name] || call.name;
    const result = (call.result || '').trim();
    return result ? `**${label}**\n${result}` : `**${label}** ${call.status === 'error' ? 'failed.' : 'completed.'}`;
  });
  const suffix = finished.length > lines.length ? `\n\n…and ${finished.length - lines.length} more tool call(s).` : '';
  return `${lines.join('\n\n')}${suffix}`;
}

function collectConversationImages(messages: Message[]): string[] {
  const images: string[] = [];
  for (const message of messages) {
    if (message.images?.length) images.push(...message.images);
    if (message.generatedImages?.length) images.push(...message.generatedImages);
  }
  return images;
}

async function blobToDataUrl(file: Blob): Promise<string> {
  return await new Promise<string>((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(String(reader.result || ''));
    reader.onerror = reject;
    reader.readAsDataURL(file);
  });
}

/** Resize and compress a chat/image-edit attachment to a base64 data URL. */
async function imageToBase64(file: File | Blob): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => {
      const img = new Image();
      img.onload = () => {
        // Downscale if needed
        let { width, height } = img;
        if (width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) {
          const scale = MAX_IMAGE_DIM / Math.max(width, height);
          width = Math.round(width * scale);
          height = Math.round(height * scale);
        }
        const canvas = document.createElement('canvas');
        canvas.width = width;
        canvas.height = height;
        const ctx = canvas.getContext('2d')!;
        ctx.drawImage(img, 0, 0, width, height);
        resolve(canvas.toDataURL('image/jpeg', 0.85));
      };
      img.onerror = reject;
      img.src = reader.result as string;
    };
    reader.onerror = reject;
    reader.readAsDataURL(file);
  });
}

async function audioToInputAudio(file: File): Promise<{ type: 'input_audio'; input_audio: { data: string; format: string } }> {
  const dataUrl = await new Promise<string>((resolve, reject) => {
    const reader = new FileReader();
    reader.onload = () => resolve(String(reader.result || ''));
    reader.onerror = reject;
    reader.readAsDataURL(file);
  });
  const comma = dataUrl.indexOf(',');
  const payload = comma >= 0 ? dataUrl.slice(comma + 1) : dataUrl;
  const lowerName = file.name.toLowerCase();
  const mime = file.type.toLowerCase();
  const format = mime.includes('mpeg') || lowerName.endsWith('.mp3') ? 'mp3'
    : mime.includes('wav') || lowerName.endsWith('.wav') ? 'wav'
      : mime.includes('webm') || lowerName.endsWith('.webm') ? 'webm'
        : mime.includes('ogg') || lowerName.endsWith('.ogg') ? 'ogg'
          : 'wav';
  return { type: 'input_audio', input_audio: { data: payload, format } };
}

async function wavVoiceSampleToBase64(file: File): Promise<string> {
  const maxBytes = 10 * 1024 * 1024;
  if (file.size > maxBytes) {
    throw new Error(`'${file.name}' is too large (max 10 MB). A few seconds of clean speech is enough.`);
  }
  const bytes = new Uint8Array(await file.arrayBuffer());
  const hasMagic = (offset: number, text: string) =>
    bytes.length >= offset + text.length
    && [...text].every((character, index) => bytes[offset + index] === character.charCodeAt(0));
  if (!hasMagic(0, 'RIFF') || !hasMagic(8, 'WAVE')) {
    throw new Error(`'${file.name}' is not a WAV file. Voice samples must use WAV audio.`);
  }
  let binary = '';
  const chunkSize = 0x8000;
  for (let offset = 0; offset < bytes.length; offset += chunkSize) {
    binary += String.fromCharCode(...bytes.subarray(offset, offset + chunkSize));
  }
  return btoa(binary);
}



function friendlyErrorMessage(error: unknown): string {
  if (error && typeof error === 'object') {
    const value = error as { userMessage?: unknown; message?: unknown };
    if (typeof value.userMessage === 'string' && value.userMessage) return value.userMessage;
    if (typeof value.message === 'string' && value.message) return value.message;
  }
  return String(error || 'Unknown error');
}

function friendlyChatError(message: string): string {
  const cleaned = message.replace(/^Error:\s*/i, '').trim();
  if (!cleaned) return "I couldn't complete that request. Please check the server logs for details.";
  return `I couldn't complete that request.\n\n${cleaned}`;
}

function friendlyRouterChatError(message: string): string {
  const base = friendlyChatError(message);
  const lower = message.toLowerCase();
  const selected = /\(Router selected (.+)\.\)\s*$/i.exec(message)?.[1]?.trim();
  const hint = selected
    ? `The Router policy resolved successfully and selected ${selected}. The failure is in that candidate/helper path rather than in the Router policy itself.`
    : /collection\.router|route[_ -]?policy|unresolv|no backend|unroutable/.test(lower)
      ? 'The server did not resolve the Router policy. Check that every candidate/classifier/helper is registered and supported on this hardware; the Router itself has no backend process to load.'
      : 'The Router itself has no backend process to load. Check the server error above for the selected candidate/classifier/helper, and verify every referenced component is registered and available.';
  return `${base}\n\nRouter diagnostic: ${hint}`;
}

const ChatView: React.FC<ChatViewProps> = ({
  isVisible,
  currentModel: selectedModel,
  dictationTarget,
  modelSelectionEpoch,
  composerFocusEpoch,
  loadedModels,
  serverModels,
  connectionStatus,
  onModelSelect,
  onDictationStart,
  onDictationEnd,
  onOpenModelDetails,
  onRefresh,
}) => {
  const { t } = useI18n();
  const [showLoadedOverview, setShowLoadedOverview] = useState(
    () => modelSelectionEpoch === 0,
  );

  useEffect(() => {
    if (modelSelectionEpoch > 0) setShowLoadedOverview(false);
  }, [modelSelectionEpoch]);

  const [fallbackModelOverride, setFallbackModelOverride] = useState<string | null>(null);
  const [preferredDefaultModelName, setPreferredDefaultModelName] = useState(() => loadPreferredDefaultModelName());
  const [lastReadyModelName, setLastReadyModelName] = useState<string | null>(() => loadLastReadyModelName());
  const [modelPreparations, setModelPreparations] = useState<Record<string, ModelPreparationState>>({});
  const [persistHistory, setPersistHistory] = useState(() => loadPersistencePreference());
  const [historyNoticeDismissed, setHistoryNoticeDismissed] = useState(false);
  const [historyWriteFailed, setHistoryWriteFailed] = useState(false);
  const [historyPreferenceWriteFailed, setHistoryPreferenceWriteFailed] = useState(false);
  // Large persisted conversations are not required to draw the first usable
  // frame.  Hydrate them after paint instead of JSON-parsing the full history
  // synchronously inside the initial React render.
  const [historyHydrated, setHistoryHydrated] = useState(false);
  const savedVersionsRef = useRef<Map<string, string>>(new Map());
  const previousConversationIdsRef = useRef<Set<string> | null>(null);
  const pendingDeletionsRef = useRef<Set<string>>(new Set());
  const [conversations, setConversations] = useState<Conversation[]>([]);
  const [activeId, setActiveId] = useState<string | null>(null);
  const activeIdRef = useRef(activeId);
  activeIdRef.current = activeId;
  const modelSelectionEpochRef = useRef(modelSelectionEpoch);
  modelSelectionEpochRef.current = modelSelectionEpoch;
  const [incomingPrompt] = useState(readBrowserPromptDraft);
  const [inputValue, setInputValue] = useState(incomingPrompt);
  const [imageMode, setImageMode] = useState<ImageMode>('generate');
  const [imageSettings, setImageSettings] = useState<ImageGenerationSettings>(DEFAULT_IMAGE_SETTINGS);
  const [audioGenerationSettings, setAudioGenerationSettings] = useState<AudioGenerationSettings>(DEFAULT_AUDIO_GENERATION_SETTINGS);
  const [videoSettings, setVideoSettings] = useState<VideoSettings>(DEFAULT_VIDEO_SETTINGS);
  const videoSettingsEditedRef = useRef<{ model: string | null; fields: Set<keyof VideoSettings> }>({
    model: null,
    fields: new Set(),
  });
  const editVideoSetting = useCallback((patch: Partial<VideoSettings>) => {
    for (const key of Object.keys(patch) as Array<keyof VideoSettings>) videoSettingsEditedRef.current.fields.add(key);
    setVideoSettings(prev => ({ ...prev, ...patch }));
  }, []);
  const [videoJobStatus, setVideoJobStatus] = useState<Record<string, string>>({});
  const videoAbortRef = useRef<Map<string, AbortController>>(new Map());
  const [openMossSettings, setOpenMossSettings] = useState<OpenMossSettings>(DEFAULT_OPENMOSS_SETTINGS);
  const [openMossSpeechParams, setOpenMossSpeechParams] = useState<Record<string, number>>({});
  const [model3dSettings, setModel3dSettings] = useState<Model3DSettings>(DEFAULT_MODEL3D_SETTINGS);
  const imageSettingsModelRef = useRef<string | null>(null);
  const imageSettingsTouchedRef = useRef(false);
  const imageSettingsCommittedRef = useRef(false);
  const audioGenerationSettingsModelRef = useRef<string | null>(null);
  const audioGenerationEditedRef = useRef<Set<string>>(new Set());
  const openMossSettingsModelRef = useRef<string | null>(null);
  const openMossDescriptionEditedRef = useRef(false);
  const [pendingImages, setPendingImages] = useState<Array<{ preview: string; original: File }>>([]);
  const [draftFromBrowserPrompt, setDraftFromBrowserPrompt] = useState(false);
  const [branchDraft, setBranchDraft] = useState<{
    conversationId: string;
    model?: string;
    files: File[];
    imageEdit: boolean;
  } | null>(null);
  const branchRestoreTokenRef = useRef<object | null>(null);
  const [imageAttachmentError, setImageAttachmentError] = useState('');
  const [imageRegistry] = useState(() => new ConversationImageRegistry());
  const imageSizeTouchedRef = useRef(false);
  const [pendingAudioFiles, setPendingAudioFiles] = useState<File[]>([]);
  const [isLiveRecording, setIsLiveRecording] = useState(false);
  const [micPreparation, setMicPreparation] = useState<string | null>(null);
  const [isLiveConnected, setIsLiveConnected] = useState(false);
  const [isSpeaking, setIsSpeaking] = useState(false);
  const [liveTranscript, setLiveTranscript] = useState('');
  const [liveError, setLiveError] = useState<string | null>(null);
  const [audioLevel, setAudioLevel] = useState(0);
  const [capabilityBusyConvoIds, setCapabilityBusyConvoIds] = useState<Set<string>>(() => new Set());
  const [ttsPlaybackSettings, setTtsPlaybackSettings] = useState(() => loadTtsPlaybackSettings());
  const [globalModelSettings, setGlobalModelSettings] = useState(() => loadGlobalModelSettings());
  const [railExpanded, setRailExpanded] = useState(true);
  const autoCollapsedRailForLogsRef = useRef(false);
  const [mobileSheetOpen, setMobileSheetOpen] = useState(false);
  const sheetHandleRef = useRef<HTMLDivElement>(null);
  const sheetTriggerRef = useRef<HTMLButtonElement>(null);
  const bottomSheetRef = useRef<HTMLDivElement>(null);
  const [useMcp, setUseMcp] = useState(() => {
    try {
      const explicit = localStorage.getItem(scopedKey(MCP_ENABLED_KEY));
      if (explicit !== null) return explicit === 'true';
      const legacy = localStorage.getItem(scopedKey(LEGACY_TOOLS_KEY));
      if (legacy !== null) return legacy === 'true';
      return true;
    } catch { return true; }
  });
  const [selectedMcpServerIds, setSelectedMcpServerIds] = useState<string[]>(() => loadScopedStringArray(MCP_SERVER_IDS_KEY) || DEFAULT_MCP_SERVER_IDS);
  const [selectedMcpToolNames, setSelectedMcpToolNames] = useState<string[] | null>(() => loadScopedStringArray(MCP_TOOL_NAMES_KEY));
  const mcpConfigurationVersionRef = useRef(0);
  const [webSearchToggleBusy, setWebSearchToggleBusy] = useState(false);
  const [webSearchToggleError, setWebSearchToggleError] = useState('');
  const [mcpPickerOpen, setMcpPickerOpen] = useState(false);
  const [mcpPickerTab, setMcpPickerTab] = useState<'lemonade' | 'external'>('lemonade');
  const [addMenuOpen, setAddMenuOpen] = useState(false);
  const [thinkingPreferences, setThinkingPreferences] = useState(() => new Map<string, ChatThinkingMode>());
  const [thinkingMenuOpen, setThinkingMenuOpen] = useState(false);
  const thinkingMenuDescriptionId = React.useId();
  const [mcpOptions, setMcpOptions] = useState<McpServerToolOption[]>([]);
  const [mcpPickerLoading, setMcpPickerLoading] = useState(false);
  const [mcpPickerError, setMcpPickerError] = useState('');
  const [showInlineLogs, setShowInlineLogs] = useState(false);
  const [chatLogsWidth, setChatLogsWidth] = useState(() => loadChatLogsWidth());
  const [chatContainerWidth, setChatContainerWidth] = useState(() => initialChatLayoutWidth());
  const [modelPickerOpen, setModelPickerOpen] = useState(false);
  const [modelPickerQuery, setModelPickerQuery] = useState('');
  const modelPickerListRef = useRef<HTMLUListElement>(null);
  const [modelPickerLoading, setModelPickerLoading] = useState<string | null>(null);
  const [modelPickerError, setModelPickerError] = useState<string | null>(null);
  const [modelPickerUnloading, setModelPickerUnloading] = useState<string | null>(null);
  const nexusNetwork = useNexusNetwork(false);
  const chatHostId = nexusNetwork.selectedServerId || NEXUS_LOCAL_HOST;
  const chatHosts = useMemo(() => nexusLemonadeServers(nexusNetwork.status), [nexusNetwork.status]);
  const unavailableHosts = useMemo(() => new Map(chatHosts.flatMap(device => {
    const reason = nexusServerUnavailable(nexusNetwork.status, device);
    return reason ? [[device.node_id, reason] as const] : [];
  })), [chatHosts, nexusNetwork.status]);
  const [modelPickerExpandedHosts, setModelPickerExpandedHosts] = useState<string[]>([]);
  const [modelPickerHostModels, setModelPickerHostModels] = useState<Record<string, HostModelList>>({});
  const modelPickerHostsRequested = useRef(new Set<string>());
  const modelPickerHostTimers = useRef(new Map<string, ReturnType<typeof setTimeout>>());
  const [modelPickerSwitching, setModelPickerSwitching] = useState<string | null>(null);
  const [downloadItems, setDownloadItems] = useState<DownloadListItem[]>([]);
  const downloadAvailabilityKeyRef = useRef(chatBlockingDownloadsKey(downloadItems));
  const [unloadAnnouncement, setUnloadAnnouncement] = useState('');
  const [effectiveSettingsOpen, setEffectiveSettingsOpen] = useState(false);
  const [serverDefaultCtxSize, setServerDefaultCtxSize] = useState(DEFAULT_CONTEXT_SIZE);
  const [currentModelRecipeOptions, setCurrentModelRecipeOptions] = useState<Record<string, unknown> | null>(null);
  const chatRootRef = useRef<HTMLDivElement>(null);
  const threadRef = useRef<HTMLDivElement>(null);
  const threadFollowBottomRef = useRef(true);
  const inputRef = useRef<HTMLTextAreaElement>(null);
  const fileInputRef = useRef<HTMLInputElement>(null);
  const modelPickerRef = useRef<HTMLDivElement>(null);
  const addMenuRef = useRef<HTMLDivElement>(null);
  const thinkingMenuRef = useRef<HTMLDivElement>(null);
  const thinkingTriggerRef = useRef<HTMLButtonElement>(null);
  const mcpReturnFocusEntryRef = useRef<'tools'>('tools');
  const mcpBackButtonRef = useRef<HTMLButtonElement | null>(null);
  const thinkingContentRef = useRef<HTMLDivElement>(null);
  const thinkingSticky = useRef(true);
  const scrollRafRef = useRef<number>(0);
  const [liveText, setLiveText] = useState('');
  const [streamStatus, setStreamStatus] = useState('');
  const liveBufferRef = useRef('');
  const liveTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const wasStreamingRef = useRef(false);
  const streamModelsRef = useRef<Record<string, ModelSnapshot | null>>({});
  const realtimeRef = useRef<RealtimeTranscriptionHandle | null>(null);
  // Dictation uses an independent ASR model; the selected chat model stays the target for Send.
  const micSessionRef = useRef<'dictation' | 'transcription' | null>(null);
  const micSessionIdRef = useRef(0);
  const lastDictationTextRef = useRef('');
  const finishDictationRef = useRef<(() => void) | null>(null);
  const isLiveRecordingRef = useRef(false);
  const liveTranscriptRef = useRef('');
  const liveFinalizeTimerRef = useRef<number | null>(null);
  const audioLevelRef = useRef(0);
  const autoSpeechRef = useRef<{ audio: HTMLAudioElement; url: string } | null>(null);
  const incomingPromptHandledRef = useRef(false);
  const [, setIncomingPromptDismissals] = useState(0);
  // The imported prompt belongs to the new chat it opened. Once the user moves
  // on, it must not be sent later or attach its tool restriction to their input.
  const dismissIncomingPrompt = useCallback((): boolean => {
    if (!incomingPrompt || incomingPromptHandledRef.current) return false;
    incomingPromptHandledRef.current = true;
    saveBrowserPromptDraft('');
    setIncomingPromptDismissals(count => count + 1);
    return true;
  }, [incomingPrompt]);
  const handleSendRef = useRef<(overrideText?: string, fromBrowserPrompt?: boolean) => Promise<void>>(async () => {});

  const generatedMediaUrlsRef = useRef<Set<string>>(new Set());
  const trackGeneratedMediaUrl = useCallback((url: string): string => {
    if (url.startsWith('blob:')) generatedMediaUrlsRef.current.add(url);
    return url;
  }, []);
  const imagePreviewUrlsRef = useRef<Set<string>>(new Set());
  const createImageEditPreview = useCallback((blob: Blob): string => {
    const url = trackGeneratedMediaUrl(URL.createObjectURL(blob));
    imagePreviewUrlsRef.current.add(url);
    return url;
  }, [trackGeneratedMediaUrl]);

  useEffect(() => {
    const active = new Set([
      ...pendingImages.map(image => image.preview),
      ...conversations.flatMap(conversation => conversation.messages.flatMap(message => message.images || [])),
    ]);
    for (const url of imagePreviewUrlsRef.current) {
      if (active.has(url)) continue;
      URL.revokeObjectURL(url);
      imagePreviewUrlsRef.current.delete(url);
      generatedMediaUrlsRef.current.delete(url);
    }
  }, [conversations, pendingImages]);

  useEffect(() => () => {
    generatedMediaUrlsRef.current.forEach(url => URL.revokeObjectURL(url));
    generatedMediaUrlsRef.current.clear();
    imageRegistry.clear();
  }, []);

  useEffect(() => {
    if (historyHydrated) return;
    const cancelSchedule = scheduleIdleWork(() => {
      const storedConversations = loadConversations();
      const storedActiveId = loadActiveId();
      savedVersionsRef.current = new Map(storedConversations.map(c => [c.id, conversationVersion(c)]));
      setConversations(current => {
        if (current.length === 0) return storedConversations;
        const existing = new Set(current.map(conversation => conversation.id));
        return [...current, ...storedConversations.filter(conversation => !existing.has(conversation.id))];
      });
      setActiveId(current => current || (incomingPrompt && !incomingPromptHandledRef.current ? null : storedActiveId));
      setHistoryHydrated(true);
    }, 500);
    return cancelSchedule;
  }, [historyHydrated]);

  useEffect(() => {
    let cancelled = false;
    if (connectionStatus !== 'connected') {
      setServerDefaultCtxSize(DEFAULT_CONTEXT_SIZE);
      return () => { cancelled = true; };
    }
    void getApiClient()
      .then(api => api.getDefaultContextSize())
      .then(value => {
        if (!cancelled) setServerDefaultCtxSize(typeof value === 'number' ? value : DEFAULT_CONTEXT_SIZE);
      })
      .catch(() => {
        if (!cancelled) setServerDefaultCtxSize(DEFAULT_CONTEXT_SIZE);
      });
    return () => { cancelled = true; };
  }, [connectionStatus]);

  useEffect(() => {
    const root = chatRootRef.current;
    if (!root) return;

    const updateWidth = () => {
      const nextWidth = Math.max(0, Math.round(root.getBoundingClientRect().width));
      if (nextWidth > 0) setChatContainerWidth(current => current === nextWidth ? current : nextWidth);
    };

    updateWidth();
    if (typeof ResizeObserver === 'undefined') {
      window.addEventListener('resize', updateWidth);
      return () => window.removeEventListener('resize', updateWidth);
    }

    const observer = new ResizeObserver(updateWidth);
    observer.observe(root);
    return () => observer.disconnect();
  }, []);

  // chatLogsWidth is the user's preferred split size. effectiveChatLogsWidth
  // may be smaller while History is expanded or the window is narrow, but that
  // temporary constraint is deliberately not written back to localStorage.
  const effectiveChatLogsWidth = clampChatLogsWidth(chatLogsWidth, chatContainerWidth, railExpanded);
  const chatLayoutStyle = useMemo(() => ({
    '--chat-logs-width': `${effectiveChatLogsWidth}px`,
    '--chat-logs-resizer-width': `${CHAT_LOGS_RESIZER_WIDTH}px`,
  } as React.CSSProperties), [effectiveChatLogsWidth]);

  const handleChatLogsResizeStart = useCallback((event: React.PointerEvent<HTMLDivElement>) => {
    if (window.innerWidth <= CHAT_MOBILE_BREAKPOINT) return;
    event.preventDefault();

    const startX = event.clientX;
    const startWidth = clampChatLogsWidth(chatLogsWidth, chatContainerWidth, railExpanded);
    let latestWidth = startWidth;
    const handle = event.currentTarget;
    try { handle.setPointerCapture(event.pointerId); } catch { /* ignore */ }

    const handlePointerMove = (moveEvent: PointerEvent) => {
      // Logs sit to the left of chat, so moving their right separator to the
      // right grows the logs pane and moving it left shrinks the pane.
      latestWidth = clampChatLogsWidth(
        startWidth + (moveEvent.clientX - startX),
        chatContainerWidth,
        railExpanded,
      );
      setChatLogsWidth(latestWidth);
    };

    const stopResize = () => {
      window.removeEventListener('pointermove', handlePointerMove);
      window.removeEventListener('pointerup', stopResize);
      window.removeEventListener('pointercancel', stopResize);
      document.body.classList.remove('is-resizing-chat-logs');
      persistChatLogsWidth(latestWidth);
      try { handle.releasePointerCapture(event.pointerId); } catch { /* ignore */ }
    };

    document.body.classList.add('is-resizing-chat-logs');
    window.addEventListener('pointermove', handlePointerMove);
    window.addEventListener('pointerup', stopResize, { once: true });
    window.addEventListener('pointercancel', stopResize, { once: true });
  }, [chatContainerWidth, chatLogsWidth, railExpanded]);

  const handleChatLogsResizeKeyDown = useCallback((event: React.KeyboardEvent<HTMLDivElement>) => {
    const step = event.shiftKey ? 48 : 20;
    const currentWidth = clampChatLogsWidth(chatLogsWidth, chatContainerWidth, railExpanded);
    let nextWidth: number | null = null;
    if (event.key === 'ArrowLeft') {
      event.preventDefault();
      nextWidth = clampChatLogsWidth(currentWidth - step, chatContainerWidth, railExpanded);
    } else if (event.key === 'ArrowRight') {
      event.preventDefault();
      nextWidth = clampChatLogsWidth(currentWidth + step, chatContainerWidth, railExpanded);
    } else if (event.key === 'Home') {
      event.preventDefault();
      nextWidth = CHAT_LOGS_MIN_WIDTH;
    } else if (event.key === 'End') {
      event.preventDefault();
      nextWidth = maxChatLogsWidthForLayout(chatContainerWidth, railExpanded);
    }

    if (nextWidth !== null) {
      setChatLogsWidth(nextWidth);
      persistChatLogsWidth(nextWidth);
    }
  }, [chatContainerWidth, chatLogsWidth, railExpanded]);

  const customModelInfos = useMemo(
    () => serverModels.filter(model => (model as any).custom === true),
    [serverModels],
  );
  const knownModelInfos = useMemo(
    () => {
      const seen = new Set<string>();
      const infos: ModelInfo[] = [];
      const defaultInfos = LEMONADE_DEFAULT_CHAT_MODELS.map(lemonadeDefaultModelInfo);
      [...customModelInfos, ...serverModels, ...defaultInfos].forEach(info => {
        const rawName = String((info as any).model_name || info.name || info.id || '').trim();
        const name = rawName.toLowerCase();
        if (!name || seen.has(name)) return;
        const configuredDefault = lemonadeDefaultModel(rawName);
        const syntheticDefaultInfo = configuredDefault ? lemonadeDefaultModelInfo(configuredDefault) : null;
        const normalizedInfo = syntheticDefaultInfo ? {
          ...syntheticDefaultInfo,
          ...info,
          labels: Array.from(new Set([
            ...(syntheticDefaultInfo.labels || []),
            ...(info.labels || []),
          ])),
        } : info;
        seen.add(name);
        infos.push(normalizedInfo);
      });
      return infos;
    },
    [customModelInfos, loadedModels, serverModels],
  );
  const lastReadyModelInfo = useMemo(
    () => resolveLastReadyChatModel(knownModelInfos, lastReadyModelName),
    [knownModelInfos, lastReadyModelName],
  );
  // A selected/loaded model always wins. With no active runtime, reuse the last
  // locally-ready chat model before falling back to the user's Lemonade default.
  const currentModel = fallbackModelOverride
    || selectedModel
    || modelInfoName(lastReadyModelInfo)
    || preferredDefaultModelName;
  useEffect(() => {
    setModel3dSettings(prev => ({ ...prev, octreeResolution: '', triangles: '' }));
  }, [currentModel]);
  const currentLoadedModel = useMemo(
    () => loadedModels.find(m => m.model_name.toLowerCase() === currentModel.toLowerCase()) || null,
    [loadedModels, currentModel],
  );
  const currentCustomModelInfo = useMemo(
    () => findModelInfoByName(customModelInfos, currentModel) || null,
    [customModelInfos, currentModel],
  );
  const currentKnownModelInfo = useMemo(
    () => findModelInfoByName(knownModelInfos, currentModel) || null,
    [knownModelInfos, currentModel],
  );
  // An Omni collection advertises its primary chat component's native levels.
  const thinkingModelName = isCollectionModel(currentKnownModelInfo)
    ? getPrimaryChatComponent(currentKnownModelInfo, knownModelInfos) || currentModel
    : currentModel;
  const thinkingModes = chatThinkingModesForModel(thinkingModelName, loadedModels);
  const hasNativeThinkingEfforts = thinkingModes.includes('default');
  const thinkingPreferenceKey = scopedKey(CHAT_THINKING_MODE_KEY + ':' + currentModel);
  const thinkingPreference = thinkingPreferences.get(thinkingPreferenceKey) ?? loadChatThinkingMode(currentModel);
  const thinkingMode = resolveChatThinkingMode(thinkingPreference, thinkingModes);
  const currentModelSnapshot = useMemo(() => {
    const loadedSnapshot = snapshotFromLoaded(currentLoadedModel);
    if (currentCustomModelInfo) {
      const customCapability = capabilityFromModelInfo(currentCustomModelInfo);
      const customSnapshot = {
        name: currentModel || currentCustomModelInfo.name || currentCustomModelInfo.id,
        type: String((currentCustomModelInfo as any).type || customCapability || 'unknown'),
        capability: customCapability,
        recipe: String((currentCustomModelInfo as any).recipe || ''),
        checkpoint: String((currentCustomModelInfo as any).checkpoint || ''),
        device: currentLoadedModel?.device,
      };
      if (!loadedSnapshot || loadedSnapshot.capability === 'unknown' || loadedSnapshot.capability === 'chat') return customSnapshot;
      return { ...loadedSnapshot, recipe: loadedSnapshot.recipe || customSnapshot.recipe, checkpoint: loadedSnapshot.checkpoint || customSnapshot.checkpoint };
    }
    const knownSnapshot = snapshotFromModelInfo(currentKnownModelInfo);
    if (knownSnapshot && (!loadedSnapshot || loadedSnapshot.capability === 'unknown' || (loadedSnapshot.capability === 'chat' && knownSnapshot.capability !== 'chat'))) {
      return { ...knownSnapshot, device: currentLoadedModel?.device };
    }
    return loadedSnapshot || snapshotFromName(currentModel, loadedModels);
  }, [currentLoadedModel, currentCustomModelInfo, currentKnownModelInfo, currentModel, loadedModels]);
  const currentCapability = currentModelSnapshot?.capability || 'unknown';
  const currentEffectiveSettingsModelInfo = currentKnownModelInfo || currentCustomModelInfo;
  const canShowEffectiveSettings = !!currentModel
    && currentCapability !== 'image'
    && !isCollectionModel(currentEffectiveSettingsModelInfo);
  // A collection deploys as chat; its Omni surface comes from the recipe.
  const currentIsOmniCollection = snapshotIdentity(currentModelSnapshot) === 'omni';

  useEffect(() => {
    if (!currentLoadedModel || currentCapability !== 'chat') return;
    saveLastReadyModelName(currentLoadedModel.model_name);
    setLastReadyModelName(currentLoadedModel.model_name);
  }, [currentCapability, currentLoadedModel]);

  const currentRecipe = String(currentModelSnapshot?.recipe || currentKnownModelInfo?.recipe || '').toLowerCase();
  const isAceStepAudio = currentCapability === 'audio-generation'
    && (currentRecipe.includes('acestep') || currentRecipe.includes('ace-step') || (/ace[-_ ]?step/.test(String(currentModel || '').toLowerCase())));
  const currentLabels = (currentKnownModelInfo?.labels || []).map(label => String(label).toLowerCase());
  const isOpenMossSfx = currentCapability === 'audio-generation'
    && (currentRecipe.includes('openmoss') || /moss[-_ ]?soundeffect/i.test(String(currentModel || '')));
  const isOpenMossTts = currentCapability === 'tts'
    && (currentRecipe.includes('openmoss') || /moss[-_ ]?(tts|voicegen)/i.test(String(currentModel || '')));
  const currentIsVoiceDesign = currentLabels.includes('voice-design')
    || /voicegen/i.test(String(currentModel || ''));
  const openMossModes: OpenMossMode[] = currentIsVoiceDesign ? ['describe'] : ['plain', 'describe', 'clone'];
  const openMossMode: OpenMossMode = openMossModes.includes(openMossSettings.mode)
    ? openMossSettings.mode
    : openMossModes[0];
  const openMossDescribeUnavailable = isOpenMossTts
    && openMossMode === 'describe'
    && !openMossSettings.voiceDescription.trim();
  const openMossCloneUnavailable = isOpenMossTts
    && openMossMode === 'clone'
    && pendingAudioFiles.length === 0;
  const imageGenerationModels = useMemo(() => {
    const names = new Set<string>();
    loadedModels.forEach(model => {
      const info = findModelInfoByName(knownModelInfos, model.model_name);
      const capability = info ? capabilityFromModelInfo(info) : capabilityFromLoaded(model);
      if (capability === 'image' && !isOnDemandModelInfo(info)) names.add(model.model_name);
    });
    knownModelInfos.forEach(info => {
      if (isOnDemandModelInfo(info) || capabilityFromModelInfo(info) !== 'image' || !(info as any).downloaded) return;
      const name = String((info as any).model_name || info.name || info.id || '').trim();
      if (name && !activeDownloadForModel(downloadItems, name)) names.add(name);
    });
    return Array.from(names).sort((a, b) => a.localeCompare(b));
  }, [downloadItems, knownModelInfos, loadedModels]);

  useEffect(() => {
    if (currentCapability !== 'model3d') return;
    setModel3dSettings(prev => ({
      ...prev,
      imageModel: prev.imageModel && imageGenerationModels.includes(prev.imageModel)
        ? prev.imageModel
        : (imageGenerationModels[0] || ''),
    }));
  }, [currentCapability, imageGenerationModels]);
  useEffect(() => {
    const specialCapability = !['chat', 'unknown'].includes(currentCapability);
    if (!modelPickerOpen && !specialCapability) return;

    let cancelled = false;
    let unsubscribe: (() => void) | undefined;
    const hydrate = () => {
      void getDownloadStoreModule().then(({ downloadStore }) => {
        if (cancelled) return;
        const update = (items: DownloadListItem[]) => {
          const blocking = chatBlockingDownloads(items);
          const nextKey = chatBlockingDownloadsKey(blocking);
          if (nextKey === downloadAvailabilityKeyRef.current) return;
          downloadAvailabilityKeyRef.current = nextKey;
          setDownloadItems(blocking);
        };
        update(downloadStore.snapshot());
        unsubscribe = downloadStore.subscribe(update);
      }).catch(error => console.warn('Failed to hydrate chat download state:', error));
    };

    // Opening the picker is an explicit interaction, so hydrate immediately.
    // Capability-specific background state can still wait for idle time.
    const cancelSchedule = modelPickerOpen
      ? (hydrate(), () => {})
      : scheduleIdleWork(hydrate, 650);
    return () => {
      cancelled = true;
      cancelSchedule();
      unsubscribe?.();
    };
  }, [currentCapability, modelPickerOpen]);

  useEffect(() => {
    // Initial state already read these settings in useState.  Do not perform the
    // same synchronous localStorage/JSON work again immediately after mount.
    const reloadTtsSettings = () => setTtsPlaybackSettings(loadTtsPlaybackSettings());
    window.addEventListener(TTS_SETTINGS_EVENT, reloadTtsSettings);
    return () => window.removeEventListener(TTS_SETTINGS_EVENT, reloadTtsSettings);
  }, []);

  useEffect(() => {
    const reloadGlobalModelSettings = () => setGlobalModelSettings(loadGlobalModelSettings());
    window.addEventListener(GLOBAL_MODEL_SETTINGS_EVENT, reloadGlobalModelSettings);
    return () => window.removeEventListener(GLOBAL_MODEL_SETTINGS_EVENT, reloadGlobalModelSettings);
  }, []);

  useEffect(() => {
    let cancelled = false;
    const needsModelOptions = connectionStatus === 'connected' && !!currentModel && (
      currentCapability === 'image'
      || currentCapability === 'audio-generation'
      || currentCapability === 'video'
      || currentCapability === 'tts'
      || isOpenMossTts
    );
    if (!needsModelOptions) {
      setCurrentModelRecipeOptions(null);
      return () => { cancelled = true; };
    }
    setCurrentModelRecipeOptions(null);
    void getApiClient()
      .then(api => api.getModelOptions(currentModel))
      .then(options => {
        if (!cancelled) setCurrentModelRecipeOptions(options.effective || {});
      })
      .catch(() => {
        if (!cancelled) setCurrentModelRecipeOptions(null);
      });
    return () => { cancelled = true; };
  }, [connectionStatus, currentCapability, currentModel, isOpenMossTts]);

  const editAudioGenerationSetting = useCallback(<K extends keyof AudioGenerationSettings>(
    key: K,
    value: AudioGenerationSettings[K],
  ) => {
    audioGenerationEditedRef.current.add(key);
    setAudioGenerationSettings(prev => ({ ...prev, [key]: value }));
  }, []);

  const editOpenMossDescription = useCallback((voiceDescription: string) => {
    openMossDescriptionEditedRef.current = true;
    setOpenMossSettings(prev => ({ ...prev, voiceDescription }));
  }, []);

  useEffect(() => {
    const modelKey = currentModel || '';
    if (audioGenerationSettingsModelRef.current !== modelKey) {
      audioGenerationSettingsModelRef.current = modelKey;
      audioGenerationEditedRef.current = new Set();
    }
    if (currentCapability !== 'audio-generation') return;
    const recipeOptions = currentModelRecipeOptions || {};
    const fallback = isOpenMossSfx ? OPENMOSS_SFX_DEFAULTS : DEFAULT_AUDIO_GENERATION_SETTINGS;
    const numericOption = (key: string, value: number) => (
      typeof recipeOptions[key] === 'number' ? recipeOptions[key] as number : value
    );
    const defaults: Partial<AudioGenerationSettings> = {
      duration: isAceStepAudio ? 150 : 10,
      steps: numericOption('steps', fallback.steps),
      cfg: numericOption('cfg_scale', fallback.cfg),
      sigmaShift: numericOption('sigma_shift', fallback.sigmaShift),
      negativePrompt: '',
      lyrics: '',
    };
    const edited = audioGenerationEditedRef.current;
    const untouched = Object.fromEntries(
      Object.entries(defaults).filter(([key]) => !edited.has(key)),
    ) as Partial<AudioGenerationSettings>;
    setAudioGenerationSettings(prev => ({ ...prev, ...untouched }));
  }, [currentModel, currentCapability, currentModelRecipeOptions, isAceStepAudio, isOpenMossSfx]);

  useEffect(() => {
    if (currentCapability !== 'video') return;
    // The model's options can arrive after the user has edited a field, and
    // those edits win until another model is picked.
    const edited = videoSettingsEditedRef.current;
    if (edited.model !== currentModel) {
      edited.model = currentModel;
      edited.fields.clear();
    }
    const recipeOptions = currentModelRecipeOptions || {};
    const positive = (value: unknown, fallback: number) => (
      typeof value === 'number' && value > 0 ? value : fallback
    );
    const seeded: Pick<VideoSettings, 'frames' | 'width' | 'height' | 'steps'> = {
      frames: positive(recipeOptions.video_frames, DEFAULT_VIDEO_SETTINGS.frames),
      width: positive(recipeOptions.width, DEFAULT_VIDEO_SETTINGS.width),
      height: positive(recipeOptions.height, DEFAULT_VIDEO_SETTINGS.height),
      steps: positive(recipeOptions.steps, DEFAULT_VIDEO_SETTINGS.steps),
    };
    setVideoSettings(prev => {
      const next = { ...prev };
      for (const key of Object.keys(seeded) as Array<keyof typeof seeded>) {
        if (!edited.fields.has(key)) next[key] = seeded[key];
      }
      return next;
    });
  }, [currentModel, currentCapability, currentModelRecipeOptions]);

  useEffect(() => {
    if (!isOpenMossTts) {
      openMossSettingsModelRef.current = null;
      return;
    }
    if (openMossSettingsModelRef.current !== currentModel) {
      openMossSettingsModelRef.current = currentModel;
      openMossDescriptionEditedRef.current = false;
      setOpenMossSettings(DEFAULT_OPENMOSS_SETTINGS);
      setOpenMossSpeechParams({});
      setPendingAudioFiles([]);
    }
    if (openMossDescriptionEditedRef.current) return;
    const recipeVoice = String(currentModelRecipeOptions?.voice || '');
    setOpenMossSettings(prev => (prev.voiceDescription === recipeVoice ? prev : { ...prev, voiceDescription: recipeVoice }));
  }, [currentModel, currentModelRecipeOptions, isOpenMossTts]);

  useEffect(() => {
    const keepsAudioAttachments = currentCapability === 'audio'
      || currentIsOmniCollection
      || modelSupportsChatAudioInput(currentKnownModelInfo, currentLoadedModel);
    if (keepsAudioAttachments) return;
    if (isOpenMossTts && openMossMode === 'clone') return;
    setPendingAudioFiles([]);
  }, [
    currentCapability,
    currentKnownModelInfo,
    currentLoadedModel,
    isOpenMossTts,
    openMossMode,
  ]);

  const hasRealtimeAudio = useMemo(
    () => !!currentModel && modelSupportsRealtimeAudio(currentModel, currentKnownModelInfo, currentLoadedModel),
    [currentModel, currentKnownModelInfo, currentLoadedModel],
  );
  const supportsRealtimeAudio = useMemo(
    () => canUseMicrophone() && hasRealtimeAudio,
    [hasRealtimeAudio],
  );
  const supportsDictation = canUseMicrophone() && (
    ['chat', 'image', 'audio-generation', 'video', 'tts'].includes(currentCapability)
    || (currentCapability === 'model3d' && model3dSettings.sourceMode === 'text')
  );
  const supportsChatAudioInput = useMemo(
    () => modelSupportsChatAudioInput(currentKnownModelInfo, currentLoadedModel),
    [currentKnownModelInfo, currentLoadedModel],
  );
  const supportsChatImageInput = useMemo(() => {
    if (isRouterRecipe(currentRecipe)) return true;
    if (currentIsOmniCollection) {
      return Boolean(getVisionChatComponent(currentKnownModelInfo, knownModelInfos));
    }
    return currentCapability === 'chat'
      && modelSupportsChatImageInput(currentKnownModelInfo, currentLoadedModel);
  }, [currentCapability, currentKnownModelInfo, currentLoadedModel, currentRecipe, knownModelInfos]);
  const hasImageTools = currentCapability === 'chat' && (
    currentIsOmniCollection || (
      useMcp && selectedMcpServerIds.includes(LEMONADE_MCP_SERVER_ID)
      && (!selectedMcpToolNames || ['edit_image', 'analyze_image'].some(name => selectedMcpToolNames.includes(name)))
    )
  );

  const defaultImageSettings = useMemo(
    () => imageDefaultsForModel(
      currentLoadedModel,
      currentKnownModelInfo,
      currentCapability === 'image'
        ? (currentModelRecipeOptions || undefined)
        : undefined,
    ),
    [currentLoadedModel, currentKnownModelInfo, currentModel, currentCapability, currentModelRecipeOptions],
  );
  const defaultImageSettingsKey = useMemo(() => JSON.stringify(defaultImageSettings), [defaultImageSettings]);

  const markImageSettingsEdited = useCallback((updater: React.SetStateAction<ImageGenerationSettings>) => {
    imageSettingsTouchedRef.current = true;
    setImageSettings(updater);
  }, []);

  const supportsImageEdit = useMemo(
    () => currentCapability === 'image' && modelSupportsImageEdit(currentModel, currentKnownModelInfo, currentLoadedModel),
    [currentCapability, currentModel, currentKnownModelInfo, currentLoadedModel],
  );

  useEffect(() => {
    const modelKey = currentModel || '';
    const switchedModel = imageSettingsModelRef.current !== modelKey;
    if (switchedModel) {
      imageSettingsModelRef.current = modelKey;
      imageSettingsTouchedRef.current = false;
      imageSettingsCommittedRef.current = false;
      imageSizeTouchedRef.current = false;
      setImageSettings(defaultImageSettings);
      setImageMode('generate');
      return;
    }

    if (currentCapability === 'image' && !imageSettingsTouchedRef.current && !imageSettingsCommittedRef.current) {
      setImageSettings(defaultImageSettings);
    }
  }, [currentModel, currentCapability, defaultImageSettingsKey]);

  useEffect(() => {
    if (!supportsImageEdit && imageMode !== 'generate') {
      setImageMode('generate');
      setPendingImages([]);
    }
  }, [supportsImageEdit, imageMode]);

  useEffect(() => {
    const keepsImageAttachments = supportsChatImageInput || hasImageTools
      || (currentCapability === 'image' && imageMode === 'edit')
      || (currentCapability === 'model3d' && model3dSettings.sourceMode === 'image');
    if (!keepsImageAttachments) setPendingImages([]);
  }, [currentCapability, hasImageTools, imageMode, model3dSettings.sourceMode, supportsChatImageInput]);

  const capabilityForLoaded = useCallback((model: LoadedModel) => {
    const customInfo = customModelInfos.find(m => (m.name || m.id) === model.model_name);
    return customInfo ? capabilityFromModelInfo(customInfo) : capabilityFromLoaded(model);
  }, [customModelInfos]);
  const audioInputForLoaded = useCallback((model: LoadedModel) => {
    const info = findModelInfoByName(knownModelInfos, model.model_name);
    return modelSupportsChatAudioInput(info, model);
  }, [knownModelInfos]);
  const selectableModels = useMemo(
    () => loadedModels.filter(m => canSelectInComposer(m) || isComposerSelectableCapability(capabilityForLoaded(m))),
    [loadedModels, capabilityForLoaded],
  );
  type ModelPickerOption = {
    name: string;
    capability: ModelCapability;
    recipe?: string;
    loaded: boolean;
    /** Already on this machine. Decides whether the row offers load or fetch. */
    downloaded: boolean;
    audioInput: boolean;
    info?: ModelInfo;
    detail: string;
    defaultTier?: 'tiny' | 'quality';
    defaultLabel?: string;
    deferredUntilSend?: boolean;
  };

  const modelPickerOptions = useMemo<ModelPickerOption[]>(() => {
    const seen = new Set<string>();
    const options: ModelPickerOption[] = [];
    const addOption = (option: ModelPickerOption) => {
      const key = option.name.toLowerCase();
      if (!option.name || seen.has(key)) return;
      if (!isComposerSelectableCapability(option.capability)) return;
      const configuredDefault = lemonadeDefaultModel(option.name);
      seen.add(key);
      options.push(configuredDefault ? {
        ...option,
        defaultTier: configuredDefault.tier,
        defaultLabel: configuredDefault.label,
      } : option);
    };

    selectableModels.forEach(model => addOption({
      name: model.model_name,
      capability: capabilityForLoaded(model),
      recipe: model.recipe,
      loaded: true,
      downloaded: true,
      audioInput: audioInputForLoaded(model),
      detail: model.device ? t('Loaded · {device}', { device: model.device }) : t('Loaded'),
    }));

    knownModelInfos.forEach(info => {
      if (isOnDemandModelInfo(info)) return;
      const name = String((info as any).model_name || info.name || info.id || '').trim();
      const capability = capabilityFromModelInfo(info);
      if ((!modelIsDownloaded(info) && !isRouterModelInfo(info)) || activeDownloadForModel(downloadItems, name)) return;
      const configuredDefault = lemonadeDefaultModel(name);
      addOption({
        name,
        capability,
        recipe: typeof info.recipe === 'string' ? info.recipe : undefined,
        loaded: false,
        downloaded: true,
        audioInput: modelSupportsChatAudioInput(info, null),
        info,
        detail: isRouterModelInfo(info)
          ? t('Router · routes when you send')
          : (configuredDefault ? t('Downloaded · loads when you send') : t('Downloaded · click to load')),
        deferredUntilSend: isRouterModelInfo(info) || Boolean(configuredDefault),
      });
    });

    LEMONADE_DEFAULT_CHAT_MODELS.forEach(model => addOption({
      name: model.name,
      capability: 'chat',
      loaded: false,
      downloaded: false,
      audioInput: false,
      info: findModelInfoByName(knownModelInfos, model.name) || lemonadeDefaultModelInfo(model),
      detail: model.description,
      deferredUntilSend: true,
    }));

    const q = modelPickerQuery.trim().toLowerCase();
    const filtered = q
      ? options.filter(option => `${option.name} ${option.defaultLabel || ''} ${modelModeDisplayLabel(option.capability, option.audioInput, option.recipe)} ${option.detail}`.toLowerCase().includes(q))
      : options;
    return filtered.slice(0, 80);
  }, [audioInputForLoaded, capabilityForLoaded, downloadItems, knownModelInfos, modelPickerQuery, selectableModels]);

  const modeSupportsChatCompletions = currentCapability === 'chat';
  const modeSupportsMcp = modeSupportsChatCompletions;
  const canUseAudioInput = currentIsOmniCollection || currentCapability === 'audio' || (currentCapability === 'chat' && supportsChatAudioInput);

  const persistMcpEnabled = useCallback((next: boolean) => {
    mcpConfigurationVersionRef.current += 1;
    setUseMcp(next);
    try { localStorage.setItem(scopedKey(MCP_ENABLED_KEY), String(next)); } catch { /* ignore */ }
  }, []);

  const persistMcpSelection = useCallback((serverIds: string[], toolNames: string[] | null) => {
    mcpConfigurationVersionRef.current += 1;
    const uniqueServerIds = [...new Set(serverIds.filter(Boolean))].slice(0, MAX_MCP_SERVER_SELECTION);
    const uniqueToolNames = toolNames === null ? null : [...new Set(toolNames.filter(Boolean))];
    setSelectedMcpServerIds(uniqueServerIds);
    setSelectedMcpToolNames(uniqueToolNames);
    saveScopedStringArray(MCP_SERVER_IDS_KEY, uniqueServerIds);
    saveScopedStringArray(MCP_TOOL_NAMES_KEY, uniqueToolNames);
  }, []);

  const startLemonadeToolPrompt = useCallback((text: string) => {
    dismissIncomingPrompt();
    persistMcpEnabled(true);
    persistMcpSelection([LEMONADE_MCP_SERVER_ID], null);
    setInputValue(text);
    inputRef.current?.focus();
  }, [dismissIncomingPrompt, persistMcpEnabled, persistMcpSelection]);

  const selectedMcpServerIdSet = useMemo(() => new Set(selectedMcpServerIds), [selectedMcpServerIds]);
  const selectedMcpToolNameSet = useMemo(
    () => new Set(selectedMcpToolNames ?? mcpToolNamesForServers(mcpOptions, selectedMcpServerIds)),
    [mcpOptions, selectedMcpServerIds, selectedMcpToolNames],
  );
  const selectedMcpToolCount = useMemo(() => {
    if (selectedMcpToolNames !== null) return selectedMcpToolNames.length;
    const visibleToolCount = mcpToolNamesForServers(mcpOptions, selectedMcpServerIds).length;
    if (visibleToolCount > 0) return visibleToolCount;
    return selectedMcpServerIds.includes(LEMONADE_MCP_SERVER_ID) ? LEMONADE_MCP_TOOL_COUNT : 0;
  }, [mcpOptions, selectedMcpServerIds, selectedMcpToolNames]);
  const visibleMcpOptions = useMemo(
    () => mcpOptions.filter(server => mcpPickerTab === 'lemonade' ? server.transport === 'builtin' : server.transport !== 'builtin'),
    [mcpOptions, mcpPickerTab],
  );

  const loadMcpPickerOptions = useCallback(async () => {
    setMcpPickerLoading(true);
    setMcpPickerError('');
    try {
      const { listMcpServerToolOptions } = await import(/* webpackChunkName: "mcp-runtime" */ '../tools/mcpRuntime');
      setMcpOptions(await listMcpServerToolOptions());
    } catch (error) {
      setMcpPickerError(friendlyErrorMessage(error));
    } finally {
      setMcpPickerLoading(false);
    }
  }, []);

  useEffect(() => {
    if (!mcpPickerOpen || !modeSupportsMcp) return;
    void loadMcpPickerOptions();
  }, [loadMcpPickerOptions, mcpPickerOpen, modeSupportsMcp]);

  useEffect(() => {
    if (!addMenuOpen) return;
    const onPointerDown = (event: PointerEvent) => {
      const root = addMenuRef.current;
      if (!root || root.contains(event.target as Node)) return;
      setAddMenuOpen(false);
      setMcpPickerOpen(false);
    };
    window.addEventListener('pointerdown', onPointerDown);
    return () => window.removeEventListener('pointerdown', onPointerDown);
  }, [addMenuOpen]);

  useEffect(() => {
    if (!thinkingMenuOpen) return;
    const onPointerDown = (event: PointerEvent) => {
      const root = thinkingMenuRef.current;
      if (!root || root.contains(event.target as Node)) return;
      setThinkingMenuOpen(false);
    };
    window.addEventListener('pointerdown', onPointerDown);
    return () => window.removeEventListener('pointerdown', onPointerDown);
  }, [thinkingMenuOpen]);

  const selectThinkingMode = useCallback((mode: ChatThinkingMode) => {
    setThinkingPreferences(prev => new Map(prev).set(thinkingPreferenceKey, mode));
    saveChatThinkingMode(currentModel, mode);
    setThinkingMenuOpen(false);
    requestAnimationFrame(() => thinkingTriggerRef.current?.focus());
  }, [currentModel, thinkingPreferenceKey]);

  const resetMcpSelection = useCallback(() => {
    const nextIds = DEFAULT_MCP_SERVER_IDS;
    persistMcpSelection(nextIds, null);
    persistMcpEnabled(nextIds.length > 0);
  }, [persistMcpEnabled, persistMcpSelection]);

  const handleMcpServerToggle = useCallback((server: McpServerToolOption) => {
    const selected = selectedMcpServerIdSet.has(server.id);
    const nextIds = selected
      ? selectedMcpServerIds.filter(id => id !== server.id)
      : [...selectedMcpServerIds, server.id].slice(0, MAX_MCP_SERVER_SELECTION);
    let nextToolNames = selectedMcpToolNames;
    if (nextToolNames !== null) {
      const serverToolNames = new Set(server.toolOptions.map(tool => tool.runtimeName));
      nextToolNames = selected
        ? nextToolNames.filter(name => !serverToolNames.has(name))
        : [...new Set([...nextToolNames, ...[...serverToolNames].filter(isDefaultMcpTool)])];
    }
    persistMcpSelection(nextIds, nextToolNames);
    if (!useMcp && nextIds.length > 0) persistMcpEnabled(true);
  }, [persistMcpEnabled, persistMcpSelection, selectedMcpServerIdSet, selectedMcpServerIds, selectedMcpToolNames, useMcp]);

  const handleMcpToolToggle = useCallback((server: McpServerToolOption, runtimeName: string) => {
    const allVisibleSelectedTools = mcpToolNamesForServers(mcpOptions, selectedMcpServerIds);
    const base = selectedMcpToolNames === null ? allVisibleSelectedTools : selectedMcpToolNames;
    const selected = base.includes(runtimeName);
    const nextToolNames = selected
      ? base.filter(name => name !== runtimeName)
      : [...new Set([...base, runtimeName])];
    const nextIds = selectedMcpServerIdSet.has(server.id)
      ? selectedMcpServerIds
      : [...selectedMcpServerIds, server.id].slice(0, MAX_MCP_SERVER_SELECTION);
    persistMcpSelection(nextIds, nextToolNames);
    if (!useMcp) persistMcpEnabled(true);
  }, [mcpOptions, persistMcpEnabled, persistMcpSelection, selectedMcpServerIdSet, selectedMcpServerIds, selectedMcpToolNames, useMcp]);

  // The quick switch and the Tools dialog write the same selection. Resolve the
  // full catalog before materializing implicit defaults, so toggling web search
  // cannot accidentally replace all default tools with only web_search.
  const handleWebSearchToggle = useCallback(async () => {
    if (webSearchToggleBusy) return;
    const startingVersion = mcpConfigurationVersionRef.current;
    setWebSearchToggleBusy(true);
    setWebSearchToggleError('');
    try {
      const { listMcpServerToolOptions } = await import(
        /* webpackChunkName: "mcp-runtime" */ '../tools/mcpRuntime'
      );
      const options = mcpOptions.length ? mcpOptions : await listMcpServerToolOptions();
      // Do not undo a later Tools dialog change while the runtime chunk loads.
      if (mcpConfigurationVersionRef.current !== startingVersion) return;
      if (!options.some(server => server.id === LEMONADE_MCP_SERVER_ID &&
        server.toolOptions.some(tool => tool.runtimeName === WEB_SEARCH_TOOL_NAME))) {
        throw new Error('Web search is not available.');
      }
      if (!mcpOptions.length) setMcpOptions(options);

      const enabled = useMcp && selectedMcpServerIdSet.has(LEMONADE_MCP_SERVER_ID)
        && selectedMcpToolNameSet.has(WEB_SEARCH_TOOL_NAME);
      const nextIds = selectedMcpServerIdSet.has(LEMONADE_MCP_SERVER_ID)
        ? selectedMcpServerIds : [...selectedMcpServerIds, LEMONADE_MCP_SERVER_ID];
      if (nextIds.length > MAX_MCP_SERVER_SELECTION) {
        throw new Error('Deselect an MCP server in Tools to enable web search.');
      }
      const base = selectedMcpToolNames ?? mcpToolNamesForServers(options, selectedMcpServerIds);
      persistMcpSelection(nextIds, enabled
        ? base.filter(name => name !== WEB_SEARCH_TOOL_NAME)
        : [...new Set([...base, WEB_SEARCH_TOOL_NAME])]);
      if (!enabled && !useMcp) persistMcpEnabled(true);
    } catch (error) {
      setWebSearchToggleError(friendlyErrorMessage(error));
    } finally {
      setWebSearchToggleBusy(false);
    }
  }, [mcpOptions, persistMcpEnabled, persistMcpSelection, selectedMcpServerIdSet,
    selectedMcpServerIds, selectedMcpToolNameSet, selectedMcpToolNames, useMcp, webSearchToggleBusy]);

  const openMcpPicker = useCallback(() => {
    mcpReturnFocusEntryRef.current = 'tools';
    setMcpPickerOpen(true);
  }, []);

  const closeMcpPicker = useCallback(() => {
    setMcpPickerOpen(false);
    requestAnimationFrame(() => {
      addMenuRef.current
        ?.querySelector<HTMLButtonElement>(`[data-mcp-entry="${mcpReturnFocusEntryRef.current}"]`)
        ?.focus();
    });
  }, []);

  useEffect(() => {
    if (!mcpPickerOpen) return;
    requestAnimationFrame(() => mcpBackButtonRef.current?.focus());
  }, [mcpPickerOpen]);

  const handleLiveTranscription = useCallback((text: string, isFinal: boolean) => {
    if (!isLiveRecordingRef.current && liveFinalizeTimerRef.current === null) return;
    const trimmed = text.trim();
    if (!trimmed) return;
    const accumulated = liveTranscriptRef.current;
    const next = accumulated ? `${accumulated} ${trimmed}` : trimmed;
    if (isFinal) liveTranscriptRef.current = next;
    setLiveTranscript(next);
    if (micSessionRef.current === 'dictation') {
      const previous = lastDictationTextRef.current;
      setInputValue(draft => updateDraftWithDictation(draft, previous, next));
      lastDictationTextRef.current = next;
      if (isFinal && !isLiveRecordingRef.current) finishDictationRef.current?.();
    }
  }, []);

  const handleLiveSpeechEvent = useCallback((event: 'started' | 'stopped') => {
    setIsSpeaking(event === 'started');
  }, []);

  const handleAudioChunk = useCallback((base64: string) => {
    realtimeRef.current?.sendAudio(base64);
  }, []);

  const handleAudioLevel = useCallback((level: number) => {
    const smoothed = audioLevelRef.current * 0.7 + level * 0.3;
    audioLevelRef.current = smoothed;
    setAudioLevel(smoothed);
  }, []);

  const { startRecording, stopRecording, error: micError } = useAudioCapture(handleAudioChunk, handleAudioLevel);

  useEffect(() => {
    if (!modelPickerOpen) return;
    const onPointerDown = (event: PointerEvent) => {
      const root = modelPickerRef.current;
      if (!root || root.contains(event.target as Node)) return;
      setModelPickerOpen(false);
    };
    window.addEventListener('pointerdown', onPointerDown);
    return () => window.removeEventListener('pointerdown', onPointerDown);
  }, [modelPickerOpen]);

  useEffect(() => {
    if (selectedModel && selectedModel === dictationTarget) return;
    const selectedInfo = selectedModel ? findModelInfoByName(knownModelInfos, selectedModel) : null;
    const selectedStillUsable = Boolean(selectedModel) && (
      loadedModels.some(m => m.model_name === selectedModel && canSelectInComposer(m))
      || isRouterModelInfo(selectedInfo)
    );
    const selectedDefault = lemonadeDefaultModel(selectedModel);
    if (selectedStillUsable || selectedDefault || !selectedModel || loadedModels.length === 0) return;
    // Do not turn an unloaded prompt model into standalone transcription
    // merely because the dictation ASR model is running.
    if (loadedModels.every(m => String(m.type).toLowerCase() === 'transcription')
        && (!selectedInfo || capabilityFromModelInfo(selectedInfo) !== 'audio')) return;
    const preferred = selectPreferredLoadedModel(loadedModels);
    // ChatView stays mounted while hidden, so this fallback can fire from an
    // unload or reload on another tab; it must not pull the user into Chat.
    if (preferred && canSelectInComposer(preferred)) onModelSelect(preferred.model_name, { navigate: false });
  }, [dictationTarget, knownModelInfos, loadedModels, onModelSelect, selectedModel]);

  const updateConversation = useCallback((id: string, updater: (c: Conversation) => Conversation) => {
    setConversations(prev => prev.map(c => c.id === id ? updater(c) : c));
  }, []);

  const appendAssistantMessage = useCallback((convoId: string, message: Omit<Message, 'role'>) => {
    updateConversation(convoId, c => ({
      ...c,
      messages: [...c.messages, { role: 'assistant', ...message }],
      updatedAt: Date.now(),
    }));
  }, [updateConversation]);

  const stopAutoSpeech = useCallback(() => {
    const current = autoSpeechRef.current;
    if (!current) return;
    current.audio.pause();
    current.audio.src = '';
    URL.revokeObjectURL(current.url);
    autoSpeechRef.current = null;
  }, []);

  useEffect(() => () => stopAutoSpeech(), [stopAutoSpeech]);

  const loadModelForChat = useCallback(async (
    modelName: string,
    info: ModelInfo | null,
    recipeOptions?: Record<string, unknown>,
    expectedBaseUrl?: string,
  ) => {
    const api = await getApiClient();
    const target = info || findModelInfoByName(knownModelInfos, modelName) || null;
    if (isRouterModelInfo(target)) {
      let currentLoaded = loadedModels;
      try {
        currentLoaded = (await api.health()).all_models_loaded || loadedModels;
      } catch {
        // The render snapshot is sufficient if health is briefly unavailable.
      }
      const fresh = await api.models(true).catch(() => ({ data: knownModelInfos }));
      const available = [...fresh.data, ...knownModelInfos].filter((item, index, list) => {
        const name = modelInfoName(item).toLowerCase();
        return !!name && list.findIndex(candidate => modelInfoName(candidate).toLowerCase() === name) === index;
      });
      const preflight = preflightRouter(target, available, currentLoaded);
      if (!preflight.ok) throw new Error(routerPreflightError(preflight));
      return { mode: 'router', status: 'ready', virtual: true };
    }
    return api.loadModel(modelName, recipeOptions, target, undefined, expectedBaseUrl);
  }, [knownModelInfos, loadedModels]);

  const waitForExistingModelDownload = useCallback(async (modelName: string): Promise<boolean> => {
    const [{ downloadStore }, api] = await Promise.all([getDownloadStoreModule(), getApiClient()]);
    let sawDownload = false;
    const startedAt = Date.now();

    while (Date.now() - startedAt < 60 * 60 * 1000) {
      await downloadStore.refresh();
      const matching = downloadsForModel(downloadStore.snapshot(), modelName);
      const active = activeDownloadForModel(matching, modelName);
      if (active) {
        sawDownload = true;
        if (active.status === 'paused') {
          throw new Error(`Download for ${modelName} is paused. Resume it in Downloads, then send again.`);
        }
        await new Promise(resolve => window.setTimeout(resolve, 750));
        continue;
      }

      const terminal = [...matching]
        .filter(isDownloadTerminal)
        .sort((a, b) => b.updatedAt - a.updatedAt)[0];
      // A terminal row that predates this send is history, not a reason to make
      // the fallback permanently un-retryable. Only interpret terminal state
      // after this wait loop actually observed the active download.
      if (!sawDownload) return false;
      if (terminal?.status === 'completed') return true;
      if (terminal?.status === 'error') {
        throw new Error(terminal.error || `Download failed for ${modelName}.`);
      }
      if (terminal?.status === 'cancelled') {
        throw new Error(`Download for ${modelName} was cancelled.`);
      }

      const freshModels = await api.models(true).catch(() => ({ data: [] as ModelInfo[] }));
      const freshInfo = findModelInfoByName(freshModels.data, modelName);
      if (modelIsDownloaded(freshInfo)) return true;
      throw new Error(`Download for ${modelName} disappeared before it became ready.`);
    }

    throw new Error(`Download for ${modelName} did not finish.`);
  }, []);

  const ensureChatModelReady = useCallback(async (
    modelName: string,
    initialInfo: ModelInfo | null,
    convoId: string,
  ): Promise<{ snapshot: ModelSnapshot; loadedModels: LoadedModel[] }> => {
    const [{ downloadStore }, api] = await Promise.all([getDownloadStoreModule(), getApiClient()]);
    const loadedFrom = (models: LoadedModel[], info: ModelInfo | null = initialInfo) => (
      models.find(
        model => model.model_name.toLowerCase() === modelName.toLowerCase(),
      ) || (info && isCollectionModel(info) ? virtualLoadedCollection(info, models) : null)
    );

    let health = await api.health();
    let loaded = loadedFrom(health.all_models_loaded || []);
    if (loaded) {
      saveLastReadyModelName(loaded.model_name);
      setLastReadyModelName(loaded.model_name);
      return {
        snapshot: snapshotFromLoaded(loaded) || snapshotFromModelInfo(initialInfo) || snapshotFromName(modelName, [loaded])!,
        loadedModels: health.all_models_loaded || [],
      };
    }

    setModelPreparations(prev => ({ ...prev, [convoId]: { modelName, phase: 'waiting' } }));
    let freshModels = await api.models(true).catch(() => ({ data: knownModelInfos }));
    let info = findModelInfoByName(freshModels.data, modelName) || initialInfo;

    if (isRouterModelInfo(info)) {
      const available = [...freshModels.data, ...knownModelInfos].filter((item, index, list) => {
        const name = modelInfoName(item).toLowerCase();
        return !!name && list.findIndex(candidate => modelInfoName(candidate).toLowerCase() === name) === index;
      });
      const preflight = preflightRouter(info, available, health.all_models_loaded || []);
      if (!preflight.ok) throw new Error(routerPreflightError(preflight));
      saveLastReadyModelName(modelName);
      setLastReadyModelName(modelName);
      setFallbackModelOverride(null);
      onModelSelect(modelName);
      return {
        snapshot: snapshotFromModelInfo(info) || snapshotFromName(modelName, health.all_models_loaded || [])!,
        loadedModels: health.all_models_loaded || [],
      };
    }

    const existingFinished = await waitForExistingModelDownload(modelName);
    if (existingFinished) {
      freshModels = await api.models(true).catch(() => freshModels);
      info = findModelInfoByName(freshModels.data, modelName) || info;
    }

    if (!modelIsDownloaded(info)) {
      let pullError: Error | null = null;
      let pullCompleted = false;
      downloadStore.wake(modelName, 'model');
      setModelPreparations(prev => ({ ...prev, [convoId]: { modelName, phase: 'downloading' } }));

      await api.pullModel(modelName, {
        onProgress: () => { downloadStore.wake(modelName, 'model'); },
        onComplete: data => {
          pullCompleted = true;
          downloadStore.wake(modelName, 'model');
        },
        onError: error => {
          pullError = error;
          downloadStore.wake(modelName, 'model');
        },
      });

      if (pullError) throw pullError;
      freshModels = await api.models(true).catch(() => freshModels);
      info = findModelInfoByName(freshModels.data, modelName) || info;
      if (!pullCompleted && !modelIsDownloaded(info)) {
        throw new Error(`Lemonade could not finish downloading ${modelName}.`);
      }
    }

    setModelPreparations(prev => ({ ...prev, [convoId]: { modelName, phase: 'loading' } }));
    await loadModelForChat(modelName, info || initialInfo);
    await Promise.resolve(onRefresh());
    health = await api.health();
    loaded = loadedFrom(health.all_models_loaded || [], info);
    if (!loaded) throw new Error(`${modelName} was downloaded but did not become ready for chat.`);

    saveLastReadyModelName(loaded.model_name);
    setLastReadyModelName(loaded.model_name);
    setFallbackModelOverride(null);
    onModelSelect(loaded.model_name);
    return {
      snapshot: snapshotFromLoaded(loaded)
        || snapshotFromModelInfo(info || initialInfo)
        || snapshotFromName(modelName, [loaded])!,
      loadedModels: health.all_models_loaded || [],
    };
  }, [knownModelInfos, loadModelForChat, onModelSelect, onRefresh, waitForExistingModelDownload]);

  const speakWithPinnedTts = useCallback(async (text: string, source: 'assistant' | 'user', force = false) => {
    const trimmed = text.trim();
    const modelName = ttsPlaybackSettings.modelName;
    if (!trimmed || !modelName) return;
    if (!force) {
      if (ttsPlaybackSettings.playbackMode !== 'always') return;
      if (source === 'user' && !ttsPlaybackSettings.speakUserText) return;
    }
    try {
      const api = await getApiClient();
      const isLoaded = loadedModels.some(model => model.model_name.toLowerCase() === modelName.toLowerCase());
      if (!isLoaded) {
        await loadModelForChat(modelName, findModelInfoByName(knownModelInfos, modelName) || null);
      }
      const modelInfo = findModelInfoByName(knownModelInfos, modelName);
      const modelRecipe = String(
        (modelInfo as any)?.recipe
        || ((Array.isArray(modelInfo?.recipes) && modelInfo?.recipes?.[0]) ? (modelInfo.recipes[0] as any).recipe : ''),
      ).toLowerCase();
      const directOptions = (await api.getModelOptions(modelName)).effective || {};
      const voice = modelRecipe.includes('openmoss')
        ? String(directOptions.voice || '')
        : ttsVoiceFromRecipeOptions(directOptions);
      const audio = await api.textToSpeech(modelName, trimmed, voice);
      stopAutoSpeech();
      const player = new Audio(audio.url);
      autoSpeechRef.current = { audio: player, url: audio.url };
      player.onended = () => {
        if (autoSpeechRef.current?.url === audio.url) {
          URL.revokeObjectURL(audio.url);
          autoSpeechRef.current = null;
        }
      };
      await player.play();
    } catch (err) {
      console.warn(`Could not play ${source} text with TTS model:`, err);
    }
  }, [knownModelInfos, loadModelForChat, loadedModels, stopAutoSpeech, ttsPlaybackSettings.modelName, ttsPlaybackSettings.playbackMode, ttsPlaybackSettings.speakUserText]);

  // Streaming hook — owns token buffer, flush interval, abort controllers
  const handleStreamDone = useCallback((convoId: string, stats: ChatCompletionStats, toolCalls?: ToolCallEntry[], warning?: string) => {
    const model = streamModelsRef.current[convoId] || null;
    delete streamModelsRef.current[convoId];
    const artifacts = collectToolArtifacts(toolCalls);
    const imageArtifacts = artifacts.filter(a => a.type === 'image');
    const generatedImages = imageArtifacts.map(a => a.url);
    const generatedAudio = artifacts.find(a => a.type === 'audio');
    const generated3d = artifacts.find(a => a.type === 'model3d');
    const generatedAudioUrl = generatedAudio?.url ? trackGeneratedMediaUrl(generatedAudio.url) : undefined;
    const generated3dUrl = generated3d?.url ? trackGeneratedMediaUrl(generated3d.url) : undefined;
    const mediaFallback = generated3d
      ? t('Generated a 3D model from the reference image.')
      : generatedImages.length > 0
        ? (generatedImages.length === 1
          ? t('Generated 1 image from your prompt.')
          : t('Generated {count} images from your prompt.', { count: generatedImages.length }))
        : generatedAudio
          ? t('Generated speech audio from your text.')
          : '';
    const assistantContent = (stats.content.trim() ? stats.content : mediaFallback) || summarizeToolOnlyResponse(toolCalls);
    updateConversation(convoId, c => ({
      ...c,
      messages: [...c.messages, {
        role: 'assistant',
        content: assistantContent,
        thinking: stats.reasoning || undefined,
        completionWarning: warning,
        toolCalls,
        stats,
        model,
        generatedImages: generatedImages.length > 0 ? generatedImages : undefined,
        generatedImageNames: generatedImages.length > 0 ? imageArtifacts.map(a => a.name || '') : undefined,
        audioUrl: generatedAudioUrl,
        audioName: generatedAudio?.name,
        model3dUrl: generated3dUrl,
        model3dName: generated3d?.name,
      }],
      updatedAt: Date.now(),
    }));
    if (!warning && !generatedAudio && !generated3d && !generatedImages.length) void speakWithPinnedTts(assistantContent, 'assistant');
  }, [speakWithPinnedTts, trackGeneratedMediaUrl, updateConversation]);

  const handleStreamError = useCallback((convoId: string, message: string) => {
    const model = streamModelsRef.current[convoId] || null;
    delete streamModelsRef.current[convoId];
    appendAssistantMessage(convoId, {
      content: isRouterModelInfo(model as any) ? friendlyRouterChatError(message) : friendlyChatError(message),
      model,
      isError: true,
    });
  }, [appendAssistantMessage]);

  const streaming = useChatStreaming(handleStreamDone, handleStreamError);

  // Derived: is the CURRENT conversation streaming?
  const currentStream = activeId ? streaming.getStream(activeId) : undefined;
  const isStreaming = !!currentStream;
  const modelPreparation = activeId ? modelPreparations[activeId] || null : null;
  const progressModelName = modelPreparation?.modelName || modelPickerLoading || currentModel;
  const progressModelInfo = progressModelName === currentModel
    ? currentKnownModelInfo : findModelInfoByName(knownModelInfos, progressModelName);
  const progressRecipe = String((progressModelInfo as any)?.recipe || (progressModelName === currentModel ? currentRecipe : '')).toLowerCase();
  const capabilityBusy = activeId ? capabilityBusyConvoIds.has(activeId) : false;
  const activeVideoStatus = activeId ? videoJobStatus[activeId] : undefined;
  // Once the clip is done, Stop would only throw the finished video away.
  const videoStoppable = activeVideoStatus !== undefined
    && !['canceling', 'completed', 'downloading'].includes(activeVideoStatus);
  const isBusy = isStreaming || capabilityBusy || isLiveRecording || micPreparation !== null || modelPreparation !== null;

  useEffect(() => {
    if (isBusy) setThinkingMenuOpen(false);
  }, [isBusy]);

  useEffect(() => {
    const onThinkingShortcut = (event: KeyboardEvent) => {
      if (event.key.toLowerCase() !== 'm' || !event.ctrlKey || !event.shiftKey || event.altKey || event.metaKey) return;
      if (!modeSupportsChatCompletions || isBusy) return;
      event.preventDefault();
      setAddMenuOpen(false);
      setMcpPickerOpen(false);
      setThinkingMenuOpen(open => !open);
      requestAnimationFrame(() => thinkingTriggerRef.current?.focus());
    };
    window.addEventListener('keydown', onThinkingShortcut);
    return () => window.removeEventListener('keydown', onThinkingShortcut);
  }, [isBusy, modeSupportsChatCompletions]);

  const streamingContent = currentStream?.content || '';
  const streamingThinking = currentStream?.thinking || '';
  const streamingToolStatus = currentStream?.toolStatus || '';
  const streamingToolCalls = currentStream?.toolCalls || [];
  const currentLiveStats = activeId ? streaming.getLiveStats(activeId) : undefined;

  const clearModelPreparation = useCallback((convoId: string) => {
    setModelPreparations(prev => {
      if (!prev[convoId]) return prev;
      const next = { ...prev };
      delete next[convoId];
      return next;
    });
  }, []);

  const activeConvo = conversations.find(c => c.id === activeId) || null;
  const messages = activeConvo?.messages || [];
  const lastVideoJobIndex = messages.reduce((last, m, i) => (m.videoJob ? i : last), -1);
  const contextUsage = useMemo(() => {
    const thread = activeConvo?.messages || [];
    for (let i = thread.length - 1; i >= 0; i--) {
      const message = thread[i];
      if (message.role !== 'assistant' || !message.stats?.context) continue;
      // Never display another model's last token count after switching models.
      return message.model?.name?.toLowerCase() === currentModel.toLowerCase()
        ? message.stats.context : null;
    }
    return null;
  }, [activeConvo?.messages, currentModel]);
  const liveModel = activeId ? streamModelsRef.current[activeId] : null;
  const liveContextUsage = activeId && isStreaming
    && liveModel?.name?.toLowerCase() === currentModel.toLowerCase()
    ? streaming.getLiveStats(activeId)?.context ?? null : null;
  const displayedContextUsage = isStreaming ? liveContextUsage : contextUsage;
  const contextHistory = useMemo(() => (activeConvo?.messages || [])
    .filter(message => {
      if (message.role === 'assistant' && !isPersistableAssistantMessage(message)) return false;
      if (message.generatedImages?.length || message.audioUrl || message.model3dUrl) return false;
      return true;
    })
    .map(message => ({
      role: message.role,
      content: message.images?.length && supportsChatImageInput && !isCollectionModel(currentKnownModelInfo)
        ? [
          { type: 'text' as const, text: message.content },
          ...message.images.map(url => ({ type: 'image_url' as const, image_url: { url } })),
        ]
        : message.content,
    })), [activeConvo?.messages, supportsChatImageInput, currentKnownModelInfo]);
  const incomingPromptPending = !activeId && !!incomingPrompt && !incomingPromptHandledRef.current;
  const toolsUnavailable = hasBrowserPromptContext(messages) || incomingPromptPending || draftFromBrowserPrompt;
  const webSearchEnabled = useMcp && modeSupportsMcp && !toolsUnavailable
    && selectedMcpServerIdSet.has(LEMONADE_MCP_SERVER_ID)
    && selectedMcpToolNameSet.has(WEB_SEARCH_TOOL_NAME);
  useEffect(() => {
    if (toolsUnavailable) setMcpPickerOpen(false);
  }, [toolsUnavailable]);

  // Covers typing, dictation, and any other draft update while the prompt waits.
  useEffect(() => {
    if (!incomingPromptPending) return;
    if (inputValue.trim()) saveBrowserPromptDraft(inputValue);
    else dismissIncomingPrompt();
  }, [dismissIncomingPrompt, incomingPromptPending, inputValue]);

  useFocusTrap(bottomSheetRef, mobileSheetOpen);

  useEffect(() => {
    if (isStreaming) {
      if (!wasStreamingRef.current) {
        setStreamStatus(t('Assistant is responding'));
        liveBufferRef.current = '';
        setLiveText('');
      }
      wasStreamingRef.current = true;
      return;
    }

    if (!wasStreamingRef.current) return;

    if (liveTimerRef.current) {
      clearTimeout(liveTimerRef.current);
      liveTimerRef.current = null;
    }

    setStreamStatus(t('Response complete'));
    wasStreamingRef.current = false;
  }, [isStreaming]);

  useEffect(() => {
    if (!isStreaming) {
      if (liveBufferRef.current.trim()) {
        setLiveText(liveBufferRef.current);
        liveBufferRef.current = '';
      }
      return;
    }

    liveBufferRef.current = streamingContent;
    if (liveTimerRef.current) clearTimeout(liveTimerRef.current);
    const hasBoundary = /[.!?\n]/.test(streamingContent.slice(-2));
    const delay = hasBoundary ? 100 : 400;
    liveTimerRef.current = setTimeout(() => {
      setLiveText(streamingContent);
    }, delay);
  }, [streamingContent, isStreaming]);

  useEffect(() => {
    return () => {
      if (liveTimerRef.current) clearTimeout(liveTimerRef.current);
    };
  }, []);

  useEffect(() => {
    if (!historyHydrated) return;
    if (persistHistory) {
      const saved = saveConversations(conversations);
      if (saved) {
        savedVersionsRef.current = new Map(conversations.map(c => [c.id, conversationVersion(c)]));
        pendingDeletionsRef.current = new Set();
      }
      setHistoryWriteFailed(!saved);
    }
    setHistoryPreferenceWriteFailed(!tryWriteChatHistoryPreference(persistHistory));
  }, [conversations, historyHydrated, persistHistory]);

  useEffect(() => {
    if (!historyHydrated) return;
    const ids = new Set(conversations.map(c => c.id));
    const previous = previousConversationIdsRef.current;
    previousConversationIdsRef.current = ids;
    // Only a successful full save may clear pending deletions.
    if (persistHistory) return;
    if (!previous) return;
    const deleted = new Set([...deletedConversationIds(previous, ids), ...pendingDeletionsRef.current]);
    if (deleted.size === 0) return;
    // Keep failed removals pending and tell the user when a deletion was not saved.
    const removed = removeSavedConversations(deleted);
    pendingDeletionsRef.current = removed ? new Set() : deleted;
    setHistoryWriteFailed(!removed);
  }, [conversations, historyHydrated, persistHistory]);

  const isUnsavedConversation = (c: Conversation) =>
    c.messages.length > 0 && savedVersionsRef.current.get(c.id) !== conversationVersion(c);
  const hasHistoryStorageError = historyWriteFailed || historyPreferenceWriteFailed;
  const hasUnsavedConversations = hasHistoryStorageError || (!persistHistory && conversations.some(isUnsavedConversation));

  const retryHistoryWrite = useCallback(() => {
    setHistoryPreferenceWriteFailed(!tryWriteChatHistoryPreference(persistHistory));
    if (persistHistory) {
      const saved = saveConversations(conversations);
      if (saved) {
        savedVersionsRef.current = new Map(conversations.map(c => [c.id, conversationVersion(c)]));
        pendingDeletionsRef.current = new Set();
      }
      setHistoryWriteFailed(!saved);
    } else {
      const deleted = pendingDeletionsRef.current;
      const removed = deleted.size === 0 || removeSavedConversations(deleted);
      if (removed) pendingDeletionsRef.current = new Set();
      setHistoryWriteFailed(!removed);
    }
  }, [conversations, persistHistory]);

  // The browser owns this dialog's wording, so it cannot say what is at stake.
  // The composer notice carries the explanation; this only catches the reflex refresh.
  useEffect(() => {
    if (!hasUnsavedConversations) return;
    const onBeforeUnload = (event: BeforeUnloadEvent) => {
      event.preventDefault();
      event.returnValue = '';
      return '';
    };
    window.addEventListener('beforeunload', onBeforeUnload);
    return () => window.removeEventListener('beforeunload', onBeforeUnload);
  }, [hasUnsavedConversations]);

  const handleEnableHistoryPersistence = useCallback(() => {
    saveChatHistoryPreference(true);
  }, []);

  // Persist active conversation id only after the initial stored value has been
  // hydrated, otherwise an empty cold-start state could overwrite it.
  useEffect(() => {
    if (!historyHydrated || !persistHistory ||
        (incomingPrompt && !incomingPromptHandledRef.current && !activeId)) return;

    saveActiveId(activeId);
  }, [activeId, historyHydrated, persistHistory, incomingPrompt]);
  // Active ID can point at stale/missing data after manual localStorage edits or migrations.
  useEffect(() => {
    if (activeId && !conversations.some(c => c.id === activeId)) {
      setActiveId(null);
      setFallbackModelOverride(null);
    }
  }, [activeId, conversations]);

  const handleThreadScroll = useCallback(() => {
    const thread = threadRef.current;
    if (!thread) return;
    // Only follow new output while the reader is still near the bottom.
    threadFollowBottomRef.current =
      thread.scrollHeight - thread.scrollTop - thread.clientHeight <= CHAT_SCROLL_BOTTOM_THRESHOLD_PX;
  }, []);

  const scrollToBottom = useCallback(() => {
    if (!threadFollowBottomRef.current) return;
    if (scrollRafRef.current) cancelAnimationFrame(scrollRafRef.current);
    scrollRafRef.current = requestAnimationFrame(() => {
      scrollRafRef.current = 0;
      if (!threadFollowBottomRef.current) return;
      const thread = threadRef.current;
      if (thread) thread.scrollTop = thread.scrollHeight;
    });
  }, []);

  // Opening another conversation always starts at its latest message.
  useEffect(() => {
    threadFollowBottomRef.current = true;
    scrollToBottom();
  }, [activeId, scrollToBottom]);

  useEffect(() => {
    scrollToBottom();
  }, [messages, streamingContent, streamingThinking, capabilityBusy, scrollToBottom]);

  useEffect(() => () => {
    if (scrollRafRef.current) cancelAnimationFrame(scrollRafRef.current);
  }, []);

  // Auto-scroll the thinking content box when sticky
  useEffect(() => {
    const el = thinkingContentRef.current;
    if (el && thinkingSticky.current) {
      el.scrollTop = el.scrollHeight;
    }
  }, [streamingThinking]);

  const handleThinkingScroll = useCallback(() => {
    const el = thinkingContentRef.current;
    if (!el) return;
    // "At bottom" = within 8px of the end
    const atBottom = el.scrollHeight - el.scrollTop - el.clientHeight < 8;
    thinkingSticky.current = atBottom;
  }, []);

  const handleNewChat = useCallback(() => {
    if (dismissIncomingPrompt()) setInputValue('');
    setShowLoadedOverview(true);
    setActiveId(null);
    setFallbackModelOverride(null);
    inputRef.current?.focus();
  }, [dismissIncomingPrompt]);

  // Each conversation answers with the model it was started on. Without this the
  // app-level selection leaks across conversations and an old thread silently
  // continues on whatever model was picked last.
  const applyConversationModel = useCallback((convoModel: string | undefined) => {
    const { override, select } = activateConversationModel(fallbackModelOverride, {
      model: convoModel,
      currentModel,
      loaded: !!convoModel && loadedModels.some(m => m.model_name.toLowerCase() === convoModel.toLowerCase()),
    });
    setFallbackModelOverride(override);
    if (select) onModelSelect(select);
  }, [currentModel, fallbackModelOverride, loadedModels, onModelSelect]);

  // Restoring the active conversation from storage sets activeId directly rather
  // than going through handleSelectConversation, so the model needs restoring too.
  // A model already loaded from the Models workspace is the newer, explicit pick.
  const startupModelRestoredRef = useRef(false);
  useEffect(() => {
    if (startupModelRestoredRef.current || !historyHydrated || !activeId) return;
    startupModelRestoredRef.current = true;
    if (composerFocusEpoch > 0) return;
    applyConversationModel(conversations.find(c => c.id === activeId)?.model?.name);
  }, [activeId, applyConversationModel, composerFocusEpoch, conversations, historyHydrated]);

  // composerFocusEpoch only advances when the Models workspace loads a model and
  // hands it to chat.
  useEffect(() => {
    if (composerFocusEpoch > 0) setFallbackModelOverride(null);
  }, [composerFocusEpoch]);

  const handleSelectConversation = useCallback((id: string) => {
    // The imported text must not follow the user into a conversation where tools may run.
    if (dismissIncomingPrompt()) setInputValue('');
    setActiveId(id);
    applyConversationModel(conversations.find(c => c.id === id)?.model?.name);
  }, [applyConversationModel, conversations, dismissIncomingPrompt]);

  const handleBranchConversation = useCallback((messageIndex: number) => {
    if (!activeConvo || isBusy) return;
    const branch = createConversationBranch(activeConvo, messageIndex, t);
    if (!branch) return;

    const source = activeConvo.messages[messageIndex];
    let resendImages: File[] = [];
    if (source.role === 'user' && source.imageIds?.length) {
      try {
        resendImages = imageRegistry.resolve(activeConvo.id, source.imageIds).map((image, index) =>
          new File([image.original], `image-${index + 1}`, { type: image.mimeType || image.original.type }));
      } catch {
        // Uploads from an earlier page session are gone; the text can still be resent.
      }
    }

    imageRegistry.forkConversation(
      activeConvo.id,
      branch.id,
      branch.messages.flatMap(message => message.imageMessageId ? [message.imageMessageId] : []),
    );
    const dismissedIncomingPrompt = dismissIncomingPrompt();
    if (source.role === 'user') {
      const isAudioPlaceholder = !!source.audioName && source.content === `Audio file: ${source.audioName}`;
      setInputValue(isAudioPlaceholder ? '' : source.content);
      setPendingImages([]);
      setPendingAudioFiles([]);
      setDraftFromBrowserPrompt(!!source.fromBrowserPrompt);
      setBranchDraft(resendImages.length > 0 ? {
        conversationId: branch.id,
        model: branch.model?.name,
        files: resendImages,
        imageEdit: source.model?.capability === 'image',
      } : null);
    } else if (dismissedIncomingPrompt) {
      setInputValue('');
    }
    setConversations(prev => [branch, ...prev]);
    setActiveId(branch.id);
    applyConversationModel(branch.model?.name);
    requestAnimationFrame(() => inputRef.current?.focus());
  }, [activeConvo, applyConversationModel, dismissIncomingPrompt, imageRegistry, isBusy, t]);

  // An explicit pick outranks a conversation-restored override, which would
  // otherwise keep winning and make the click look like it did nothing.
  const handleEmptyStateModelSelect = useCallback((model: string) => {
    setFallbackModelOverride(null);
    onModelSelect(model);
  }, [onModelSelect]);

  // A video job would keep the GPU busy for a conversation that no longer exists,
  // and so would one the chat lost track of, which only its Resume control still
  // reaches. The conversation is going away, so a failed cancel is not kept.
  const cancelConversationVideos = useCallback((id: string) => {
    videoAbortRef.current.get(id)?.abort();
    const retainedJobs = conversations.find(c => c.id === id)?.messages.flatMap(m => (m.videoJob ? [m.videoJob] : [])) || [];
    if (retainedJobs.length > 0) {
      void getApiClient().then(api => Promise.allSettled(retainedJobs.map(job => api.cancelVideoJob(job))));
    }
  }, [conversations]);

  const handleDeleteConversation = useCallback((id: string) => {
    streaming.stop(id);
    cancelConversationVideos(id);
    delete streamModelsRef.current[id];
    imageRegistry.clearConversation(id);
    setConversations(prev => prev.filter(c => c.id !== id));
    const wasActive = activeId === id;
    if (wasActive) setActiveId(null);
    setFallbackModelOverride(prev => releaseConversationModel(prev, wasActive));
  }, [activeId, cancelConversationVideos, streaming.stop]);


  const handleRailToggle = useCallback(() => {
    if (window.innerWidth <= 480) {
      setMobileSheetOpen(prev => !prev);
    } else {
      // Once the user touches History while logs are open, their choice wins;
      // closing logs must not undo it as an automatic layout adjustment.
      if (showInlineLogs) autoCollapsedRailForLogsRef.current = false;
      setRailExpanded(prev => !prev);
    }
  }, [showInlineLogs]);

  const handleToggleInlineLogs = useCallback(() => {
    if (showInlineLogs) {
      setShowInlineLogs(false);
      if (autoCollapsedRailForLogsRef.current) {
        autoCollapsedRailForLogsRef.current = false;
        setRailExpanded(true);
      }
      return;
    }

    // Give logs a real pane instead of covering chat. Reclaim the expanded
    // History width on open, while still letting the user immediately expand
    // History again if that is their preferred layout.
    const canShowDesktopRail = window.innerWidth > CHAT_MOBILE_BREAKPOINT;
    autoCollapsedRailForLogsRef.current = canShowDesktopRail && railExpanded;
    if (autoCollapsedRailForLogsRef.current) setRailExpanded(false);
    setShowInlineLogs(true);
  }, [railExpanded, showInlineLogs]);

  const closeMobileSheet = useCallback(() => {
    setMobileSheetOpen(false);
    sheetTriggerRef.current?.focus();
  }, []);


  // ESC closes mobile sheet
  useEffect(() => {
    if (!mobileSheetOpen) return;
    const handler = (e: KeyboardEvent) => {
      if (e.key === 'Escape') { closeMobileSheet(); }
    };
    document.addEventListener('keydown', handler);
    return () => document.removeEventListener('keydown', handler);
  }, [mobileSheetOpen, closeMobileSheet]);

  // Drag-to-close on the sheet handle
  useEffect(() => {
    if (!mobileSheetOpen) return;
    const handle = sheetHandleRef.current;
    if (!handle) return;
    let startY = 0;
    let deltaY = 0;
    let dragging = false;
    const sheetEl = handle.closest('.bottom-sheet') as HTMLElement | null;

    const onDown = (e: PointerEvent) => {
      dragging = true;
      startY = e.clientY;
      deltaY = 0;
      handle.setPointerCapture(e.pointerId);
    };
    const onMove = (e: PointerEvent) => {
      if (!dragging) return;
      deltaY = Math.max(0, e.clientY - startY);
      if (sheetEl) sheetEl.style.transform = `translateY(${deltaY}px)`;
    };
    const onUp = (e: PointerEvent) => {
      if (!dragging) return;
      dragging = false;
      handle.releasePointerCapture(e.pointerId);
      if (deltaY > 100) {
        closeMobileSheet();
      }
      if (sheetEl) sheetEl.style.transform = '';
    };
    handle.addEventListener('pointerdown', onDown);
    handle.addEventListener('pointermove', onMove);
    handle.addEventListener('pointerup', onUp);
    return () => {
      handle.removeEventListener('pointerdown', onDown);
      handle.removeEventListener('pointermove', onMove);
      handle.removeEventListener('pointerup', onUp);
    };
  }, [mobileSheetOpen, closeMobileSheet]);
  // --- End mobile bottom sheet logic ---

  const handleStop = useCallback(() => {
    if (!activeId) return;
    const videoController = videoAbortRef.current.get(activeId);
    if (videoController) {
      videoController.abort();
      return;
    }
    const model = streamModelsRef.current[activeId] || currentModelSnapshot;
    const partial = streaming.stop(activeId);
    delete streamModelsRef.current[activeId];
    if (partial) {
      updateConversation(activeId, c => ({
        ...c,
        messages: [...c.messages, {
          role: 'assistant' as const,
          content: partial.content,
          thinking: partial.thinking,
          model,
        }],
        updatedAt: Date.now(),
      }));
    }
  }, [activeId, currentModelSnapshot, streaming, updateConversation]);

  const appendLiveTranscript = useCallback((text: string) => {
    if (!currentModelSnapshot) return;
    const finalText = text.trim();
    if (!finalText) return;

    // For chat/omni/audio-chat models, microphone input becomes editable draft text
    // so the same selected model can be used for both chat and audio capture.
    if (modeSupportsChatCompletions) {
      setInputValue(prev => prev.trim()
        ? `${prev.trimEnd()}

${finalText}`
        : finalText);
      requestAnimationFrame(() => inputRef.current?.focus());
      return;
    }

    const modelSnapshot = currentModelSnapshot;
    const userMessage: Message = {
      role: 'user',
      content: 'Live microphone recording',
      audioName: 'Microphone',
      model: modelSnapshot,
    };
    const assistantMessage: Message = {
      role: 'assistant',
      content: finalText,
      model: modelSnapshot,
    };

    if (!activeId) {
      const newConvo: Conversation = {
        id: generateId(),
        title: t('Live microphone recording'),
        model: modelSnapshot,
        messages: [userMessage, assistantMessage],
        updatedAt: Date.now(),
        schemaVersion: STORAGE_VERSION,
      };
      setConversations(prev => [newConvo, ...prev]);
      setActiveId(newConvo.id);
      return;
    }

    updateConversation(activeId, c => ({
      ...c,
      messages: [...c.messages, userMessage, assistantMessage],
      model: modelSnapshot,
      title: c.messages.length === 0 ? t('Live microphone recording') : c.title,
      updatedAt: Date.now(),
    }));
  }, [activeId, currentModelSnapshot, modeSupportsChatCompletions, updateConversation]);

  const clearLiveMicState = useCallback(() => {
    setIsLiveRecording(false);
    setIsLiveConnected(false);
    setIsSpeaking(false);
    setAudioLevel(0);
    audioLevelRef.current = 0;
    isLiveRecordingRef.current = false;
  }, []);

  const handleMicStart = useCallback(async () => {
    if (!currentModel || !currentModelSnapshot || micPreparation !== null || isStreaming || capabilityBusy
      || (!supportsDictation && !supportsRealtimeAudio)) return;
    const sessionId = ++micSessionIdRef.current;
    if (liveFinalizeTimerRef.current) {
      window.clearTimeout(liveFinalizeTimerRef.current);
      liveFinalizeTimerRef.current = null;
      finishDictationRef.current = null;
      realtimeRef.current?.close();
      realtimeRef.current = null;
    }
    setLiveError(null);
    setLiveTranscript('');
    liveTranscriptRef.current = '';
    lastDictationTextRef.current = '';
    const dictating = supportsDictation;
    micSessionRef.current = dictating ? 'dictation' : 'transcription';
    if (dictating) onDictationStart(currentModel);
    setMicPreparation(dictating ? t('Preparing dictation...') : t('Connecting microphone…'));
    const isCurrent = () => sessionId === micSessionIdRef.current;
    const failDictation = () => {
      if (!dictating || !isCurrent() || micSessionRef.current !== 'dictation') return;
      // Keep committed draft text when the socket closes after Stop.
      if (liveFinalizeTimerRef.current !== null) return finishDictationRef.current?.();
      ++micSessionIdRef.current;
      micSessionRef.current = null;
      const handle = realtimeRef.current;
      realtimeRef.current = null;
      handle?.close();
      stopRecording();
      clearLiveMicState();
      onDictationEnd(true);
    };
    try {
      const api = await getApiClient();
      let transcriptionModel = currentModel;
      if (dictating) {
        // GUI2 behavior: use a separate Whisper/Moonshine model for dictation.
        // Never send realtime audio to an ordinary chat model.
        const [health, registry] = await Promise.all([
          api.health(),
          api.models(true).catch(() => ({ data: knownModelInfos })),
        ]);
        const choice = selectDictationModel(
          [...registry.data, ...knownModelInfos], health.all_models_loaded || loadedModels,
        );
        if (!choice) throw new Error('No realtime transcription model available. Install Whisper-Tiny or Moonshine in Models.');
        transcriptionModel = choice.name;
        if (!choice.alreadyLoaded) {
          if (!choice.downloaded) {
            setMicPreparation(t('Downloading {model} for dictation...', { model: choice.name }));
            await api.pullModel(choice.name);
          }
          setMicPreparation(t('Loading {model} for dictation...', { model: choice.name }));
          await api.loadModel(choice.name, undefined, choice.info);
          await Promise.resolve(onRefresh());
        }
      }
      const handle = await api.connectRealtimeTranscription(transcriptionModel, {
        onConnected: () => { if (isCurrent()) setIsLiveConnected(true); },
        onDisconnected: () => {
          // A failed primary socket may still close while the legacy port connects.
          if (!isCurrent() || !realtimeRef.current) return;
          setIsLiveConnected(false);
          if (dictating && liveFinalizeTimerRef.current === null) setLiveError(t('Realtime microphone disconnected.'));
          failDictation();
        },
        onError: message => { if (isCurrent()) { setLiveError(message); failDictation(); } },
        onSpeechEvent: event => { if (isCurrent()) handleLiveSpeechEvent(event); },
        onTranscription: (text, final) => { if (isCurrent()) handleLiveTranscription(text, final); },
      });
      if (!isCurrent()) { handle.close(); return; }
      if (!handle.isConnected()) throw new Error(t('Realtime microphone disconnected.'));
      realtimeRef.current = handle;
      isLiveRecordingRef.current = true;
      await startRecording();
      if (!isCurrent()) { stopRecording(); return; }
      if (!handle.isConnected()) throw new Error(t('Realtime microphone disconnected.'));
      setIsLiveRecording(true);
    } catch (err) {
      if (!isCurrent()) return;
      ++micSessionIdRef.current;
      micSessionRef.current = null;
      realtimeRef.current?.close();
      realtimeRef.current = null;
      stopRecording();
      clearLiveMicState();
      if (dictating) onDictationEnd(true);
      setLiveError(friendlyErrorMessage(err));
    } finally {
      if (isCurrent() || micSessionRef.current === null) setMicPreparation(null);
    }
  }, [
    capabilityBusy,
    clearLiveMicState,
    currentCapability,
    currentModel,
    currentModelSnapshot,
    handleLiveSpeechEvent,
    handleLiveTranscription,
    isStreaming,
    knownModelInfos,
    loadedModels,
    micPreparation,
    onRefresh,
    onDictationStart,
    onDictationEnd,
    startRecording,
    stopRecording,
    supportsDictation,
    supportsRealtimeAudio,
    t,
  ]);

  const handleMicStop = useCallback(() => {
    const sessionId = micSessionIdRef.current;
    stopRecording();
    const handle = realtimeRef.current;
    const dictating = micSessionRef.current === 'dictation';
    handle?.commitAudio();
    clearLiveMicState();

    // A final ASR segment may arrive well after Stop on slower CPUs.
    // Finish when the server sends it, with a bounded fallback for silence/errors.
    const finish = () => {
      if (sessionId !== micSessionIdRef.current) return;
      if (liveFinalizeTimerRef.current !== null) window.clearTimeout(liveFinalizeTimerRef.current);
      const finalText = liveTranscriptRef.current.trim();
      if (!dictating && finalText) appendLiveTranscript(finalText);
      if (dictating) requestAnimationFrame(() => inputRef.current?.focus());
      setLiveTranscript('');
      liveTranscriptRef.current = '';
      ++micSessionIdRef.current;
      micSessionRef.current = null;
      if (realtimeRef.current === handle) realtimeRef.current = null;
      finishDictationRef.current = null;
      handle?.close();
      liveFinalizeTimerRef.current = null;
      if (dictating) onDictationEnd();
    };
    if (dictating) finishDictationRef.current = finish;
    liveFinalizeTimerRef.current = window.setTimeout(finish, dictating ? 10000 : 1200);
  }, [appendLiveTranscript, clearLiveMicState, onDictationEnd, stopRecording]);

  useEffect(() => {
    return () => {
      ++micSessionIdRef.current;
      stopRecording();
      realtimeRef.current?.close();
      if (liveFinalizeTimerRef.current) window.clearTimeout(liveFinalizeTimerRef.current);
      if (micSessionRef.current === 'dictation') onDictationEnd();
      micSessionRef.current = null;
    };
  }, [onDictationEnd, stopRecording]);

  // A new clip and a resumed one share Stop, the status line, the result and
  // the handling of a job the chat loses track of.
  const followVideoJob = useCallback(async (
    convoId: string,
    model: ModelSnapshot,
    start: (control: VideoGenerationControl) => Promise<VideoGenerationResult>,
    knownJob?: VideoJobRef,
  ) => {
    const controller = new AbortController();
    videoAbortRef.current.set(convoId, controller);
    // Taken before the job starts so that a model picked while the clip runs
    // or while Stop is pending is not overwritten by the reload below.
    const selectionEpoch = modelSelectionEpochRef.current;
    let job = knownJob;
    try {
      const video = await start({
        signal: controller.signal,
        onStatus: record => setVideoJobStatus(prev => ({ ...prev, [convoId]: record.status })),
        onJob: created => { job = created; },
      });
      const seconds = Number(video.record.duration);
      appendAssistantMessage(convoId, {
        content: Number.isFinite(seconds) && seconds > 0
          ? t('Generated a {seconds} s video from your prompt.', { seconds: seconds.toFixed(1) })
          : t('Generated a video from your prompt.'),
        videoUrl: trackGeneratedMediaUrl(video.url),
        videoName: video.filename,
        model,
      });
    } catch (err) {
      if (recoverableVideoJobId(err) && job) {
        // Reloading now could race a backend that is still generating, so the
        // job is kept on the message for the user to resume instead.
        appendAssistantMessage(convoId, {
          content: isVideoJobStopUnconfirmed(err)
            ? t('The server did not confirm that the video stopped. It may still be generating; try again in a moment.')
            : err instanceof VideoJobDownloadError
              ? t('The video finished but could not be downloaded.')
              : t('Lost contact with the video job. It may still be running on the server.'),
          videoJob: job,
          model,
        });
        return;
      }
      if (!isVideoJobCanceled(err)) throw err;
      // Stopping a clip stops its backend, which unloads the model. Bring it
      // back so the next prompt stays in video mode instead of falling back
      // to whatever chat model is still loaded, unless the user has moved to
      // another conversation or model since.
      // The reload goes to the selected server, which is not the job's after a
      // connection change, and loading there could evict an unrelated model.
      const api = await getApiClient();
      const stillHere = () => activeIdRef.current === convoId
        && modelSelectionEpochRef.current === selectionEpoch
        && (!job || api.baseUrl === job.baseUrl);
      try {
        if (stillHere()) {
          await loadModelForChat(model.name, findModelInfoByName(knownModelInfos, model.name) || null, undefined, job?.baseUrl);
          await Promise.resolve(onRefresh());
          if (stillHere()) onModelSelect(model.name, { navigate: false });
        }
      } catch {
        // The stop itself succeeded; a failed reload only leaves the model unloaded.
      }
      appendAssistantMessage(convoId, { content: t('Video generation stopped.'), model });
    } finally {
      if (videoAbortRef.current.get(convoId) === controller) videoAbortRef.current.delete(convoId);
      setVideoJobStatus(prev => {
        if (!(convoId in prev)) return prev;
        const next = { ...prev };
        delete next[convoId];
        return next;
      });
    }
  }, [appendAssistantMessage, knownModelInfos, loadModelForChat, onModelSelect, onRefresh, trackGeneratedMediaUrl]);

  const runCapabilityRequest = useCallback(async (
    convoId: string,
    model: ModelSnapshot,
    text: string,
    audioFiles: File[],
    images: string[] = [],
    imageIds: string[] = [],
    messageId?: string,
  ) => {
    setCapabilityBusyConvoIds(prev => new Set(prev).add(convoId));
    try {
      const api = await getApiClient();
      if (model.capability === 'image') {
        if (!text) throw new Error(t('Image mode needs a text prompt.'));
        imageSettingsCommittedRef.current = true;
        const effectiveImageMode: ImageMode = images.length > 0 ? 'edit' : imageMode;
        const imageOptions: Record<string, unknown> = {
          ...(effectiveImageMode === 'generate' || imageSizeTouchedRef.current
            ? { size: `${imageSettings.width}x${imageSettings.height}` } : {}),
          steps: imageSettings.steps,
          cfg_scale: imageSettings.cfgScale,
          seed: imageSettings.seed === '' ? -1 : imageSettings.seed,
        };
        const sources = imageIds.length > 0
          ? imageRegistry.resolve(convoId, imageIds).map(image => image.original)
          : images.map(blobFromDataUrl);
        const resultImages = effectiveImageMode === 'edit'
          ? await api.imageEdit(model.name, text, sources, imageOptions)
          : await api.imageGeneration(model.name, text, imageOptions);
        const generatedImages = [...resultImages];
        const nameStem = effectiveImageMode === 'edit' ? `${model.name}-edit` : model.name;
        const generatedImageNames = resultImages.map((_, index) => `${nameStem}-${index + 1}.png`);
        let content = effectiveImageMode === 'edit'
          ? `Edited ${resultImages.length} image${resultImages.length === 1 ? '' : 's'} from your prompt.`
          : `Generated ${resultImages.length} image${resultImages.length === 1 ? '' : 's'} from your prompt.`;
        if (imageSettings.upscaleModel && resultImages[0]) {
          const upscaled = await api.imageUpscale(imageSettings.upscaleModel, resultImages[0]);
          generatedImages.push(upscaled);
          generatedImageNames.push(`${imageSettings.upscaleModel}-upscaled.png`);
          content = `${content} Added an upscaled version.`;
        }
        const registered = await imageRegistry.addOutputsBestEffort(
          convoId, resultImages, effectiveImageMode === 'edit' ? 'edited' : 'generated',
          effectiveImageMode === 'edit' ? imageIds : [], text, undefined, messageId,
        );
        const upscaledRegistration = generatedImages.length > resultImages.length
          ? await imageRegistry.addOutputsBestEffort(
            convoId, generatedImages.slice(resultImages.length), 'generated', [], text, undefined, messageId,
          ) : null;
        if (registered.warning || upscaledRegistration?.warning) {
          console.warn('[Chat images] Could not register generated image references:', registered.warning || upscaledRegistration?.warning);
          content += ` ${t('Image references are unavailable for one or more results.')}`;
        }
        appendAssistantMessage(convoId, {
          content,
          generatedImages,
          generatedImageNames,
          model,
        });
      } else if (model.capability === 'audio-generation') {
        if (!text) throw new Error(t('Audio generation needs a prompt.'));
        const isAceStepModel = String(model.recipe || '').toLowerCase().includes('acestep')
          || /ace[-_ ]?step/.test(String(model.name || '').toLowerCase());
        const audioOptions: Record<string, unknown> = {
          duration: audioGenerationSettings.duration,
          steps: audioGenerationSettings.steps,
          seed: audioGenerationSettings.seed === '' ? -1 : audioGenerationSettings.seed,
        };
        if (isAceStepModel) {
          const lyrics = audioGenerationSettings.lyrics.trim();
          if (lyrics) {
            audioOptions.lyrics = lyrics;
            audioOptions.vocal_language = audioGenerationSettings.vocalLanguage.trim() || 'en';
          }
        } else {
          audioOptions.cfg = audioGenerationSettings.cfg;
        }
        const isOpenMossSfxModel = String(model.recipe || '').toLowerCase().includes('openmoss')
          || /moss[-_ ]?soundeffect/i.test(String(model.name || ''));
        if (isOpenMossSfxModel) {
          audioOptions.sigma_shift = audioGenerationSettings.sigmaShift;
          const negativePrompt = audioGenerationSettings.negativePrompt.trim();
          if (negativePrompt) audioOptions.negative_prompt = negativePrompt;
          if (typeof audioOptions.seed !== 'number' || audioOptions.seed < 0) {
            audioOptions.seed = Math.floor(Math.random() * OPENMOSS_SFX_SEED_LIMIT);
          }
        }
        const audio = await api.audioGeneration(model.name, text, audioOptions);
        appendAssistantMessage(convoId, {
          content: isAceStepModel
            ? (audioGenerationSettings.lyrics.trim()
              ? t('Generated a vocal track from your prompt.')
              : t('Generated an instrumental track from your prompt.'))
            : t('Generated a sound effect from your prompt.'),
          audioUrl: trackGeneratedMediaUrl(audio.url),
          audioName: audio.filename,
          model,
        });
      } else if (model.capability === 'model3d') {
        let referenceImage = images[0] || '';
        let generatedReference: string[] | undefined;
        if (model3dSettings.sourceMode === 'text') {
          if (!text) throw new Error(t('Text-to-3D needs an object description.'));
          if (!model3dSettings.imageModel) throw new Error(t('Choose a downloaded image model for the text-to-3D reference step.'));
          const imageInfo = findModelInfoByName(knownModelInfos, model3dSettings.imageModel) || null;
          if (!loadedModels.some(item => item.model_name.toLowerCase() === model3dSettings.imageModel.toLowerCase())) {
            await loadModelForChat(model3dSettings.imageModel, imageInfo);
          }
          const references = await api.imageGeneration(
            model3dSettings.imageModel,
            `${text.trim()} -- ${MODEL3D_REFERENCE_PROMPT}`,
            { n: 1, size: '1024x1024' },
          );
          referenceImage = references[0];
          generatedReference = [referenceImage];
          await loadModelForChat(model.name, findModelInfoByName(knownModelInfos, model.name) || null);
        } else if (!referenceImage) {
          throw new Error(t('Image-to-3D needs one reference image.'));
        }
        const isTheNoiseMesh = String(model.recipe || findModelInfoByName(knownModelInfos, model.name)?.recipe || '').toLowerCase() === 'thenoise';
        const result = await api.model3dGeneration(model.name, referenceImage, {
          ...(isTheNoiseMesh
            ? {
                ...(model3dSettings.octreeResolution === '' ? {} : { octree_resolution: model3dSettings.octreeResolution }),
                ...(model3dSettings.triangles === '' ? {} : { triangles: model3dSettings.triangles }),
              }
            : { resolution: model3dSettings.resolution, bg_removal: model3dSettings.backgroundRemoval }),
          seed: model3dSettings.seed === '' ? -1 : model3dSettings.seed,
        });
        if (generatedReference?.length) {
          const registered = await imageRegistry.addOutputsBestEffort(
            convoId, generatedReference, 'generated', [], text, undefined, messageId,
          );
          if (registered.warning) console.warn('[Chat images] 3D reference registration failed:', registered.warning);
        }
        appendAssistantMessage(convoId, {
          content: model3dSettings.sourceMode === 'text'
            ? t('Rendered a reference image and reconstructed it as a 3D model.')
            : t('Reconstructed the reference image as a 3D model.'),
          generatedImages: generatedReference,
          generatedImageNames: generatedReference ? [`${model3dSettings.imageModel}-3d-reference.png`] : undefined,
          model3dUrl: trackGeneratedMediaUrl(result.url),
          model3dName: result.filename,
          model,
        });
      } else if (model.capability === 'tts') {
        if (!text) throw new Error(t('TTS mode needs text to speak.'));
        const directOptions = (await api.getModelOptions(model.name)).effective || {};
        let voice = ttsVoiceFromRecipeOptions(directOptions);
        const speechOptions: Record<string, unknown> = {};
        let content = 'Generated speech audio from your text.';

        if (isOpenMossTts) {
          Object.assign(speechOptions, openMossSpeechParams);
          voice = openMossSettings.voiceDescription.trim();
          if (openMossMode === 'describe') {
            if (!voice) throw new Error(t('Describe the voice you want before generating speech.'));
            const requestLabels = (findModelInfoByName(knownModelInfos, model.name)?.labels || [])
              .map(label => String(label).toLowerCase());
            const isVoiceDesignModel = requestLabels.includes('voice-design') || /voicegen/i.test(model.name);
            if (!isVoiceDesignModel) {
              speechOptions.voice_design_description = voice;
              voice = '';
            }
            content = t('Designed a voice from your description and generated speech with it.');
          } else if (openMossMode === 'clone') {
            const sample = audioFiles[0];
            if (!sample) throw new Error(t('Attach a WAV voice sample to clone.'));
            speechOptions.reference_wav_b64 = await wavVoiceSampleToBase64(sample);
            content = t('Generated speech using the attached voice sample.');
          }
        }

        const audio = await api.textToSpeech(model.name, text, voice, speechOptions);
        appendAssistantMessage(convoId, {
          content,
          audioUrl: trackGeneratedMediaUrl(audio.url),
          audioName: `${model.name}.wav`,
          model,
        });
      } else if (model.capability === 'video') {
        if (!text) throw new Error(t('Video mode needs a text prompt.'));
        // A field the user did not edit is left out so the server applies the
        // model's own default (Wan Turbo 4 steps, LTX 8) instead of the GUI's.
        const edited = videoSettingsEditedRef.current;
        const sent = (key: keyof VideoSettings) => edited.model === model.name && edited.fields.has(key);
        await followVideoJob(convoId, model, control => api.videoGeneration(model.name, text, {
          ...(sent('frames') ? { video_frames: videoSettings.frames } : {}),
          ...(sent('width') ? { width: videoSettings.width } : {}),
          ...(sent('height') ? { height: videoSettings.height } : {}),
          ...(sent('steps') ? { steps: videoSettings.steps } : {}),
          // -1 asks the server for a random seed; leaving it out gives a fixed one.
          seed: videoSettings.seed === '' ? -1 : videoSettings.seed,
        }, control));
      } else if (model.capability === 'audio') {
        const file = audioFiles[0];
        if (!file) throw new Error(t('Audio mode needs an audio file to transcribe.'));
        const transcript = await api.audioTranscription(model.name, file);
        appendAssistantMessage(convoId, {
          content: transcript,
          model,
        });
        void speakWithPinnedTts(transcript, 'assistant');
      } else {
        throw new Error(`${capabilityLabel(model.capability)} models cannot be used from the chat composer yet.`);
      }
      onRefresh();
    } catch (err) {
      appendAssistantMessage(convoId, {
        content: friendlyChatError(friendlyErrorMessage(err)),
        model,
        isError: true,
      });
    } finally {
      setCapabilityBusyConvoIds(prev => {
        if (!prev.has(convoId)) return prev;
        const next = new Set(prev);
        next.delete(convoId);
        return next;
      });
    }
  }, [
    appendAssistantMessage, audioGenerationSettings, followVideoJob, imageMode, imageSettings, videoSettings,
    isOpenMossTts, knownModelInfos, loadedModels, model3dSettings, onRefresh,
    loadModelForChat, openMossMode, openMossSettings, openMossSpeechParams,
    speakWithPinnedTts, trackGeneratedMediaUrl,
  ]);

  const handleResumeVideoJob = useCallback(async (convoId: string, job: VideoJobRef, model: ModelSnapshot) => {
    if (videoAbortRef.current.has(convoId)) return;
    updateConversation(convoId, c => ({
      ...c,
      messages: c.messages.map(m => (m.videoJob?.id === job.id ? { ...m, videoJob: undefined } : m)),
    }));
    setCapabilityBusyConvoIds(prev => new Set(prev).add(convoId));
    try {
      const api = await getApiClient();
      await followVideoJob(convoId, model, control => api.resumeVideoGeneration(job, control), job);
      onRefresh();
    } catch (err) {
      appendAssistantMessage(convoId, {
        content: friendlyChatError(friendlyErrorMessage(err)),
        model,
        isError: true,
      });
    } finally {
      setCapabilityBusyConvoIds(prev => {
        if (!prev.has(convoId)) return prev;
        const next = new Set(prev);
        next.delete(convoId);
        return next;
      });
    }
  }, [appendAssistantMessage, followVideoJob, onRefresh, updateConversation]);

  const startAssistantResponse = useCallback(async (
    convoId: string,
    modelSnapshot: ModelSnapshot,
    userMessage: Message,
    priorMessages: Message[],
    audioFiles: File[],
    appendUserToConversation: boolean,
    requestLoadedModels: LoadedModel[] = loadedModels,
  ) => {
    const api = await getApiClient();
    const text = userMessage.content.trim();
    const images = userMessage.images?.length ? [...userMessage.images] : undefined;
    const hasImages = !!images?.length;
    const allowTools = !hasBrowserPromptContext([...priorMessages, userMessage]);
    const collectionInfo = currentKnownModelInfo && isCollectionModel(currentKnownModelInfo) ? currentKnownModelInfo : null;

    if (appendUserToConversation) {
      updateConversation(convoId, c => ({
        ...c,
        messages: [...c.messages, userMessage],
        model: modelSnapshot,
        title: c.messages.length === 0 && !c.branchedFrom ? titleFromInput(text, hasImages, audioFiles) : c.title,
        updatedAt: Date.now(),
      }));
      void speakWithPinnedTts(text, 'user');
    }

    thinkingSticky.current = true;

    if (hasImages && modeSupportsChatCompletions && !collectionInfo && !supportsChatImageInput && !hasImageTools) {
      appendAssistantMessage(convoId, {
        content: friendlyChatError(t('The selected text model does not support image input. Choose a vision-capable model to send images.')),
        model: modelSnapshot,
        isError: true,
      });
      return;
    }

    if (!modeSupportsChatCompletions) {
      if (modelSnapshot.capability === 'audio' && audioFiles.length === 0) {
        appendAssistantMessage(convoId, {
          content: friendlyChatError(t('Retrying an audio transcription needs the original audio file. Please attach it again.')),
          model: modelSnapshot,
          isError: true,
        });
        return;
      }
      await runCapabilityRequest(convoId, modelSnapshot, text, audioFiles, images || [], userMessage.imageIds || [], userMessage.imageMessageId);
      return;
    }

    let requestModelName = currentModel || modelSnapshot.name;
    let requestText = text;
    let requestImages = images;
    let includeDirectAudioParts = canUseAudioInput && modeSupportsChatCompletions && audioFiles.length > 0;
    const chatTargetName = collectionInfo && allowTools
      ? getPrimaryChatComponent(collectionInfo, knownModelInfos) || requestModelName
      : requestModelName;
    const chatTargetInfo = findModelInfoByName(knownModelInfos, chatTargetName);
    const chatTargetLoaded = requestLoadedModels.find(item => item.model_name.toLowerCase() === chatTargetName.toLowerCase());
    const chatVisionModel = !isRouterRecipe(currentRecipe)
      && modelSupportsChatImageInput(chatTargetInfo, chatTargetLoaded) ? chatTargetName : undefined;

    let omniRuntime: ChatToolRuntime | null = null;
    if (collectionInfo && allowTools) {
      const { buildOmniToolRuntime } = await import(
        /* webpackChunkName: "omni-tools" */ '../tools/omniTools'
      );
      omniRuntime = buildOmniToolRuntime(collectionInfo, knownModelInfos, {
        attachedImages: images || [],
        attachedAudioFiles: audioFiles,
        previousImages: collectConversationImages(priorMessages),
        imageRegistry: imageRegistry,
        conversationId: convoId,
        messageId: userMessage.imageMessageId,
        chatVisionModel,
      });
    }

    if (collectionInfo) {
      const primaryChatComponent = getPrimaryChatComponent(collectionInfo, knownModelInfos);
      if (omniRuntime) {
        requestModelName = primaryChatComponent || requestModelName;
        requestImages = undefined;
        includeDirectAudioParts = false;

        const placeholders: string[] = [];
        if (hasImages) placeholders.push(...(images || []).map((_, i) => `[User provided image #${i + 1}]`));
        if (audioFiles.length > 0) placeholders.push(...audioFiles.slice(0, 1).map((file, i) => `[User provided audio file #${i + 1}: ${file.name}]`));
        if (placeholders.length > 0) {
          requestText = `${requestText || 'Please respond to the attached media.'}\n\n${placeholders.join('\n')}`.trim();
        }
      } else {
        const visionComponent = hasImages ? getVisionChatComponent(collectionInfo, knownModelInfos) : null;
        requestModelName = visionComponent || primaryChatComponent || requestModelName;
        requestImages = visionComponent ? images : undefined;
        includeDirectAudioParts = false;
        if (hasImages && !visionComponent) {
          requestText = `${requestText || 'Please respond to the attached image.'}\n\n[Omni collection note: no vision-capable component is configured for this custom/registry collection, so the image itself was not sent.]`.trim();
        }
        if (audioFiles.length > 0) {
          const transcriptionComponent = getAudioTranscriptionComponent(collectionInfo, knownModelInfos);
          if (transcriptionComponent) {
            try {
              const transcript = await api.audioTranscription(transcriptionComponent, audioFiles[0]);
              requestText = `${requestText || 'Please respond to this audio file.'}\n\nAudio transcript (${audioFiles[0].name}):\n${transcript}`.trim();
            } catch (err) {
              appendAssistantMessage(convoId, {
                content: friendlyChatError(friendlyErrorMessage(err)),
                model: modelSnapshot,
                isError: true,
              });
              return;
            }
          } else {
            requestText = `${requestText || 'Please respond to this audio file.'}\n\n[Omni collection note: no audio transcription component is configured for this collection.]`.trim();
          }
        }
      }
    }

    let selectedMcpRuntime: ChatToolRuntime | null = null;
    if (allowTools && useMcp && modeSupportsMcp) {
      try {
        const { buildSelectedMcpRuntime } = await import(
          /* webpackChunkName: "mcp-runtime" */ '../tools/mcpRuntime'
        );
        selectedMcpRuntime = await buildSelectedMcpRuntime(
          selectedMcpServerIds,
          {
            attachedImages: images || [],
            attachedAudioFiles: audioFiles,
            previousImages: collectConversationImages(priorMessages),
            imageRegistry: imageRegistry,
            conversationId: convoId,
            messageId: userMessage.imageMessageId,
            chatVisionModel,
            directInputImageIds: requestImages?.length ? userMessage.imageIds : [],
          },
          selectedMcpToolNames ?? undefined,
        );
      } catch (err) {
        // MCP availability must never dead-end the chat composer. Surface the
        // failure, switch MCP off for this chat, and continue the same request
        // as a normal model completion without tools.
        persistMcpEnabled(false);
        try { localStorage.setItem(scopedKey(MCP_ENABLED_KEY), 'false'); } catch { /* ignore */ }
        appendAssistantMessage(convoId, {
          content: friendlyChatError(`MCP setup failed and was switched off for this chat. Continuing without tools: ${friendlyErrorMessage(err)}`),
          model: modelSnapshot,
          isError: true,
        });
        selectedMcpRuntime = null;
      }
    }

    const activeToolRuntimes = [omniRuntime, selectedMcpRuntime].filter(
      (runtime): runtime is ChatToolRuntime => !!runtime && runtime.tools.length > 0,
    );
    let toolRuntime: ChatToolRuntime | null = activeToolRuntimes[0] || null;
    if (activeToolRuntimes.length > 1) {
      const { composeMcpRuntimes } = await import(
        /* webpackChunkName: "mcp-runtime" */ '../tools/mcpRuntime'
      );
      toolRuntime = composeMcpRuntimes(activeToolRuntimes);
    }

    // A text planner sees only image identities, never raw image bytes. A true VLM
    // retains the existing direct image-input path.
    const runtimeHasImageTools = Boolean(toolRuntime?.acceptsImageReferences);
    if (hasImages && !supportsChatImageInput) {
      // Do not forward an image to a text-only planner, including when tool
      // setup failed, tool use was disabled, or no image tool is selectable.
      requestImages = undefined;
      if (!runtimeHasImageTools) {
        appendAssistantMessage(convoId, {
          content: friendlyChatError('Image references require an enabled image tool or a vision-capable model.'),
          model: modelSnapshot,
          isError: true,
        });
        return;
      }
    }
    if (runtimeHasImageTools) {
      const index = imageRegistry.listForPlanner(convoId, userMessage.imageMessageId);
      if (index) requestText = `${requestText || 'Please work with the available images.'}

${index}`;
    }

    // Build chat history from the conversation's messages before this user prompt.
    // Do not feed prior friendly UI error messages or generated media artifacts back as assistant context.
    const chatMessages: ChatMessage[] = [];

    const systemPrompts: string[] = [];
    if (toolRuntime?.systemPrompt) systemPrompts.push(toolRuntime.systemPrompt);

    if (systemPrompts.length > 0) {
      chatMessages.push({ role: 'system' as const, content: systemPrompts.join('\n\n') });
    }

    const historyMessages = priorMessages.filter(m => {
      if (m.role === 'assistant' && !isPersistableAssistantMessage(m)) return false;
      if (m.generatedImages?.length || m.audioUrl || m.model3dUrl || m.videoUrl) return false;
      return true;
    });

    chatMessages.push(...historyMessages.map(m => {
      if (m.images?.length && supportsChatImageInput && !omniRuntime) {
        return {
          role: m.role,
          content: [
            { type: 'text' as const, text: m.content },
            ...m.images.map(url => ({ type: 'image_url' as const, image_url: { url } })),
          ],
        };
      }
      return { role: m.role, content: m.content };
    }));

    // Add the user message being sent or retried.
    if (requestImages?.length || includeDirectAudioParts) {
      const audioParts = includeDirectAudioParts
        ? await Promise.all(audioFiles.slice(0, 1).map(audioToInputAudio))
        : [];
      chatMessages.push({
        role: 'user' as const,
        content: [
          { type: 'text' as const, text: requestText || (audioFiles[0] ? `Please respond to this audio file: ${audioFiles[0].name}` : '') },
          ...(requestImages || []).map(url => ({ type: 'image_url' as const, image_url: { url } })),
          ...audioParts,
        ],
      });
    } else {
      chatMessages.push({ role: 'user' as const, content: requestText });
    }

    streamModelsRef.current[convoId] = modelSnapshot;
    // Resolve the original preference using fresh preparation metadata and
    // the actual request target, which may be a different collection component.
    const requestThinkingMode = resolveChatThinkingMode(
      thinkingPreference, chatThinkingModesForModel(requestModelName, requestLoadedModels),
    );
    await streaming.send(convoId, requestModelName, chatMessages, toolRuntime, requestThinkingMode);
  }, [
    appendAssistantMessage,
    currentCapability,
    currentKnownModelInfo,
    imageMode,
    currentModel,
    knownModelInfos,
    loadedModels,
    modeSupportsChatCompletions,
    modeSupportsMcp,
    canUseAudioInput,
    persistMcpEnabled,
    selectedMcpServerIds,
    selectedMcpToolNames,
    hasImageTools,
    supportsChatImageInput,
    thinkingPreference,
    runCapabilityRequest,
    speakWithPinnedTts,
    streaming,
    updateConversation,
    useMcp,
  ]);

  const handleSend = async (overrideText?: string, fromBrowserPrompt = false) => {
    const text = (overrideText ?? inputValue).trim();
    const isExternalPrompt = captureBrowserDraftSend(overrideText, fromBrowserPrompt, incomingPrompt, incomingPromptHandledRef.current);
    const audioFiles = [...pendingAudioFiles];
    const hasImages = pendingImages.length > 0;
    const canSubmitContent = currentCapability === 'audio' && !modeSupportsChatCompletions
      ? audioFiles.length > 0
      : currentCapability === 'image'
        ? (imageMode === 'edit' ? (!!text && hasImages) : !!text)
        : currentCapability === 'audio-generation' || currentCapability === 'video'
          ? !!text
          : currentCapability === 'model3d'
            ? (model3dSettings.sourceMode === 'image' ? hasImages : (!!text && !!model3dSettings.imageModel))
            : currentCapability === 'tts'
              ? (!!text && !openMossDescribeUnavailable && !openMossCloneUnavailable)
              : (!!text || hasImages || (canUseAudioInput && audioFiles.length > 0));
    if (!canSubmitContent || isBusy || !currentModelSnapshot || branchDraft) return;
    if (hasImages && currentCapability === 'chat' && !supportsChatImageInput
      && (isExternalPrompt || draftFromBrowserPrompt || hasBrowserPromptContext(conversations.find(c => c.id === activeId)?.messages || []))) {
      setImageAttachmentError(t('The selected text model does not support image input. Choose a vision-capable model to send images.'));
      return;
    }
    if (isExternalPrompt) {
      incomingPromptHandledRef.current = true;
      saveBrowserPromptDraft('');
    }

    // Sending a new message explicitly resumes following the latest reply.
    threadFollowBottomRef.current = true;
    let convoId = isExternalPrompt ? null : activeId;
    const isNewConvo = !convoId;
    const initialSnapshot = currentModelSnapshot;
    const currentMessages = (conversations.find(c => c.id === convoId)?.messages || []);
    if (!convoId) convoId = generateId();
    const imageMessageId = generateId();
    let imageIds: string[] | undefined;
    try {
      if (hasImages) imageIds = imageRegistry.addUploads(convoId, pendingImages.map(image => image.original), imageMessageId!);
    } catch (error) {
      setImageAttachmentError(friendlyErrorMessage(error));
      return;
    }
    const userMessage: Message = {
      role: 'user',
      content: text || (audioFiles[0] ? `Audio file: ${audioFiles[0].name}` : ''),
      images: hasImages ? pendingImages.map(image => image.preview) : undefined,
      imageIds,
      imageMessageId,
      audioName: audioFiles[0]?.name,
      model: initialSnapshot,
      fromBrowserPrompt: isExternalPrompt || draftFromBrowserPrompt || undefined,
    };

    if (isNewConvo) {
      const newConvo: Conversation = {
        id: convoId,
        title: titleFromInput(text, hasImages, audioFiles),
        model: initialSnapshot,
        messages: [userMessage],
        updatedAt: Date.now(),
        schemaVersion: STORAGE_VERSION,
      };
      setConversations(prev => [newConvo, ...prev]);
      setActiveId(convoId);
    } else {
      updateConversation(convoId, conversation => ({
        ...conversation,
        messages: [...conversation.messages, userMessage],
        model: initialSnapshot,
        title: conversation.messages.length === 0 && !conversation.branchedFrom ? titleFromInput(text, hasImages, audioFiles) : conversation.title,
        updatedAt: Date.now(),
      }));
    }

    if (overrideText === undefined) setInputValue('');
    setPendingImages([]);
    setPendingAudioFiles([]);
    if (!isExternalPrompt) void speakWithPinnedTts(text, 'user');

    if (connectionStatus !== 'connected') {
      appendAssistantMessage(convoId, {
        content: friendlyChatError('Lemonade Server is not connected. Reconnect the server, then retry this message.'),
        model: initialSnapshot,
        isError: true,
      });
      requestAnimationFrame(() => inputRef.current?.focus());
      return;
    }

    try {
      const { snapshot: preparedSnapshot, loadedModels: preparedLoadedModels } =
        await ensureChatModelReady(currentModel, currentKnownModelInfo, convoId);
      updateConversation(convoId, conversation => ({
        ...conversation,
        model: preparedSnapshot,
        messages: conversation.messages.map((message, index) => (
          index === conversation.messages.length - 1 && message.role === 'user'
            ? { ...message, model: preparedSnapshot }
            : message
        )),
        updatedAt: Date.now(),
      }));
      clearModelPreparation(convoId);
      await startAssistantResponse(
        convoId,
        preparedSnapshot,
        { ...userMessage, model: preparedSnapshot },
        currentMessages,
        audioFiles,
        false,
        preparedLoadedModels,
      );
    } catch (error) {
      const errorMessage = friendlyErrorMessage(error);
      appendAssistantMessage(convoId, {
        content: isRouterModelInfo(initialSnapshot as any) ? friendlyRouterChatError(errorMessage) : friendlyChatError(errorMessage),
        model: initialSnapshot,
        isError: true,
      });
    } finally {
      clearModelPreparation(convoId);
      requestAnimationFrame(() => inputRef.current?.focus());
    }
  };

  const handleRetryAssistant = useCallback(async (messageIndex: number) => {
    if (!activeId || isBusy) return;
    if (connectionStatus !== 'connected' || !currentModel || !currentModelSnapshot) return;
    const convo = conversations.find(c => c.id === activeId);
    if (!convo || convo.messages[messageIndex]?.role !== 'assistant') return;

    threadFollowBottomRef.current = true;
    let userIndex = messageIndex - 1;
    while (userIndex >= 0 && convo.messages[userIndex].role !== 'user') userIndex--;
    if (userIndex < 0) return;

    if (holdsVideoJob(convo.messages, userIndex + 1)) return;

    const originalUserMessage = convo.messages[userIndex];
    if (originalUserMessage.audioName) {
      appendAssistantMessage(activeId, {
        content: friendlyChatError(t('Retrying a request with an audio attachment needs the original file. Please attach it again.')),
        model: currentModelSnapshot,
        isError: true,
      });
      return;
    }

    // Restored history has no turn IDs; outputs of an untagged turn would be
    // dropped by later restarts and branches.
    const restartUserMessage: Message = {
      ...originalUserMessage,
      imageMessageId: originalUserMessage.imageMessageId ?? generateId(),
    };
    const trimmedMessages = [...convo.messages.slice(0, userIndex), restartUserMessage];
    imageRegistry.pruneForRestart(
      activeId,
      trimmedMessages.flatMap(message => message.imageMessageId ? [message.imageMessageId] : []),
      restartUserMessage.imageMessageId,
    );
    setConversations(prev => prev.map(c => c.id === activeId ? {
      ...c,
      messages: trimmedMessages,
      updatedAt: Date.now(),
    } : c));

    await startAssistantResponse(
      activeId,
      currentModelSnapshot,
      { ...restartUserMessage, model: currentModelSnapshot },
      trimmedMessages.slice(0, -1),
      [],
      false,
    );
  }, [activeId, appendAssistantMessage, connectionStatus, conversations, currentModel, currentModelSnapshot, isBusy, startAssistantResponse]);

  const handleSpeakAssistantMessage = useCallback((text: string) => {
    void speakWithPinnedTts(text, 'assistant', true);
  }, [speakWithPinnedTts]);

  const canReadAssistantMessages = Boolean(ttsPlaybackSettings.modelName);

  const handleEditUserMessage = useCallback(async (messageIndex: number, revisedContent: string) => {
    const text = revisedContent.trim();
    if (!text || !activeId || isBusy) return;
    if (connectionStatus !== 'connected' || !currentModel || !currentModelSnapshot) return;
    const convo = conversations.find(c => c.id === activeId);
    if (!convo || convo.messages[messageIndex]?.role !== 'user') return;
    if (holdsVideoJob(convo.messages, messageIndex)) return;

    threadFollowBottomRef.current = true;
    const originalMessage = convo.messages[messageIndex];
    const priorMessages = convo.messages.slice(0, messageIndex);
    const editedUserMessage: Message = {
      ...originalMessage,
      imageMessageId: originalMessage.imageMessageId ?? generateId(),
      content: text,
      model: currentModelSnapshot,
    };

    imageRegistry.pruneForRestart(
      activeId,
      [...priorMessages, editedUserMessage].flatMap(message => message.imageMessageId ? [message.imageMessageId] : []),
      editedUserMessage.imageMessageId,
    );
    setConversations(prev => prev.map(c => c.id === activeId ? {
      ...c,
      messages: [...priorMessages, editedUserMessage],
      model: currentModelSnapshot,
      title: messageIndex !== 0 ? c.title
        : c.branchedFrom ? branchTitle(titleFromInput(text, !!editedUserMessage.images?.length), t)
          : titleFromInput(text, !!editedUserMessage.images?.length),
      updatedAt: Date.now(),
    } : c));

    await startAssistantResponse(
      activeId,
      currentModelSnapshot,
      editedUserMessage,
      priorMessages,
      [],
      false,
    );
  }, [activeId, connectionStatus, conversations, currentModel, currentModelSnapshot, isBusy, startAssistantResponse, t]);

  // Keep option-button callbacks stable across unrelated Chat state updates. This
  // lets memoized completed Markdown messages retain their DOM and selection.
  handleSendRef.current = handleSend;

  useEffect(() => {
    if (!isVisible || activeId || !incomingPrompt || incomingPromptHandledRef.current || !historyHydrated
        || connectionStatus !== 'connected' || !currentModelSnapshot
        || !modeSupportsChatCompletions || !currentLoadedModel || isBusy) return;

    setShowLoadedOverview(false);
    void handleSendRef.current(undefined, true);
  }, [isVisible, activeId, incomingPrompt, historyHydrated, connectionStatus, currentModelSnapshot, modeSupportsChatCompletions, currentLoadedModel, isBusy]);

  const handleKeyDown = (e: React.KeyboardEvent) => {
    if (e.key === 'Enter' && !e.shiftKey) {
      e.preventDefault();
      handleSend();
    }
  };

  // ── Attachment handling ────────────────────────────────────

  const toolsDisabledByBrowserContext = Boolean(incomingPrompt && !incomingPromptHandledRef.current)
    || draftFromBrowserPrompt || hasBrowserPromptContext(conversations.find(c => c.id === activeId)?.messages || []);
  const acceptsImageAttachments = supportsChatImageInput || (hasImageTools && !toolsDisabledByBrowserContext)
    || (currentCapability === 'image' && imageMode === 'edit')
    || (currentCapability === 'model3d' && model3dSettings.sourceMode === 'image');
  const acceptsAudioAttachments = canUseAudioInput
    || (isOpenMossTts && openMossMode === 'clone');

  const addAttachments = useCallback(async (files: File[], isCurrent: () => boolean = () => true) => {
    if (isOpenMossTts && openMossMode === 'clone') {
      const wav = files.find(file => file.type.toLowerCase().includes('wav') || file.name.toLowerCase().endsWith('.wav'));
      if (wav) setPendingAudioFiles([wav]);
      return;
    }

    if (canUseAudioInput) {
      const audioFiles = files.filter(f => f.type.startsWith('audio/'));
      if (audioFiles.length > 0) {
        setPendingAudioFiles(audioFiles.slice(0, 1));
        if (currentCapability === 'audio' && !modeSupportsChatCompletions) return;
      }
    }

    const imageFiles = files.filter(f => f.type.startsWith('image/'));
    if (imageFiles.length === 0) return;
    if (!acceptsImageAttachments) return;
    if (imageFiles.some(file => file.size === 0 || file.size > 64 * 1024 * 1024)) {
      setImageAttachmentError(t('Each image must be nonempty and at most 64 MiB.'));
      return;
    }
    setImageAttachmentError('');
    if (currentCapability === 'image' && imageMode !== 'edit') return;
    if (currentCapability === 'model3d' && model3dSettings.sourceMode !== 'image') return;

    if (currentCapability === 'model3d') {
      const source = imageFiles.find(file => {
        const mime = file.type.toLowerCase();
        const name = file.name.toLowerCase();
        return ['image/png', 'image/jpeg', 'image/bmp', 'image/gif'].includes(mime)
          || /\.(png|jpe?g|bmp|gif)$/.test(name);
      });
      if (!source) return;
      // TRELLIS accepts these source formats directly. Preserve alpha and the
      // original pixels instead of routing the reference through the generic
      // chat attachment JPEG compressor.
      const preview = await blobToDataUrl(source);
      if (isCurrent()) setPendingImages([{ preview, original: source }]);
      return;
    }

    const remaining = MAX_IMAGES - pendingImages.length;
    const toProcess = imageFiles.slice(0, remaining);
    try {
      if (currentCapability === 'image' && imageMode === 'edit') {
        await imageRegistry.validateUploadBytes(toProcess);
        if (!isCurrent()) return;
      }
      const encoded = await Promise.all(toProcess.map(async original => ({
        // JPEG thumbnails lose transparency and detail in image-edit previews.
        preview: currentCapability === 'image' && imageMode === 'edit'
          ? createImageEditPreview(original)
          : await imageToBase64(original),
        original,
      })));
      if (isCurrent()) setPendingImages(prev => [...prev, ...encoded].slice(0, MAX_IMAGES));
    } catch {
      if (isCurrent()) setImageAttachmentError(t('Could not preview the image. Use a browser-supported PNG, JPEG or WebP image.'));
    }
  }, [
    acceptsImageAttachments, canUseAudioInput, currentCapability, imageMode, isOpenMossTts,
    modeSupportsChatCompletions, model3dSettings.sourceMode,
    openMossMode, pendingImages.length, t, createImageEditPreview,
  ]);

  // Invalidate only when the draft or its conversation changes, not when
  // addAttachments changes identity during the restore (e.g. pendingImages).
  useEffect(() => () => { branchRestoreTokenRef.current = null; }, [activeId, branchDraft]);

  // Declared after the model-switch effects so that, in the render where the
  // branch's model becomes current, these attachments are applied after the
  // reset that switch performs.
  useEffect(() => {
    if (!branchDraft) return;
    if (activeId !== branchDraft.conversationId) {
      setBranchDraft(current => current === branchDraft ? null : current);
      return;
    }
    if (branchDraft.model && currentModel !== branchDraft.model) return;
    if (branchRestoreTokenRef.current) return;
    const token = {};
    branchRestoreTokenRef.current = token;
    const isCurrent = () => branchRestoreTokenRef.current === token
      && activeIdRef.current === branchDraft.conversationId;
    if (branchDraft.imageEdit) {
      setBranchDraft(null);
      if (!supportsImageEdit) return;
      setImageMode('edit');
      setPendingImages(branchDraft.files.slice(0, MAX_IMAGES)
        .map(file => ({ preview: createImageEditPreview(file), original: file })));
      return;
    }
    void addAttachments(branchDraft.files, isCurrent).catch(() => {
      if (isCurrent()) setImageAttachmentError(t('Could not preview the image. Use a browser-supported PNG, JPEG or WebP image.'));
    }).finally(() => {
      if (isCurrent()) setBranchDraft(current => current === branchDraft ? null : current);
    });
  }, [activeId, addAttachments, branchDraft, createImageEditPreview, currentModel, supportsImageEdit, t]);

  useEffect(() => {
    if (!branchDraft && !inputValue && pendingImages.length === 0) setDraftFromBrowserPrompt(false);
  }, [branchDraft, inputValue, pendingImages.length]);

  const handlePaste = useCallback((e: React.ClipboardEvent) => {
    const items = e.clipboardData?.items;
    if (!items) return;
    const files: File[] = [];
    for (let i = 0; i < items.length; i++) {
      const item = items[i];
      if ((acceptsImageAttachments && item.type.startsWith('image/'))
        || (acceptsAudioAttachments && item.type.startsWith('audio/'))) {
        const file = item.getAsFile();
        if (file) files.push(file);
      }
    }
    if (files.length > 0) {
      e.preventDefault();
      addAttachments(files);
    }
  }, [acceptsAudioAttachments, acceptsImageAttachments, addAttachments]);

  const handleDrop = useCallback((e: React.DragEvent) => {
    e.preventDefault();
    e.stopPropagation();
    const files = Array.from(e.dataTransfer.files);
    addAttachments(files);
  }, [addAttachments]);

  const handleDragOver = useCallback((e: React.DragEvent) => {
    e.preventDefault();
    e.stopPropagation();
  }, []);

  const handleFileSelect = useCallback((e: React.ChangeEvent<HTMLInputElement>) => {
    const files = Array.from(e.target.files || []);
    addAttachments(files);
    e.target.value = '';
  }, [addAttachments]);

  const removeImage = useCallback((index: number) => {
    setPendingImages(prev => prev.filter((_, i) => i !== index));
  }, []);

  const removeAudio = useCallback(() => {
    setPendingAudioFiles([]);
  }, []);

  useEffect(() => {
    const onPreferenceChange = (event: Event) => {
      setPersistHistory((event as CustomEvent<boolean>).detail);
    };
    window.addEventListener(CHAT_HISTORY_PREFERENCE_EVENT, onPreferenceChange);
    return () => window.removeEventListener(CHAT_HISTORY_PREFERENCE_EVENT, onPreferenceChange);
  }, []);

  // The shared row already stops the click from selecting the row.
  const handleModelPickerUnload = useCallback(async (modelName: string) => {
    if (modelPickerUnloading) return;
    setModelPickerUnloading(modelName);
    try {
      const api = await getApiClient();
      await api.unloadModel(modelName);
      await Promise.resolve(onRefresh());
      setUnloadAnnouncement(`${modelName} unloaded`);
    } finally {
      setModelPickerUnloading(null);
    }
  }, [modelPickerUnloading, onRefresh]);

  const handleLoadedCardUnload = useCallback((modelName: string) => {
    if (modelPickerUnloading) return;
    setModelPickerUnloading(modelName);
    void (async () => {
      try {
        const api = await getApiClient();
        await api.unloadModel(modelName);
        await Promise.resolve(onRefresh());
        setUnloadAnnouncement(`${modelName} unloaded`);
      } finally {
        setModelPickerUnloading(null);
      }
    })();
  }, [modelPickerUnloading, onRefresh]);

  const handleModelPickerSelect = useCallback(async (option: ModelPickerOption): Promise<boolean> => {
    if (option.loaded) {
      setFallbackModelOverride(null);
      onModelSelect(option.name);
      setModelPickerOpen(false);
      setModelPickerQuery('');
      return true;
    }

    if (option.deferredUntilSend) {
      const configuredDefault = lemonadeDefaultModel(option.name);
      setFallbackModelOverride(option.name);
      if (configuredDefault) {
        const preferred = savePreferredDefaultModelName(configuredDefault.name);
        setPreferredDefaultModelName(preferred);
      }
      onModelSelect(option.name);
      setModelPickerError(null);
      setModelPickerOpen(false);
      setModelPickerQuery('');
      return true;
    }

    if (connectionStatus !== 'connected' || modelPickerLoading) return false;
    const { downloadStore } = await getDownloadStoreModule();
    if (activeDownloadForModel(downloadStore.snapshot(), option.name)) {
      setModelPickerError(`${option.name} is still downloading. Wait for the download to finish before loading it.`);
      return false;
    }
    setModelPickerError(null);
    setModelPickerLoading(option.name);
    setFallbackModelOverride(option.name);
    onModelSelect(option.name);
    try {
      await loadModelForChat(option.name, option.info || null);
      await Promise.resolve(onRefresh());
      setFallbackModelOverride(null);
      onModelSelect(option.name);
      setModelPickerOpen(false);
      setModelPickerQuery('');
      return true;
    } catch (err) {
      setFallbackModelOverride(null);
      if (currentModel) onModelSelect(currentModel);
      setModelPickerError(friendlyErrorMessage(err));
      setModelPickerOpen(true);
      return false;
    } finally {
      setModelPickerLoading(null);
    }
  }, [connectionStatus, currentModel, loadModelForChat, modelPickerLoading, onModelSelect, onRefresh]);

  const loadHostModels = useCallback((hostId: string) => {
    if (modelPickerHostsRequested.current.has(hostId)) return;
    modelPickerHostsRequested.current.add(hostId);
    setModelPickerHostModels(current => ({ ...current, [hostId]: {} }));
    const attempt = (count: number) => {
      // The model list says what is downloaded; only the health report says what is loaded.
      // Both are inference-family routes, so every role sees them.
      const loadedOnHost = nexusHostRequest<{ all_models_loaded?: { model_name?: string }[] }>(hostId, LEMONADE_API_ROUTES.health)
        .then(health => new Set((health?.all_models_loaded || []).map(model => String(model?.model_name || '').toLowerCase()).filter(Boolean)))
        .catch(() => new Set<string>());
      Promise.all([nexusHostRequest<ModelsData>(hostId, LEMONADE_API_ROUTES.models), loadedOnHost]).then(([data, loadedNames]) => {
        const models = (Array.isArray(data?.data) ? data.data : []).flatMap((info): HostModel[] => {
          const name = modelInfoName(info);
          if (!name || capabilityFromModelInfo(info) !== 'chat' || !modelIsDownloaded(info)) return [];
          return [{ name, recipe: typeof info.recipe === 'string' ? info.recipe : undefined, loaded: loadedNames.has(name.toLowerCase()), info }];
        });
        setModelPickerHostModels(current => ({ ...current, [hostId]: { models } }));
      }).catch(error => {
        const delay = HOST_MODEL_RETRY_MS[count];
        if (delay === undefined || !nexusHostErrorRetryable(error)) {
          setModelPickerHostModels(current => ({ ...current, [hostId]: { error: friendlyErrorMessage(error) } }));
          return;
        }
        setModelPickerHostModels(current => ({ ...current, [hostId]: { connecting: true } }));
        modelPickerHostTimers.current.set(hostId, setTimeout(() => {
          modelPickerHostTimers.current.delete(hostId);
          attempt(count + 1);
        }, delay));
      });
    };
    attempt(0);
  }, []);
  const reloadHostModels = useCallback((hostId: string) => {
    const timer = modelPickerHostTimers.current.get(hostId);
    if (timer) { clearTimeout(timer); modelPickerHostTimers.current.delete(hostId); }
    modelPickerHostsRequested.current.delete(hostId);
    loadHostModels(hostId);
  }, [loadHostModels]);

  const toggleModelPickerHost = useCallback((hostId: string) => {
    setModelPickerExpandedHosts(current => current.includes(hostId) ? current.filter(id => id !== hostId) : [...current, hostId]);
    if (hostId !== chatHostId && !unavailableHosts.has(hostId)) loadHostModels(hostId);
  }, [chatHostId, loadHostModels, unavailableHosts]);

  // The serving host leads so the selected model is the first entry instead of
  // sitting below this device's own list.
  const modelPickerHostIds = useMemo(() => {
    const hosts = [NEXUS_LOCAL_HOST, ...chatHosts.map(device => device.node_id)];
    return hosts.includes(chatHostId) ? [chatHostId, ...hosts.filter(hostId => hostId !== chatHostId)] : hosts;
  }, [chatHosts, chatHostId]);
  const modelPickerUnavailableBefore = useRef(new Set<string>());
  useEffect(() => {
    const before = modelPickerUnavailableBefore.current;
    modelPickerUnavailableBefore.current = new Set(unavailableHosts.keys());
    if (!modelPickerOpen) return;
    modelPickerHostIds.forEach(hostId => {
      if (hostId === chatHostId || unavailableHosts.has(hostId)) return;
      if (before.has(hostId) && modelPickerHostsRequested.current.has(hostId)) reloadHostModels(hostId);
      else loadHostModels(hostId);
    });
  }, [chatHostId, loadHostModels, modelPickerHostIds, modelPickerOpen, reloadHostModels, unavailableHosts]);
  useEffect(() => {
    if (!modelPickerOpen) return undefined;
    const timers = modelPickerHostTimers.current;
    const requested = modelPickerHostsRequested.current;
    return () => {
      timers.forEach(clearTimeout);
      timers.clear();
      requested.clear();
    };
  }, [modelPickerOpen]);

  const handleHostModelSelect = useCallback(async (hostId: string, model: HostModel) => {
    if (modelPickerSwitching || modelPickerLoading) return;
    const previousHostId = chatHostId;
    setModelPickerError(null);
    setModelPickerSwitching(hostId);
    try {
      await selectNexusLemonadeServer(hostId);
      await Promise.resolve(onRefresh());
    } catch (err) {
      setModelPickerError(friendlyErrorMessage(err));
      return;
    } finally {
      setModelPickerSwitching(null);
    }
    const selected = await handleModelPickerSelect({
      name: model.name, capability: 'chat', recipe: model.recipe, loaded: model.loaded, downloaded: true,
      audioInput: false, info: model.info, detail: model.loaded ? t('Loaded') : '',
    });
    if (selected || previousHostId === hostId) return;
    setModelPickerSwitching(previousHostId);
    try {
      await selectNexusLemonadeServer(previousHostId);
      await Promise.resolve(onRefresh());
    } catch (err) {
      // A failed switch back replaces the load error: it is the problem the user has now.
      setModelPickerError(friendlyErrorMessage(err));
    } finally {
      setModelPickerSwitching(null);
    }
  }, [chatHostId, handleModelPickerSelect, modelPickerLoading, modelPickerSwitching, onRefresh, t]);

  // ── Option select from assistant messages ───────────────────

  const handleOptionSelect = useCallback((text: string) => {
    void handleSendRef.current(text);
  }, []);

  const hasMessages = messages.length > 0 || isStreaming || capabilityBusy || modelPreparation !== null;
  const isOpenMossCloneMode = isOpenMossTts && openMossMode === 'clone';
  const canAttach = acceptsImageAttachments || acceptsAudioAttachments;
  const imageAttachmentLimitReached = acceptsImageAttachments
    && !acceptsAudioAttachments
    && pendingImages.length >= MAX_IMAGES;
  const fileAccept = isOpenMossCloneMode
    ? 'audio/wav,audio/x-wav,.wav'
    : currentCapability === 'model3d'
      ? 'image/png,image/jpeg,image/bmp,image/gif,.png,.jpg,.jpeg,.bmp,.gif'
      : currentCapability === 'image'
        ? 'image/*'
        : acceptsImageAttachments && acceptsAudioAttachments
          ? 'image/*,audio/*'
          : acceptsImageAttachments
            ? 'image/*'
            : acceptsAudioAttachments
              ? 'audio/*'
              : '';
  const canSubmit = !!currentModel && !isBusy && !branchDraft && (currentCapability === 'audio' && !modeSupportsChatCompletions
    ? pendingAudioFiles.length > 0
    : currentCapability === 'image'
      ? (imageMode === 'edit' ? (!!inputValue.trim() && pendingImages.length > 0) : !!inputValue.trim())
      : currentCapability === 'audio-generation' || currentCapability === 'video'
        ? !!inputValue.trim()
        : currentCapability === 'model3d'
          ? (model3dSettings.sourceMode === 'image' ? pendingImages.length > 0 : (!!inputValue.trim() && !!model3dSettings.imageModel))
          : currentCapability === 'tts'
            ? (!!inputValue.trim() && !openMossDescribeUnavailable && !openMossCloneUnavailable)
            : (!!inputValue.trim() || pendingImages.length > 0 || (canUseAudioInput && pendingAudioFiles.length > 0)));
  const composerPlaceholder = !currentModel
    ? t('Draft a message. Connect and load a model to send…')
    : currentIsOmniCollection
        ? t('Message {model} through the Omni collection…', { model: currentModel })
      : currentCapability === 'chat' && supportsChatImageInput && supportsChatAudioInput
          ? t('Message {model} with text, images, or audio…', { model: currentModel })
      : currentCapability === 'chat' && supportsChatImageInput
          ? t('Message {model} with text or images…', { model: currentModel })
      : currentCapability === 'chat' && supportsChatAudioInput
          ? t('Message {model} with text or audio…', { model: currentModel })
      : currentCapability === 'image'
        ? (imageMode === 'edit' ? t('Describe the edit for {model}…', { model: currentModel }) : t('Describe an image for {model}…', { model: currentModel }))
      : currentCapability === 'audio'
          ? t('Attach audio or use the mic with {model}…', { model: currentModel })
        : currentCapability === 'audio-generation'
            ? (isAceStepAudio ? t('Describe the music style, mood, tempo, instruments, and voice…') : t('Describe the sound effect to generate…'))
        : currentCapability === 'video'
            ? t('Describe a video for {model}…', { model: currentModel })
          : currentCapability === 'model3d'
              ? (model3dSettings.sourceMode === 'image' ? t('Attach a reference image for 3D reconstruction…') : t('Describe the object to render and reconstruct in 3D…'))
            : currentCapability === 'tts'
                ? (isOpenMossCloneMode ? t('Type text to speak, then attach a WAV voice sample…') : t('Text to speak with {model}…', { model: currentModel }))
                : t('Message {model}…', { model: currentModel });

  useEffect(() => {
    if (composerFocusEpoch === 0) return;
    const frame = requestAnimationFrame(() => inputRef.current?.focus());
    return () => cancelAnimationFrame(frame);
  }, [composerFocusEpoch]);

  useEffect(() => {
    resizeChatComposerInput(inputRef.current);
  }, [composerPlaceholder, inputValue]);

  useEffect(() => {
    const textarea = inputRef.current;
    if (!textarea) return;

    let animationFrame = 0;
    let lastObservedWidth = textarea.clientWidth;
    const scheduleResize = () => {
      if (animationFrame) cancelAnimationFrame(animationFrame);
      animationFrame = requestAnimationFrame(() => resizeChatComposerInput(inputRef.current));
    };

    // Width changes can come from the viewport, side panels, or the controls
    // beside the textarea. Observe the field itself and ignore height-only
    // notifications to avoid a resize loop when auto-sizing it.
    const resizeObserver = typeof ResizeObserver !== 'undefined'
      ? new ResizeObserver(entries => {
        const width = entries[0]?.contentRect.width ?? textarea.clientWidth;
        if (Math.abs(width - lastObservedWidth) < 0.5) return;
        lastObservedWidth = width;
        scheduleResize();
      })
      : null;
    resizeObserver?.observe(textarea);

    // Window is the fallback for older WebViews. visualViewport catches iOS
    // Safari viewport changes such as rotation and the on-screen keyboard.
    window.addEventListener('resize', scheduleResize);
    const visualViewport = window.visualViewport;
    visualViewport?.addEventListener('resize', scheduleResize);

    return () => {
      if (animationFrame) cancelAnimationFrame(animationFrame);
      resizeObserver?.disconnect();
      window.removeEventListener('resize', scheduleResize);
      visualViewport?.removeEventListener('resize', scheduleResize);
    };
  }, []);

  const hasComposerSettings = currentCapability === 'image'
    || currentCapability === 'audio-generation'
    || currentCapability === 'video'
    || currentCapability === 'model3d'
    || (currentCapability === 'tts' && isOpenMossTts);

  const composerHint = supportsChatAudioInput && modeSupportsChatCompletions
    ? (supportsRealtimeAudio
      ? 'Chat + audio mode · mic transcribes into the draft, and audio files are routed through chat completions'
      : 'Chat + audio mode · attached audio is routed through chat completions')
    : currentIsOmniCollection
    ? 'Omni collection mode · requests are orchestrated across collection components'
    : currentCapability === 'image'
      ? (imageMode === 'edit' ? 'Image mode · attach one source image and prompt becomes /images/edits' : 'Image mode · prompt becomes /images/generations')
    : currentCapability === 'audio'
      ? 'Transcription mode · attach a file for /audio/transcriptions or use live mic via /v1/realtime'
      : currentCapability === 'audio-generation'
        ? (isAceStepAudio ? 'Music mode · instrumental or optional structured lyrics via /audio/generations' : 'Sound mode · prompt becomes /audio/generations')
      : currentCapability === 'video'
        ? 'Video mode · prompt becomes a /videos job · a clip takes minutes, Stop cancels it'
        : currentCapability === 'model3d'
          ? (model3dSettings.sourceMode === 'image' ? '3D mode · image becomes /3d/generations · export GLB or geometry-only STL' : '3D mode · image model renders a reference, then TRELLIS reconstructs it')
          : currentCapability === 'tts'
            ? (isOpenMossTts
              ? openMossMode === 'describe'
                ? (currentIsVoiceDesign
                  ? 'OpenMOSS · the description becomes the voice via /audio/speech'
                  : 'OpenMOSS · the server designs a reference voice from your description, then speaks with it')
                : openMossMode === 'clone'
                  ? 'OpenMOSS · attach one WAV sample to clone its voice'
                  : 'OpenMOSS · optional voice style instruction via /audio/speech'
              : 'TTS mode · text becomes /audio/speech')
            : t('Enter to send · Shift+Enter for newline · Paste or drop images');

  const upscalingModels = useMemo(
    () => knownModelInfos
      .filter(info => Array.isArray(info.labels) && info.labels.includes('upscaling'))
      .map(info => String(info.name || info.id))
      .filter(Boolean),
    [knownModelInfos],
  );

  /* The rail and the mobile sheet are the same list in two containers, so they
     render the same row. An idle conversation has no operational state and
     deliberately shows no status marker — that keeps the one row that is
     generating findable. */
  const renderConversationRow = (
    c: Conversation,
    idx: number,
    idPrefix: string,
    onSelect: () => void,
  ) => {
    const capability = c.model?.capability || 'chat';
    const isSelected = c.id === activeId;
    const isTabTarget = isSelected || (idx === 0 && !activeId);
    const convTitle = c.title || deriveTitle(c.messages);
    const isStreaming = streaming.streamingConvoIds.has(c.id);
    const lastMessage = c.messages[c.messages.length - 1];
    const failed = !isStreaming && Boolean(lastMessage?.isError);

    return (
      <WorkspaceListRow
        key={c.id}
        id={`${idPrefix}-conv-${c.id}`}
        rowId={c.id}
        capability={identityFor(capability, c.model?.recipe)}
        title={convTitle}
        meta={c.model?.name || undefined}
        anchor={timeAgo(c.updatedAt)}
        status={isStreaming ? 'live' : failed ? 'error' : undefined}
        statusText={isStreaming ? 'Generating' : failed ? 'Last reply failed' : undefined}
        statusLabel={isStreaming ? 'Generating a reply' : failed ? 'The last reply failed' : undefined}
        selected={isSelected}
        tabIndex={isTabTarget ? 0 : -1}
        ariaLabel={`${convTitle}${c.model?.name ? `, ${c.model.name}` : ''}${isStreaming ? ', generating' : failed ? ', last reply failed' : ''}, ${timeAgo(c.updatedAt)}`}
        onClick={onSelect}
        action={{
          icon: 'trash',
          label: `Delete conversation: ${convTitle}`,
          onClick: () => handleDeleteConversation(c.id),
        }}
      />
    );
  };

  return (
    <>
      <div
        ref={chatRootRef}
        className={`chat ${railExpanded ? 'rail-expanded' : ''}${showInlineLogs ? ' chat--with-logs' : ''}`}
        style={showInlineLogs ? chatLayoutStyle : undefined}
        data-startup-ready="chat"
      >
      {/* Conversation rail */}
      <aside className={`rail workspace-rail${railExpanded ? '' : ' is-collapsed'}`}>
        <WorkspaceRailHeader
          title={t('History')}
          sidebarLabel={t('conversation')}
          purpose="history"
          collapsed={!railExpanded}
          onToggle={handleRailToggle}
        />

        <div className="rail__new-wrap">
          <button type="button" className="btn btn--primary btn--medium workspace-action-button workspace-action-button--primary workspace-action-button--medium rail__new" onClick={handleNewChat} aria-label={t('New chat')}>
            <Icon name="compose" size={14} aria-hidden="true" />
            <span className="workspace-action-button__label">{t('New chat')}</span>
          </button>
        </div>

        <WorkspaceList className="rail__list" label={t('Conversations')} wrap onRowActivate={handleSelectConversation}>
          {conversations.map((c, idx) => renderConversationRow(
            c, idx, 'rail', () => handleSelectConversation(c.id),
          ))}
        </WorkspaceList>
        {conversations.length === 0 && (
          <p className="rail__empty">{t('No conversations yet')}</p>
        )}

      </aside>

      {/* Mobile bottom sheet for conversations */}
      {mobileSheetOpen && (
        <div className="bottom-sheet-backdrop" onClick={closeMobileSheet} aria-hidden="true" />
      )}
      <div
        ref={bottomSheetRef}
        id="conversation-history-panel"
        className={`bottom-sheet ${mobileSheetOpen ? 'bottom-sheet--open' : ''}`}
        role={mobileSheetOpen ? 'dialog' : undefined}
        aria-label={t('Conversations')}
        aria-modal={mobileSheetOpen ? true : undefined}
        aria-hidden={!mobileSheetOpen}
      >
        <div className="bottom-sheet__handle" ref={sheetHandleRef} aria-hidden="true">
          <div className="bottom-sheet__handle-pill" />
        </div>
        <div className="bottom-sheet__header">
          <strong>{t('Conversations')}</strong>
          <button
            type="button"
            className="btn btn--quiet btn--toolbar btn--icon-only workspace-action-button workspace-action-button--quiet workspace-action-button--toolbar workspace-action-button--icon-only"
            onClick={closeMobileSheet}
            aria-label={t('Close conversation history')}
            title={t('Close panel')}
          >
            <Icon name="x" size={16} aria-hidden="true" />
          </button>
        </div>

        <button
          type="button"
          className="btn btn--primary btn--medium workspace-action-button workspace-action-button--primary workspace-action-button--medium bottom-sheet__new"
          onClick={() => {
            handleNewChat();
            closeMobileSheet();
          }}
        >
          <Icon name="compose" size={14} aria-hidden="true" />
          <span className="workspace-action-button__label">{t('New chat')}</span>
        </button>

        <WorkspaceList
          className="bottom-sheet__list rail__list"
          label={t('Conversations')}
          wrap
          onRowActivate={id => {
            handleSelectConversation(id);
            closeMobileSheet();
          }}
        >
          {conversations.map((c, idx) =>
            renderConversationRow(
              c,
              idx,
              'sheet',
              () => {
                handleSelectConversation(c.id);
                closeMobileSheet();
              },
            )
          )}
        </WorkspaceList>

        {conversations.length === 0 && (
          <p className="rail__empty">{t('No conversations yet')}</p>
        )}
      </div>

      {/* Main pane */}
      <div className="chat__main" ref={threadRef} onScroll={handleThreadScroll}>
        <WorkspaceMobileMenuButton
          menuLabel={t('Open conversation history')}
          panelId="conversation-history-panel"
          expanded={mobileSheetOpen}
          onClick={() => { if (mobileSheetOpen) closeMobileSheet(); else setMobileSheetOpen(true); }}
          triggerRef={sheetTriggerRef}
        />
        <div className="chat__inner">
          {!hasMessages ? (
            <EmptyState
              loadedModels={loadedModels}
              currentModel={currentModel}
              showLoadedOverview={showLoadedOverview}
              onModelSelect={handleEmptyStateModelSelect}
              onOpenModelDetails={onOpenModelDetails}
              onUnloadModel={handleLoadedCardUnload}
              unloadingModel={modelPickerUnloading}
              onChipClick={startLemonadeToolPrompt}
              modelInfos={knownModelInfos}
              onRefresh={onRefresh}
            />
          ) : (
            <div className="thread">
              {messages.map((msg, i) => (
                <MessageBubble
                  key={`${activeId}:${i}`}
                  message={msg}
                  activeModel={currentModelSnapshot}
                  userLabel="You"
                  defaultThinkingOpen={!globalModelSettings.collapseThinkingByDefault}
                  onOptionSelect={handleOptionSelect}
                  onRetry={msg.role === 'assistant' && i > lastVideoJobIndex ? () => handleRetryAssistant(i) : undefined}
                  onSpeak={canReadAssistantMessages && msg.role === 'assistant' && !msg.isError && msg.content ? () => handleSpeakAssistantMessage(msg.content) : undefined}
                  onEditUser={msg.role === 'user' && i > lastVideoJobIndex ? (text) => handleEditUserMessage(i, text) : undefined}
                  onResumeVideo={msg.videoJob && msg.model && activeId && !isBusy
                    ? () => { void handleResumeVideoJob(activeId, msg.videoJob!, msg.model!); }
                    : undefined}
                  onBranch={!isBusy && !msg.isError ? () => handleBranchConversation(i) : undefined}
                />
              ))}

              {isStreaming && (
                <article className="message message--assistant">
                  <div className="message__avatar">
                    {modelInitial(currentModelSnapshot)}
                  </div>
                  <div className="message__body">
                    <div className="message__author-row">
                      <div className="message__author">{modelDisplayName(currentModelSnapshot)}</div>
                    </div>
                    {streamingThinking && (
                      <details className="message__thinking" open={streaming.thinkingExpanded}>
                        <summary>{t('Thinking…')}</summary>
                        <div
                          className="message__thinking-content"
                          ref={thinkingContentRef}
                          onScroll={handleThinkingScroll}
                        >
                          <MarkdownMessage content={streamingThinking} />
                        </div>
                      </details>
                    )}
                    {streamingToolCalls.length > 0 && <ToolCallsDisplay calls={streamingToolCalls} onOptionSelect={handleOptionSelect} />}
                    {streamingContent ? (
                      <MarkdownMessage content={streamingContent} onOptionSelect={handleOptionSelect} />
                    ) : !streamingThinking ? (
                      <div className="message__content">
                        <span className="streaming-cursor" aria-hidden="true" />
                      </div>
                    ) : null}
                    {streamingContent && <span className="streaming-cursor" aria-hidden="true" />}
                    {currentLiveStats && (
                      <div className="message__live-stats">
                        {currentLiveStats.tps > 0 && <span>{currentLiveStats.tpsEstimated ? '≈' : ''}{currentLiveStats.tps.toFixed(1)} tok/s</span>}
                        {currentLiveStats.ttft != null && <span>{(currentLiveStats.ttft / 1000).toFixed(2)}s TTFT</span>}
                        <span>{currentLiveStats.context?.completionEstimated ? '≈' : ''}{currentLiveStats.tokens + currentLiveStats.reasoningTokens} tokens</span>
                        <span>{(currentLiveStats.elapsed / 1000).toFixed(1)}s</span>
                      </div>
                    )}
                  </div>
                </article>
              )}

              {capabilityBusy && !isStreaming && !modelPreparation && (
                <article className="message message--assistant">
                  <div className="message__avatar"><CapabilityIcon capability={currentCapability} size={16} /></div>
                  <div className="message__body">
                    <div className="message__author-row">
                      <div className="message__author">{modelDisplayName(currentModelSnapshot)}</div>
                    </div>
                    <div className="message__content message__content--pending">
                      <span className="streaming-cursor streaming-cursor--leading" aria-hidden="true" />
                      {activeVideoStatus === 'queued'
                        ? t('Video queued…')
                        : activeVideoStatus === 'canceling'
                          ? t('Stopping video…')
                        : activeVideoStatus === 'completed' || activeVideoStatus === 'downloading'
                          ? t('Downloading the video…')
                        : activeVideoStatus === 'reconnecting'
                          ? t('Lost contact with the server, still checking on the video…')
                        : activeVideoStatus !== undefined
                          ? t('Generating video… this takes a few minutes.')
                          : <>Working in {capabilityLabel(snapshotIdentity(currentModelSnapshot))} mode…</>}
                    </div>
                  </div>
                </article>
              )}
            </div>
          )}
        </div>
      </div>

      {showInlineLogs && (
        <>
          <aside className="chat__logs" aria-label={t('Lemonade logs')}>
            <Suspense fallback={<div className="view-loading view-loading--compact"><span className="spinner" aria-hidden="true" /></div>}>
              <LogViewer />
            </Suspense>
          </aside>
          <div
            className="chat__logs-resizer"
            role="separator"
            aria-orientation="vertical"
            aria-label={t('Resize logs panel')}
            aria-valuemin={CHAT_LOGS_MIN_WIDTH}
            aria-valuemax={maxChatLogsWidthForLayout(chatContainerWidth, railExpanded)}
            aria-valuenow={effectiveChatLogsWidth}
            tabIndex={0}
            onPointerDown={handleChatLogsResizeStart}
            onKeyDown={handleChatLogsResizeKeyDown}
          />
        </>
      )}

      {/* Composer */}
      <div aria-live="polite" aria-atomic="true" className="sr-only">{unloadAnnouncement}</div>
      <div className="composer" onDrop={handleDrop} onDragOver={handleDragOver}>
        <div className="composer__toolbar">
          {(modelPickerOptions.length > 0 || modelPickerOpen) && (
            <div className="composer__model-picker" ref={modelPickerRef}>
              <span className="composer__model-label">{t('Model')}</span>
              <div className="composer__model-stack">
                <button
                  type="button"
                  className="composer__model-button"
                  onClick={() => {
                    if (!modelPickerOpen) {
                      setModelPickerExpandedHosts(modelPickerHostIds);
                      setModelPickerHostModels({});
                      modelPickerHostsRequested.current = new Set();
                    }
                    setModelPickerOpen(v => !v); setModelPickerError(null);
                  }}
                  aria-haspopup="listbox"
                  aria-expanded={modelPickerOpen}
                >
                  {currentLoadedModel ? (
                    <span className={`composer__model-mode composer__model-mode--${modelModeBadge(currentCapability, currentRecipe)}`}>
                      <ModelModeIcons capability={currentCapability} recipe={currentRecipe} audioInput={supportsChatAudioInput} size={14} />
                      <span>{modelModeDisplayLabel(currentCapability, supportsChatAudioInput, currentRecipe)}</span>
                    </span>
                  ) : (
                    <ModelModeIcons capability={currentCapability} recipe={currentRecipe} audioInput={supportsChatAudioInput} size={14} />
                  )}
                  <span className="composer__model-button-name">{currentModel}</span>
                  {selectableModels.length > 0 && (
                    <span className="composer__model-button-badge">({selectableModels.length})</span>
                  )}
                  <span className="composer__model-button-caret">▾</span>
                </button>
                <ChatReadinessProgress
                  modelName={progressModelName}
                  recipe={progressRecipe}
                  modelSizeGiB={progressModelInfo?.size}
                  phase={modelPreparation?.phase || (modelPickerLoading ? 'loading' : null)}
                  isLoaded={loadedModels.some(model => model.model_name.toLowerCase() === progressModelName.toLowerCase())}
                />
              </div>
              {modelPickerOpen && (
                <div className="composer__model-menu" role="dialog" aria-label={t('Search models')}>
                  <label className="composer__model-search">
                    <Icon name="search" size={14} />
                    <input
                      autoFocus
                      value={modelPickerQuery}
                      placeholder={t('Search ready or Lemonade default models…')}
                      onChange={e => setModelPickerQuery(e.target.value)}
                      // Typing filters, then Down hands off to the list's own
                      // roving-tabindex navigation.
                      onKeyDown={e => {
                        if (e.key !== 'ArrowDown') return;
                        e.preventDefault();
                        modelPickerListRef.current
                          ?.querySelector<HTMLElement>('[role="option"]:not([aria-disabled="true"])')
                          ?.focus();
                      }}
                    />
                  </label>
                  <WorkspaceList
                    listRef={modelPickerListRef}
                    className="composer__model-results"
                    label={t('Models')}
                    onRowActivate={rowId => {
                      const option = modelPickerOptions.find(item => item.name === rowId);
                      if (option) { handleModelPickerSelect(option); return; }
                      const hostRow = parseHostModelRowId(rowId);
                      const model = hostRow && modelPickerHostModels[hostRow.hostId]?.models?.find(item => item.name === hostRow.name);
                      if (hostRow && model && !unavailableHosts.has(hostRow.hostId)) void handleHostModelSelect(hostRow.hostId, model);
                    }}
                  >
                    {modelPickerHostIds.map(hostId => {
                      const device = hostId === NEXUS_LOCAL_HOST ? undefined : chatHosts.find(item => item.node_id === hostId);
                      const hostTitle = hostId === NEXUS_LOCAL_HOST ? t('This device') : device?.device_name || t('Unnamed device');
                      const serving = hostId === chatHostId;
                      const unavailable = unavailableHosts.get(hostId);
                      const query = modelPickerQuery.trim().toLowerCase();
                      const hostList = modelPickerHostModels[hostId];
                      const hostRows = serving ? [] : (hostList?.models || []).filter(model => !query || `${model.name} ${model.recipe || ''}`.toLowerCase().includes(query));
                      const expanded = modelPickerExpandedHosts.includes(hostId) || (query !== '' && (serving ? modelPickerOptions.length : hostRows.length) > 0);
                      return (
                        <li key={hostId} role="group" aria-label={hostTitle} className="workspace-list-group composer__model-host">
                          <button type="button" className="composer__model-host-head" aria-expanded={expanded} onClick={() => toggleModelPickerHost(hostId)}>
                            <Icon name="chevron-right" size={14} />
                            <span className="composer__model-host-name">{hostTitle}</span>
                            {serving && <span className="composer__model-host-badge">{t('Chat runs here')}</span>}
                            {unavailable && <span className="composer__model-host-badge">{t(NEXUS_CONNECTION_LABELS[unavailable])}</span>}
                          </button>
                          {expanded && (
                            <ul role="none" className="workspace-list-group__items">
                              {serving ? <>
                                {modelPickerOptions.length === 0 && <li className="composer__model-empty">{t('No matching models')}</li>}
                                {modelPickerOptions.map(option => {
                      const isLoading = modelPickerLoading === option.name;
                      const isUnloading = modelPickerUnloading === option.name;
                      const busy = isLoading || isUnloading;
                      const structure = modelStructure(option.recipe);
                      const capability = structure === 'single' ? option.capability : structure;
                      // Collections route to backends rather than being one, so
                      // they name no engine — same rule as the models catalog.
                      const isCollection = structure !== 'single';
                      // The picker gives its trailing slot to eject, so the
                      // engine joins the facts instead of competing for it.
                      // A loaded row's status owns the whole meta line, so the
                      // same composed line has to travel with the status.
                      const detailParts = [
                        option.detail,
                        option.defaultLabel,
                        option.recipe && !isCollection ? backendCompactLabel(option.recipe) : '',
                      ].filter(Boolean);
                      return (
                        <WorkspaceListRow
                          key={option.name}
                          rowId={option.name}
                          capability={capability}
                          title={option.name}
                          meta={detailParts}
                          glyphs={option.audioInput && option.capability === 'chat' ? ['audio'] : undefined}
                          status={busy ? 'busy' : option.loaded ? 'live' : undefined}
                          statusText={isLoading ? 'Loading…' : isUnloading ? 'Ejecting…' : undefined}
                          selected={option.name === currentModel}
                          disabled={busy || Boolean(modelPickerSwitching)}
                          tabIndex={option.name === currentModel ? 0 : -1}
                          ariaLabel={`${option.name}, ${modelModeDisplayLabel(option.capability, option.audioInput, option.recipe)}, ${option.detail}${option.defaultLabel ? `, ${option.defaultLabel}` : ''}`}
                          onClick={() => handleModelPickerSelect(option)}
                          // Each row offers the one thing left to do to it. Eject
                          // latches because a loaded model is holding memory and
                          // that must not need a hover to find; load and fetch
                          // are ordinary affordances that wait to be reached for.
                          action={busy ? undefined : option.loaded ? {
                            icon: 'eject',
                            label: `Eject model ${option.name}`,
                            onClick: () => handleModelPickerUnload(option.name),
                            latched: true,
                          } : {
                            icon: option.downloaded ? 'play' : 'download',
                            label: option.downloaded
                              ? `Load model ${option.name}`
                              : `Download model ${option.name}`,
                            onClick: () => { void handleModelPickerSelect(option); },
                          }}
                        />
                      );
                    })}
                              </> : unavailable
                                ? <li className="composer__model-empty">{unavailable === 'offline' ? t('This device is offline.') : t('Connecting to this device…')}</li>
                                : hostList?.connecting
                                  ? <li className="composer__model-empty">{t('Connecting to this device’s server…')}</li>
                                : !hostList || (!hostList.models && !hostList.error)
                                ? <li className="composer__model-empty">{t('Loading models…')}</li>
                                : hostList.error
                                  ? <li className="composer__model-error">
                                      {hostList.error}
                                      <button type="button" className="composer__model-retry" onClick={() => reloadHostModels(hostId)}>{t('Try again')}</button>
                                    </li>
                                  : hostRows.length === 0
                                    ? <li className="composer__model-empty">{query ? t('No matching models') : t('No chat models on this device')}</li>
                                    : hostRows.map(model => (
                                      <WorkspaceListRow
                                        key={model.name}
                                        rowId={hostModelRowId(hostId, model.name)}
                                        capability="chat"
                                        title={model.name}
                                        meta={[model.loaded ? t('Loaded') : t('Downloaded'), model.recipe ? backendCompactLabel(model.recipe) : ''].filter(Boolean)}
                                        status={modelPickerSwitching === hostId ? 'busy' : model.loaded && !unavailable ? 'live' : undefined}
                                        statusText={modelPickerSwitching === hostId ? t('Switching…') : unavailable ? t(NEXUS_CONNECTION_LABELS[unavailable]) : undefined}
                                        disabled={Boolean(modelPickerSwitching) || Boolean(unavailable)}
                                        tabIndex={-1}
                                        ariaLabel={`${model.name}, ${hostTitle}`}
                                        onClick={() => { void handleHostModelSelect(hostId, model); }}
                                      />
                                    ))}
                            </ul>
                          )}
                        </li>
                      );
                    })}
                  </WorkspaceList>
                  {modelPickerSwitching && <div className="composer__model-loading-bar">{t('Switching chat to {host}…', { host: modelPickerSwitching === NEXUS_LOCAL_HOST ? t('This device') : chatHosts.find(item => item.node_id === modelPickerSwitching)?.device_name || t('Unnamed device') })}</div>}
                  {modelPickerLoading && <div className="composer__model-loading-bar">{t('Loading {model}…', { model: modelPickerLoading })}</div>}
                  {modelPickerError && <div className="composer__model-error">{modelPickerError}</div>}
                </div>
              )}
            </div>
          )}
          {modeSupportsChatCompletions && (
            <ContextMeter
              model={currentLoadedModel}
              modelInfo={currentEffectiveSettingsModelInfo}
              usage={displayedContextUsage}
              history={contextHistory}
              previousUsage={contextUsage}
              pendingImageCount={supportsChatImageInput && !isCollectionModel(currentKnownModelInfo) ? pendingImages.length : 0}
              mcpEnabled={useMcp && !toolsUnavailable}
              mcpServerIds={selectedMcpServerIds}
              mcpToolNames={selectedMcpToolNames}
            />
          )}
          {canShowEffectiveSettings && (
            <button
              type="button"
              className="composer__tools-toggle composer__effective-settings"
              onClick={() => setEffectiveSettingsOpen(true)}
              title={t('Effective settings')}
              aria-label={t('Effective settings')}
            >
              <Icon name="sliders-horizontal" size={13} />
            </button>
          )}
          <button
            className={`composer__tools-toggle ${showInlineLogs ? 'composer__tools-toggle--active' : ''}`}
            onClick={handleToggleInlineLogs}
            aria-pressed={showInlineLogs}
            title={showInlineLogs ? t('Hide logs') : t('Show logs')}
          >
            <Icon name="logs" size={13} /> {t('Logs')}
          </button>
        </div>
        {canShowEffectiveSettings && effectiveSettingsOpen && (
          <Suspense fallback={null}>
            <EffectiveSettingsModal
              open={effectiveSettingsOpen}
              onClose={() => setEffectiveSettingsOpen(false)}
              modelName={currentModel}
              modelInfo={currentEffectiveSettingsModelInfo || null}
              recipe={currentRecipe}
              mcpEnabled={useMcp}
              mcpServerIds={selectedMcpServerIds}
              fallbackCtxSize={serverDefaultCtxSize}
              loadedModel={currentLoadedModel}
              onReload={async () => {
                const api = await getApiClient();
                await api.reloadModel(currentModel, undefined, currentKnownModelInfo || currentCustomModelInfo || null);
                await Promise.resolve(onRefresh());
              }}
              onLoad={async () => {
                const api = await getApiClient();
                await api.loadModel(currentModel, undefined, currentKnownModelInfo || currentCustomModelInfo || null);
                await Promise.resolve(onRefresh());
              }}
            />
          </Suspense>
        )}
        {streamingToolStatus && (
          <div className="composer__tool-status">
            <span className="composer__tool-status-dot" />
            {streamingToolStatus}
          </div>
        )}
        {hasHistoryStorageError && (
          <div className="composer__history-notice" role="alert">
            <Icon name="alert" size={13} aria-hidden="true" />
            <span className="composer__history-notice-copy">
              {t('Could not update saved chat history. Messages may be lost or deleted chats may return after refresh. Check your browser storage and try again.')}
            </span>
            <button type="button" className="composer__history-notice-action" onClick={retryHistoryWrite}>
              {t('Retry')}
            </button>
          </div>
        )}
        {!hasHistoryStorageError && !persistHistory && activeConvo && isUnsavedConversation(activeConvo) && !historyNoticeDismissed && (
          <div className="composer__history-notice" role="status">
            <Icon name="alert" size={13} aria-hidden="true" />
            <span className="composer__history-notice-copy">
              {t('Chat history is not saved. Refreshing loses messages sent or edited since saving was turned off. Turning saving on keeps the text of what is already here, but not images or audio.')}
            </span>
            <button type="button" className="composer__history-notice-action" onClick={handleEnableHistoryPersistence}>
              {t('Save chat history')}
            </button>
            <button
              type="button"
              className="composer__history-notice-dismiss"
              onClick={() => setHistoryNoticeDismissed(true)}
              aria-label={t('Dismiss chat history warning')}
            >
              <Icon name="x" size={12} aria-hidden="true" />
            </button>
          </div>
        )}
        <div className={`composer__entry${hasComposerSettings ? ' composer__entry--with-settings' : ''}`}>
        {currentCapability === 'image' && (
          <div className="composer__image-settings" aria-label={t('Image generation settings')}>
            <label className="composer__image-setting composer__image-setting--mode">
              <span>{t('Mode')}</span>
              <select
                value={imageMode}
                onChange={e => {
                  const nextMode = e.target.value as ImageMode;
                  setImageMode(nextMode);
                  if (nextMode === 'generate') setPendingImages([]);
                }}
                disabled={isBusy}
              >
                <option value="generate">{t('Generate')}</option>
                {supportsImageEdit && <option value="edit">{t('Edit')}</option>}
              </select>
            </label>
            <label className="composer__image-setting">
              <span>{t('Steps')}</span>
              <input
                type="number"
                min={1}
                max={50}
                value={imageSettings.steps}
                onChange={e => markImageSettingsEdited(prev => ({ ...prev, steps: Math.max(1, parseInt(e.target.value, 10) || 1) }))}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('CFG Scale')}</span>
              <input
                type="number"
                min={1}
                max={20}
                step={0.5}
                value={imageSettings.cfgScale}
                onChange={e => markImageSettingsEdited(prev => ({ ...prev, cfgScale: Math.max(1, parseFloat(e.target.value) || 1) }))}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('Width')}</span>
              <select
                value={imageSettings.width}
                onChange={e => { imageSizeTouchedRef.current = true; markImageSettingsEdited(prev => ({ ...prev, width: parseInt(e.target.value, 10) })); }}
                disabled={isBusy}
              >
                {IMAGE_SIZE_OPTIONS.map(size => <option key={size} value={size}>{size}</option>)}
              </select>
            </label>
            <label className="composer__image-setting">
              <span>{t('Height')}</span>
              <select
                value={imageSettings.height}
                onChange={e => { imageSizeTouchedRef.current = true; markImageSettingsEdited(prev => ({ ...prev, height: parseInt(e.target.value, 10) })); }}
                disabled={isBusy}
              >
                {IMAGE_SIZE_OPTIONS.map(size => <option key={size} value={size}>{size}</option>)}
              </select>
            </label>
            <label className="composer__image-setting">
              <span>{t('Seed')}</span>
              <input
                type="number"
                min={-1}
                value={imageSettings.seed}
                placeholder="-1"
                onChange={e => {
                  const value = e.target.value;
                  if (value === '') {
                    markImageSettingsEdited(prev => ({ ...prev, seed: '' }));
                    return;
                  }
                  const seed = parseInt(value, 10);
                  markImageSettingsEdited(prev => ({ ...prev, seed: Number.isNaN(seed) ? -1 : Math.max(seed, -1) }));
                }}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting composer__image-setting--upscale">
              <span>{t('Upscale')}</span>
              <select
                value={imageSettings.upscaleModel}
                onChange={e => markImageSettingsEdited(prev => ({ ...prev, upscaleModel: e.target.value }))}
                disabled={isBusy || upscalingModels.length === 0}
              >
                <option value="">{t('Off')}</option>
                {upscalingModels.map(name => <option key={name} value={name}>{name}</option>)}
              </select>
            </label>
          </div>
        )}
        {currentCapability === 'audio-generation' && (
          <div className="composer__capability-settings composer__audio-generation-settings" aria-label={t('Audio generation settings')}>
            <label className="composer__image-setting">
              <span>{t('Duration')}</span>
              <input
                type="number"
                min={1}
                max={600}
                value={audioGenerationSettings.duration}
                onChange={e => editAudioGenerationSetting('duration', Math.max(1, Math.min(600, parseInt(e.target.value, 10) || 1)))}
                disabled={isBusy}
              />
              <small>s</small>
            </label>
            <label className="composer__image-setting">
              <span>{t('Steps')}</span>
              <input
                type="number"
                min={1}
                max={200}
                value={audioGenerationSettings.steps}
                onChange={e => editAudioGenerationSetting('steps', Math.max(1, Math.min(200, parseInt(e.target.value, 10) || 1)))}
                disabled={isBusy}
              />
            </label>
            {!isAceStepAudio && (
              <label className="composer__image-setting">
                <span>CFG</span>
                <input
                  type="number"
                  min={0}
                  max={30}
                  step={0.5}
                  value={audioGenerationSettings.cfg}
                  onChange={e => editAudioGenerationSetting('cfg', Math.max(0, Math.min(30, parseFloat(e.target.value) || 0)))}
                  disabled={isBusy}
                />
              </label>
            )}
            <label className="composer__image-setting">
              <span>{t('Seed')}</span>
              <input
                type="number"
                min={-1}
                value={audioGenerationSettings.seed}
                placeholder="-1"
                onChange={e => editAudioGenerationSetting('seed', seedFromInput(e.target.value))}
                disabled={isBusy}
              />
            </label>
            {isOpenMossSfx && (
              <label className="composer__image-setting">
                <span>{t('Sigma shift')}</span>
                <input
                  type="number"
                  min={0}
                  max={20}
                  step={0.5}
                  value={audioGenerationSettings.sigmaShift}
                  onChange={e => editAudioGenerationSetting('sigmaShift', Math.max(0, Math.min(20, parseFloat(e.target.value) || 0)))}
                  disabled={isBusy}
                />
              </label>
            )}
            {isOpenMossSfx && (
              <label className="composer__openmoss-description composer__audio-negative-prompt">
                <span>{t('Negative prompt')} <small>{t('optional')}</small></span>
                <input
                  type="text"
                  value={audioGenerationSettings.negativePrompt}
                  onChange={e => editAudioGenerationSetting('negativePrompt', e.target.value)}
                  placeholder={t('Sounds to steer away from…')}
                  disabled={isBusy}
                />
              </label>
            )}
            {isAceStepAudio && (
              <label className="composer__image-setting composer__image-setting--language">
                <span>{t('Lyrics language')}</span>
                <input
                  type="text"
                  maxLength={12}
                  value={audioGenerationSettings.vocalLanguage}
                  onChange={e => editAudioGenerationSetting('vocalLanguage', e.target.value)}
                  placeholder="en"
                  disabled={isBusy}
                />
              </label>
            )}
            {isAceStepAudio && (
              <label className="composer__audio-lyrics">
                <span>{t('Lyrics')} <small>{t('optional · leave empty for instrumental')}</small></span>
                <textarea
                  value={audioGenerationSettings.lyrics}
                  onChange={e => editAudioGenerationSetting('lyrics', e.target.value)}
                  placeholder={'[verse]\nMoonlight spills across the floor…\n\n[chorus]\nWe sing until the morning light…'}
                  rows={3}
                  disabled={isBusy}
                />
              </label>
            )}
          </div>
        )}
        {currentCapability === 'video' && (
          <div className="composer__capability-settings composer__video-settings" aria-label={t('Video settings')}>
            <label className="composer__image-setting">
              <span>{t('Frames')}</span>
              <input
                type="number"
                min={1}
                max={241}
                value={videoSettings.frames}
                onChange={e => editVideoSetting({ frames: Math.max(1, Math.min(241, parseInt(e.target.value, 10) || 1)) })}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('Width')}</span>
              <input
                type="number"
                min={64}
                max={2048}
                step={16}
                value={videoSettings.width}
                onChange={e => editVideoSetting({ width: Math.max(64, Math.min(2048, parseInt(e.target.value, 10) || 64)) })}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('Height')}</span>
              <input
                type="number"
                min={64}
                max={2048}
                step={16}
                value={videoSettings.height}
                onChange={e => editVideoSetting({ height: Math.max(64, Math.min(2048, parseInt(e.target.value, 10) || 64)) })}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('Steps')}</span>
              <input
                type="number"
                min={1}
                max={200}
                value={videoSettings.steps}
                onChange={e => editVideoSetting({ steps: Math.max(1, Math.min(200, parseInt(e.target.value, 10) || 1)) })}
                disabled={isBusy}
              />
            </label>
            <label className="composer__image-setting">
              <span>{t('Seed')}</span>
              <input
                type="number"
                min={-1}
                value={videoSettings.seed}
                placeholder="-1"
                onChange={e => editVideoSetting({ seed: seedFromInput(e.target.value) })}
                disabled={isBusy}
              />
            </label>
          </div>
        )}
        {currentCapability === 'tts' && isOpenMossTts && (
          <div className="composer__capability-settings composer__openmoss-settings" aria-label={t('OpenMOSS voice settings')}>
            <label className="composer__image-setting composer__image-setting--mode">
              <span>{t('Voice mode')}</span>
              <select
                value={openMossMode}
                onChange={event => {
                  const mode = event.target.value as OpenMossMode;
                  setOpenMossSettings(previous => ({ ...previous, mode }));
                  if (mode !== 'clone') setPendingAudioFiles([]);
                }}
                disabled={isBusy}
              >
                {openMossModes.includes('plain') && <option value="plain">{t('Plain')}</option>}
                {openMossModes.includes('describe') && <option value="describe">{t('Describe voice')}</option>}
                {openMossModes.includes('clone') && <option value="clone">{t('Clone WAV sample')}</option>}
              </select>
            </label>
            <label className="composer__openmoss-description">
              <span>
                {openMossMode === 'describe'
                  ? t('Voice description')
                  : openMossMode === 'clone'
                    ? t('Style note')
                    : t('Voice style')}
                <small>{openMossMode === 'describe' ? t('required') : openMossMode === 'clone' ? t('optional') : t('optional instruction')}</small>
              </span>
              <input
                type="text"
                value={openMossSettings.voiceDescription}
                onChange={event => editOpenMossDescription(event.target.value)}
                placeholder={openMossMode === 'describe'
                  ? 'Warm low female voice, British accent…'
                  : openMossMode === 'clone'
                    ? 'Calm, conversational delivery…'
                    : 'Cheerful, whispering, dramatic…'}
                disabled={isBusy}
              />
            </label>
            <details className="composer__openmoss-params">
              <summary>{t('Generation parameters')}</summary>
              <div className="composer__openmoss-params-grid">
                {OPENMOSS_SPEECH_PARAMS.map(param => (
                  <label key={param.key} className="composer__image-setting">
                    <span>{t(param.label)}</span>
                    <input
                      type="number"
                      min={param.min}
                      max={param.max}
                      step={param.step}
                      value={openMossSpeechParams[param.key] ?? ''}
                      placeholder={t('Auto')}
                      onChange={event => {
                        const raw = event.target.value;
                        const value = Number(raw);
                        setOpenMossSpeechParams(previous => {
                          const next = { ...previous };
                          if (raw === '' || !Number.isFinite(value)) delete next[param.key];
                          else next[param.key] = value;
                          return next;
                        });
                      }}
                      disabled={isBusy}
                    />
                  </label>
                ))}
              </div>
            </details>
            <div
              className={`composer__openmoss-status${openMossDescribeUnavailable || openMossCloneUnavailable ? ' composer__openmoss-status--error' : ''}`}
              role="status"
              aria-live="polite"
            >
              {openMossMode === 'describe'
                ? openMossDescribeUnavailable
                  ? t('Describe the voice you want: pitch, accent, age, delivery.')
                  : currentIsVoiceDesign
                    ? t('{model} speaks your text in the described voice.', { model: currentModel || '' })
                    : t('{model} designs a reference voice from your description, then speaks your text with it.', { model: currentModel || '' })
                : openMossMode === 'clone'
                  ? pendingAudioFiles.length > 0
                    ? t('Voice sample ready: {name}', { name: pendingAudioFiles[0].name })
                    : t('Attach one WAV voice sample with the paperclip below.')
                  : t('The selected OpenMOSS model receives the optional voice style directly.')}
            </div>
          </div>
        )}
        {currentCapability === 'model3d' && (
          <div className="composer__capability-settings composer__model3d-settings" aria-label={t('3D generation settings')}>
            <label className="composer__image-setting composer__image-setting--mode">
              <span>{t('Source')}</span>
              <select
                value={model3dSettings.sourceMode}
                onChange={e => {
                  const sourceMode = e.target.value as Model3DSourceMode;
                  setModel3dSettings(prev => ({ ...prev, sourceMode }));
                  if (sourceMode === 'text') setPendingImages([]);
                }}
                disabled={isBusy}
              >
                <option value="image">Image → 3D</option>
                <option value="text">Text → image → 3D</option>
              </select>
            </label>
            {model3dSettings.sourceMode === 'text' && (
              <label className="composer__image-setting composer__image-setting--model">
                <span>{t('Image model')}</span>
                <select
                  value={model3dSettings.imageModel}
                  onChange={e => setModel3dSettings(prev => ({ ...prev, imageModel: e.target.value }))}
                  disabled={isBusy || imageGenerationModels.length === 0}
                >
                  {imageGenerationModels.length === 0 && <option value="">{t('Download an image model first')}</option>}
                  {imageGenerationModels.map(name => <option key={name} value={name}>{name}</option>)}
                </select>
              </label>
            )}
            {currentRecipe === 'thenoise' ? (
              <>
                <label className="composer__image-setting">
                  <span>{t('Octree resolution')}</span>
                  <select
                    value={model3dSettings.octreeResolution}
                    onChange={e => setModel3dSettings(prev => ({ ...prev, octreeResolution: e.target.value === '' ? '' : Number(e.target.value) as Model3DSettings['octreeResolution'] }))}
                    disabled={isBusy}
                  >
                    <option value="">{t('Default')}</option>
                    {[96, 192, 384, 768].map(value => <option key={value} value={value}>{value}</option>)}
                  </select>
                </label>
                <label className="composer__image-setting">
                  <span>{t('Triangles to retain')}</span>
                  <select
                    value={model3dSettings.triangles}
                    onChange={e => setModel3dSettings(prev => ({ ...prev, triangles: e.target.value === '' ? '' : Number(e.target.value) }))}
                    disabled={isBusy}
                  >
                    <option value="">{t('Default')}</option>
                    {[1, 5, 10, 25, 50, 100].map(percent => (
                      <option key={percent} value={percent / 100}>{percent}%</option>
                    ))}
                  </select>
                </label>
              </>
            ) : (
              <>
                <label className="composer__image-setting">
                  <span>{t('Resolution')}</span>
                  <select
                    value={model3dSettings.resolution}
                    onChange={e => setModel3dSettings(prev => ({ ...prev, resolution: Number(e.target.value) as 512 | 1024 | 1536 }))}
                    disabled={isBusy}
                  >
                    <option value={512}>512 · fast</option>
                    <option value={1024}>1024 · sharp</option>
                    <option value={1536}>1536 · heavy</option>
                  </select>
                </label>
                <label className="composer__image-setting">
                  <span>{t('Background')}</span>
                  <select
                    value={model3dSettings.backgroundRemoval}
                    onChange={e => setModel3dSettings(prev => ({ ...prev, backgroundRemoval: e.target.value as 'birefnet' | 'threshold' }))}
                    disabled={isBusy}
                  >
                    <option value="birefnet">{t('Auto matte')}</option>
                    <option value="threshold">{t('Plain background')}</option>
                  </select>
                </label>
              </>
            )}
            <label className="composer__image-setting">
              <span>{t('Seed')}</span>
              <input
                type="number"
                min={-1}
                value={model3dSettings.seed}
                placeholder="-1"
                onChange={e => setModel3dSettings(prev => ({ ...prev, seed: seedFromInput(e.target.value) }))}
                disabled={isBusy}
              />
            </label>
          </div>
        )}
        {pendingImages.length > 0 && (
          <div
            className="composer__images"
            role="list"
            aria-label={t('Image attachments')}
          >
            {pendingImages.map((image, i) => (
              <div key={i} className="composer__image-thumb" role="listitem">
                <img src={image.preview} alt={`Image ${i + 1}`} />
                <span className="composer__image-position">{i + 1}</span>
                <button className="composer__image-remove" onClick={() => removeImage(i)} aria-label={t('Remove image')}>×</button>
              </div>
            ))}
          </div>
        )}
        {imageAttachmentError && <div role="alert" className="composer__image-error">{imageAttachmentError}</div>}
        {pendingAudioFiles.length > 0 && (
          <div className="composer__files">
            {pendingAudioFiles.map((file, i) => (
              <div key={`${file.name}-${i}`} className="composer__file-chip">
                <span><Icon name="mic" size={13} /> {file.name}</span>
                <button onClick={removeAudio} aria-label={t('Remove audio file')}>×</button>
              </div>
            ))}
          </div>
        )}
        {(isLiveRecording || micPreparation || liveTranscript || liveError || micError) && (supportsDictation || supportsRealtimeAudio || isLiveRecording || micPreparation) && (
          <div className={`composer__live${liveError || micError ? ' composer__live--error' : ''}`}>
            <div className="composer__live-head">
              <span className={`composer__live-dot${isSpeaking ? ' composer__live-dot--speaking' : ''}`} />
              <span>{micPreparation || (micSessionRef.current === 'dictation'
                ? (currentCapability === 'chat' ? t('Dictation to chat draft') : t('Dictate message'))
                : isLiveRecording ? (isLiveConnected ? t('Live microphone') : t('Connecting microphone…')) : t('Microphone'))}</span>
              {isLiveRecording && <span className="composer__live-meter"><span style={{ width: `${Math.round(audioLevel * 100)}%` }} /></span>}
            </div>
            {!micPreparation && (
              <div className="composer__live-text">
                {liveError || micError || liveTranscript || t('Listening… start speaking to see transcription.')}
              </div>
            )}
          </div>
        )}
        <div className="composer__bar">
          <div className="composer__add" ref={addMenuRef}>
            <button
              className="composer__attach composer__add-trigger"
              onClick={() => {
                setThinkingMenuOpen(false);
                setAddMenuOpen(open => {
                  const next = !open;
                  if (!next) setMcpPickerOpen(false);
                  return next;
                });
              }}
              disabled={!currentModel || isBusy || (!modeSupportsMcp && (!canAttach || imageAttachmentLimitReached))}
              title={t('Add files, photos, or tools')}
              aria-label={t('Add files, photos, or tools')}
              aria-haspopup={mcpPickerOpen ? 'dialog' : 'menu'}
              aria-expanded={addMenuOpen}
            >
              <Icon name="plus" size={20} />
            </button>
            {addMenuOpen && !mcpPickerOpen && (
              <div className="composer__add-menu" role="menu" aria-label={t('Add to chat')}>
                <button
                  type="button"
                  className="composer__add-row"
                  role="menuitem"
                  onClick={() => {
                    fileInputRef.current?.click();
                    setAddMenuOpen(false);
                  }}
                  disabled={!canAttach || !currentModel || isBusy || imageAttachmentLimitReached}
                >
                  <span className="composer__add-icon"><Icon name="paperclip" size={16} /></span>
                  <span className="composer__add-text">
                    <strong>{t('Add files')}</strong>
                    <small>{isOpenMossCloneMode
                      ? 'WAV audio file'
                      : currentCapability === 'model3d'
                        ? 'PNG, JPEG, BMP, or GIF image'
                        : acceptsImageAttachments && acceptsAudioAttachments
                          ? 'Images and audio files'
                          : acceptsImageAttachments
                            ? 'Images'
                            : acceptsAudioAttachments
                              ? 'Audio files'
                              : 'Not available for this model'}</small>
                  </span>
                </button>
                <button
                  type="button"
                  className={`composer__add-row composer__add-row--web-search${webSearchEnabled ? ' is-active' : ''}`}
                  role="menuitemcheckbox"
                  aria-checked={webSearchEnabled}
                  onClick={() => { void handleWebSearchToggle(); }}
                  disabled={!modeSupportsMcp || toolsUnavailable || webSearchToggleBusy ||
                    (!selectedMcpServerIdSet.has(LEMONADE_MCP_SERVER_ID) && selectedMcpServerIds.length >= MAX_MCP_SERVER_SELECTION)}
                >
                  <span className="composer__add-icon"><Icon name="globe" size={16} /></span>
                  <span className="composer__add-text">
                    <strong>{t('Web search tool')}</strong>
                    <small>{webSearchEnabled ? t('On · Sends queries to the web') : t('Off · Enable external web search')}</small>
                  </span>
                  <span className={`composer__web-search-switch${webSearchEnabled ? ' is-on' : ''}`} aria-hidden="true">
                    <span />
                  </span>
                </button>
                {webSearchToggleError && <div className="composer__add-error" role="alert">{webSearchToggleError}</div>}
                <div className="composer__add-tools-row" role="group" aria-label={t('Tools')}>
                  <button
                    type="button"
                    className={`composer__add-row composer__add-tools-open${mcpPickerOpen ? ' is-active' : ''}`}
                    role="menuitem"
                    data-mcp-entry="tools"
                    onClick={openMcpPicker}
                    disabled={!modeSupportsMcp || toolsUnavailable}
                    aria-label={t('Tools')}
                    aria-haspopup="dialog"
                  >
                    <span className="composer__add-icon"><Icon name="tools" size={16} /></span>
                    <span className="composer__add-text">
                      <strong>{t('Tools')}</strong>
                      <small>{toolsUnavailable
                        ? 'Unavailable for imported webpage context'
                        : useMcp
                          ? `${selectedMcpToolCount} selected · Lemonade and external MCP`
                          : 'Lemonade tools and external MCP servers'}</small>
                    </span>
                  </button>
                  <button
                    type="button"
                    className="composer__add-tools-toggle"
                    role="menuitemcheckbox"
                    aria-checked={useMcp && modeSupportsMcp}
                    aria-label={t('Tools for this chat')}
                    title={t('Tools for this chat')}
                    onClick={() => persistMcpEnabled(!useMcp)}
                    disabled={!modeSupportsMcp || toolsUnavailable}
                  >
                    <span className={`composer__web-search-switch${useMcp && modeSupportsMcp ? ' is-on' : ''}`} aria-hidden="true">
                      <span />
                    </span>
                  </button>
                </div>
              </div>
            )}
            {addMenuOpen && mcpPickerOpen && !toolsUnavailable && (
              <div
                className="composer__mcp-modal"
                onMouseDown={event => {
                  if (event.target === event.currentTarget) closeMcpPicker();
                }}
              >
                <div
                  className="composer__mcp-menu composer__mcp-menu--modal"
                  role="dialog"
                  aria-modal="true"
                  aria-labelledby="composer-mcp-dialog-title"
                  onKeyDown={event => {
                    if (event.key === 'Escape') {
                      event.preventDefault();
                      closeMcpPicker();
                    }
                  }}
                >
                  <button ref={mcpBackButtonRef} type="button" className="composer__mcp-back" onClick={closeMcpPicker} aria-label={t('Back to add to chat options')}>
                    <span aria-hidden="true">←</span>
                    <span>{t('Back')}</span>
                  </button>
                  <div className="composer__mcp-header">
                    <div className="composer__mcp-master">
                      <span>
                        <strong id="composer-mcp-dialog-title">{t('Tools for this chat')}</strong>
                        <small>{selectedMcpServerIds.length} server{selectedMcpServerIds.length === 1 ? '' : 's'} · {selectedMcpToolCount} tool{selectedMcpToolCount === 1 ? '' : 's'}</small>
                      </span>
                    </div>
                    <button type="button" className="btn btn--ghost" onClick={resetMcpSelection}>{t('Built-in default')}</button>
                  </div>
                  <div className="composer__mcp-tabs" role="tablist" aria-label={t('Tool providers')}>
                    <button
                      type="button"
                      role="tab"
                      aria-selected={mcpPickerTab === 'lemonade'}
                      className={`composer__mcp-tab${mcpPickerTab === 'lemonade' ? ' is-active' : ''}`}
                      onClick={() => setMcpPickerTab('lemonade')}
                    >
                      {t('Lemonade tools')}
                    </button>
                    <button
                      type="button"
                      role="tab"
                      aria-selected={mcpPickerTab === 'external'}
                      className={`composer__mcp-tab${mcpPickerTab === 'external' ? ' is-active' : ''}`}
                      onClick={() => setMcpPickerTab('external')}
                    >
                      {t('External MCP servers')}
                    </button>
                  </div>
                  {mcpPickerLoading ? (
                    <p className="composer__mcp-empty">{t('Loading MCP tools…')}</p>
                  ) : mcpPickerError ? (
                    <div className="composer__mcp-error" role="alert">{mcpPickerError}</div>
                  ) : visibleMcpOptions.length === 0 ? (
                    <p className="composer__mcp-empty">
                      {mcpPickerTab === 'external' ? t('No external MCP servers are connected.') : t('No Lemonade tools available.')}
                    </p>
                  ) : (
                    <div className="composer__mcp-servers">
                      {visibleMcpOptions.map(server => {
                        const serverSelected = selectedMcpServerIdSet.has(server.id);
                        return (
                          <section key={server.id} className={`composer__mcp-server${serverSelected ? ' is-selected' : ''}`}>
                            <label className="composer__mcp-server-row">
                              <input
                                type="checkbox"
                                checked={serverSelected}
                                disabled={!useMcp || (!serverSelected && selectedMcpServerIds.length >= MAX_MCP_SERVER_SELECTION)}
                                onChange={() => handleMcpServerToggle(server)}
                              />
                              <span className={`composer__mcp-status${server.connected ? ' is-connected' : ''}`} aria-hidden="true" />
                              <span className="composer__mcp-server-text">
                                <strong>{server.name}</strong>
                                <small>{server.transport === 'builtin'
                                  ? 'Built in'
                                  : `${server.transport === 'streamable-http' ? 'HTTP endpoint' : 'Local process'} · ${server.status}`} · {server.toolOptions.length || server.tools} tool{(server.toolOptions.length || server.tools) === 1 ? '' : 's'}</small>
                              </span>
                            </label>
                            {serverSelected && (
                              <div className="composer__mcp-tools">
                                {server.toolOptions.length === 0 ? (
                                  <p className="composer__mcp-empty">{t('No tools discovered for this server.')}</p>
                                ) : server.toolOptions.map(tool => {
                                  const toolSelected = selectedMcpToolNameSet.has(tool.runtimeName);
                                  return (
                                    <label key={tool.runtimeName} className="composer__mcp-tool" title={tool.description || tool.title || tool.name}>
                                      <input
                                        type="checkbox"
                                        checked={toolSelected}
                                        disabled={!useMcp}
                                        onChange={() => handleMcpToolToggle(server, tool.runtimeName)}
                                      />
                                      <span>
                                        <strong>{tool.runtimeName === WEB_SEARCH_TOOL_NAME ? t('Web search') : (tool.title || tool.name)}</strong>
                                        {tool.runtimeName !== tool.name && <small>{tool.runtimeName}</small>}
                                      </span>
                                    </label>
                                  );
                                })}
                              </div>
                            )}
                          </section>
                        );
                      })}
                    </div>
                  )}
                  <div className="composer__mcp-footer">
                    <button type="button" className="btn btn--ghost" onClick={() => persistMcpSelection(selectedMcpServerIds, null)} disabled={selectedMcpToolNames === null}>{t('Select default tools for selected servers')}</button>
                  </div>
                </div>
              </div>
            )}
          </div>
          {webSearchEnabled && (
            <span className="composer__web-search-status" role="img" aria-label={t('Web search active')} title={t('Web search active')}>
              <Icon name="globe" size={16} aria-hidden="true" />
            </span>
          )}
          <input
            ref={fileInputRef}
            type="file"
            accept={fileAccept}
            multiple={!isOpenMossCloneMode && !(currentCapability === 'audio' && !modeSupportsChatCompletions) && !(currentCapability === 'image' && imageMode === 'edit') && currentCapability !== 'model3d'}
            style={{ display: 'none' }}
            onChange={handleFileSelect}
          />
          <textarea
            ref={inputRef}
            className="composer__input"
            placeholder={composerPlaceholder}
            value={inputValue}
            onChange={e => setInputValue(e.target.value)}
            onKeyDown={handleKeyDown}
            onPaste={handlePaste}
            disabled={isBusy}
            rows={1}
            aria-label={t('Message')}
          />
          {modeSupportsChatCompletions && (
            <div
              className="composer__thinking"
              ref={thinkingMenuRef}
              onKeyDown={event => {
                if (event.key !== 'Escape' || !thinkingMenuOpen) return;
                event.preventDefault();
                setThinkingMenuOpen(false);
                thinkingTriggerRef.current?.focus();
              }}
            >
              <button
                ref={thinkingTriggerRef}
                type="button"
                className="composer__thinking-trigger"
                onClick={() => {
                  setAddMenuOpen(false);
                  setMcpPickerOpen(false);
                  setThinkingMenuOpen(open => !open);
                }}
                disabled={isBusy}
                aria-label={t('Thinking: {state}', { state: t(chatThinkingLabel(thinkingMode)) })}
                aria-haspopup="menu"
                aria-expanded={thinkingMenuOpen}
              >
                <span>{t('Thinking: {state}', { state: t(chatThinkingLabel(thinkingMode)) })}</span>
                <Icon name="chevron-down" size={12} aria-hidden="true" />
              </button>
              {!thinkingMenuOpen && (
                <div className="composer__thinking-tooltip" role="tooltip" aria-hidden="true">
                  <span>{t('Reasoning')}</span>
                  <kbd>Ctrl ⇧ M</kbd>
                </div>
              )}
              {thinkingMenuOpen && (
                <div className="composer__thinking-menu">
                  {hasNativeThinkingEfforts && (
                    <div className="composer__thinking-menu-header">
                      <span className="composer__thinking-option-label">{t('Reasoning effort')}</span>
                      <span className="composer__thinking-option-description" id={thinkingMenuDescriptionId}>
                        {t("Controls the model's reasoning effort.")}
                      </span>
                    </div>
                  )}
                  <div
                    className="composer__thinking-menu-items"
                    role="menu"
                    aria-label={t('Reasoning')}
                    aria-describedby={hasNativeThinkingEfforts ? thinkingMenuDescriptionId : undefined}
                  >
                    {thinkingModes.map(mode => {
                      const selected = thinkingMode === mode;
                      const description = chatThinkingDescription(mode);
                      return (
                        <button
                          key={mode}
                          type="button"
                          role="menuitemradio"
                          aria-checked={selected}
                          className={`composer__thinking-option${description ? ' has-description' : ''}${selected ? ' is-selected' : ''}`}
                          onClick={() => selectThinkingMode(mode)}
                        >
                          <span className="composer__thinking-option-copy">
                            <span className="composer__thinking-option-label">{mode === 'normal' ? t('Thinking') : t(chatThinkingLabel(mode))}</span>
                            {description && (
                              <span className="composer__thinking-option-description">{t(description)}</span>
                            )}
                          </span>
                          {selected && <Icon name="check" size={13} aria-hidden="true" />}
                        </button>
                      );
                    })}
                  </div>
                </div>
              )}
            </div>
          )}
          {(supportsDictation || supportsRealtimeAudio || isLiveRecording) && (
            <button
              className={`composer__mic${isLiveRecording ? ' composer__mic--recording' : ''}`}
              onClick={isLiveRecording ? handleMicStop : handleMicStart}
              disabled={!currentModel || !!micPreparation || (!supportsDictation && !supportsRealtimeAudio && !isLiveRecording) || ((isStreaming || capabilityBusy) && !isLiveRecording)}
              title={isLiveRecording ? t('Stop microphone') : supportsDictation
                ? (currentCapability === 'chat'
                  ? t('Dictate speech into the chat draft (uses a transcription model)')
                  : t('Dictate message'))
                : t('Start live audio transcription')}
              aria-label={isLiveRecording ? t('Stop microphone') : supportsDictation ? t('Dictate message') : t('Start live audio transcription')}
              aria-pressed={isLiveRecording}
            >
              <Icon name={isLiveRecording ? 'stop' : supportsDictation ? 'mic' : 'audio'} size={16} />
            </button>
          )}
          {isStreaming || videoStoppable ? (
            <button className="composer__stop" onClick={handleStop} aria-label={t('Stop generating')} title={t('Stop')}><Icon name="stop" size={16} /></button>
          ) : (
            <button
              className="composer__send"
              onClick={() => handleSend()}
              disabled={!canSubmit}
              aria-label={t('Send')}
            ><Icon name="send" size={16} /></button>
          )}
        </div>
        </div>
        <div className="composer__hint">{composerHint}</div>
        {toolsUnavailable && (
          <div className="composer__hint" role="status">
            {incomingPromptPending
              ? 'Imported webpage content: tools are unavailable for this prompt. Clear it or open another chat to use tools.'
              : 'Imported webpage content: tools are unavailable in this conversation. Start a new chat to use tools.'}
          </div>
        )}
      </div>
      </div>
      <div aria-live="assertive" aria-atomic="true" className="sr-only">
        {streamStatus}
      </div>
      <div aria-live="polite" aria-atomic="false" className="sr-only">
        {liveText}
      </div>
    </>
  );
};

/* ─── Empty state ─────────────────────────────────────── */

interface EmptyStateProps {
  loadedModels: LoadedModel[];
  currentModel: string | null;
  showLoadedOverview: boolean;
  onModelSelect: (model: string) => void;
  onOpenModelDetails: (model: string) => void;
  onUnloadModel: (model: string) => void;
  unloadingModel: string | null;
  onChipClick: (text: string) => void;
  modelInfos: ModelInfo[];
  onRefresh: () => void | Promise<void>;
}

const EmptyState: React.FC<EmptyStateProps> = ({
  loadedModels,
  currentModel,
  showLoadedOverview,
  onModelSelect,
  onOpenModelDetails,
  onUnloadModel,
  unloadingModel,
  onChipClick,
  modelInfos,
  onRefresh,
}) => {
  const { t } = useI18n();
  const togglePinnedModel = async (model: LoadedModel) => {
    const api = await getApiClient();
    await api.setModelPinned(model.model_name, model.pinned !== true);
    await Promise.resolve(onRefresh());
  };

  return (
    <>
      {!(showLoadedOverview && loadedModels.length > 0) && (
      <div className="hero">
        <h1 className="hero__title">{t('Get to know Lemonade')}</h1>
        <p className="hero__subtitle">
          {loadedModels.length > 0
            ? t('{count} models ready. Ask a question or explore what Lemonade can do.', { count: loadedModels.length })
            : t('Ask a question to learn how Lemonade works and get started with your first model.')}
        </p>

        <div className="chips" role="list">
          <button className="chip" role="listitem" onClick={() => onChipClick(t('How do I get started with Lemonade?'))}>
            <span className="chip__icon" aria-hidden="true"><Icon name="info" size={16} /></span>
            {t('How do I use Lemonade?')}
          </button>
          <button className="chip" role="listitem" onClick={() => onChipClick(t('How do I download and load a model in Lemonade?'))}>
            <span className="chip__icon" aria-hidden="true"><Icon name="download" size={16} /></span>
            {t('How do I add a model?')}
          </button>
          <button className="chip" role="listitem" onClick={() => onChipClick(t('What are Lemonade tools, and how do I use them?'))}>
            <span className="chip__icon" aria-hidden="true"><Icon name="tools" size={16} /></span>
            {t('What are Lemonade tools?')}
          </button>
          <button className="chip" role="listitem" onClick={() => onChipClick(t('What can my hardware run well with Lemonade?'))}>
            <span className="chip__icon" aria-hidden="true"><Icon name="gauge" size={16} /></span>
            {t('What can my hardware run?')}
          </button>
        </div>
      </div>
      )}

      {showLoadedOverview && loadedModels.length > 0 && (
        <section className="loaded-overview" aria-labelledby="loaded-overview-title">
          <header className="loaded-overview__header">
            <h2 id="loaded-overview-title" className="loaded-overview__title">{t('Loaded now')}</h2>
            <p className="loaded-overview__subtitle">
              {t('{count} models ready for use', { count: loadedModels.length })}
            </p>
          </header>

          <div className="loaded-overview__list" role="list" aria-label={t('Loaded models')}>
            {loadedModels.map(model => {
              const modelInfo = findModelInfoByName(modelInfos, model.model_name);
              const capability = modelInfo ? capabilityFromModelInfo(modelInfo) : capabilityFromLoaded(model);
              const audioInput = modelSupportsChatAudioInput(modelInfo, model);
              const modeLabel = modelModeDisplayLabel(capability, audioInput, model.recipe);
              const taskColor = capabilityColor(isRouterRecipe(model.recipe) ? 'router' : capability);
              const selectable = canSelectInComposer(model) || isComposerSelectableCapability(capability);
              const isActive = currentModel === model.model_name;
              const isUnloading = unloadingModel === model.model_name;
              const isPinned = model.pinned === true;
              const sizeLabel = loadedOverviewSizeLabel(modelInfo);
              const deviceLabel = loadedOverviewDeviceLabel(model);

              return (
                <article
                  className={`loaded-overview__row${isActive ? ' loaded-overview__row--selected' : ''}${selectable && !isActive && !isUnloading ? ' loaded-overview__row--selectable' : ''}${isUnloading ? ' loaded-overview__row--busy' : ''}`}
                  key={model.model_name}
                  role="listitem"
                  aria-label={`${model.model_name}, ${modeLabel}${deviceLabel ? `, ${deviceLabel}` : ''}${sizeLabel ? `, ${sizeLabel}` : ''}${isPinned ? ', pinned' : ''}${isActive ? ', selected' : ''}${isUnloading ? ', unloading' : ''}`}
                  onClick={() => {
                    if (selectable && !isActive && !isUnloading) onModelSelect(model.model_name);
                  }}
                >
                  <div
                    className="loaded-overview__task"
                    style={taskColor ? ({ '--loaded-task-color': taskColor } as React.CSSProperties) : undefined}
                  >
                    <span className="loaded-overview__task-icon" aria-hidden="true">
                      <ModelModeIcons capability={capability} recipe={model.recipe} audioInput={audioInput} size={40} />
                    </span>
                  </div>

                  <div className="loaded-overview__identity">
                    <div className="loaded-overview__name-line">
                      <span className="loaded-overview__name" title={model.model_name}>{model.model_name}</span>
                      <button
                        type="button"
                        className="loaded-overview__details-link"
                        onClick={event => {
                          event.stopPropagation();
                          onOpenModelDetails(model.model_name);
                        }}
                        aria-label={`Open ${model.model_name} model details`}
                        title={`Open ${model.model_name} in Models`}
                      >
                        <Icon name="model-details" size={14} aria-hidden="true" />
                      </button>
                    </div>
                    <div className="loaded-overview__meta-line">
                      <span
                        className="loaded-overview__meta-capability"
                        style={taskColor ? { color: taskColor } : undefined}
                      >
                        {modeLabel}
                      </span>
                      {deviceLabel && (
                        <span className="loaded-overview__meta-item" title={`Runtime device: ${deviceLabel}`}>
                          {deviceLabel}
                        </span>
                      )}
                      {sizeLabel && (
                        <span className="loaded-overview__meta-item" title={t('Known model size')}>
                          {sizeLabel}
                        </span>
                      )}
                    </div>
                  </div>

                  <button
                    type="button"
                    className={`loaded-overview__pin${isPinned ? ' loaded-overview__pin--active' : ''}`}
                    onClick={event => {
                      event.stopPropagation();
                      void togglePinnedModel(model);
                    }}
                    aria-label={isPinned ? `Unpin ${model.model_name}` : `Pin ${model.model_name}`}
                    aria-pressed={isPinned}
                    title={isPinned ? `Unpin ${model.model_name}` : `Pin ${model.model_name}`}
                  >
                    <Icon name="pin" size={16} aria-hidden="true" />
                  </button>

                  <div className="loaded-overview__selection">
                    {isActive ? (
                      <span className="loaded-overview__selection-pill loaded-overview__selection-pill--selected" aria-current="true">
                        {t('Selected')}
                      </span>
                    ) : selectable ? (
                      <button
                        type="button"
                        className="loaded-overview__selection-pill loaded-overview__selection-pill--use"
                        onClick={event => {
                          event.stopPropagation();
                          onModelSelect(model.model_name);
                        }}
                        disabled={isUnloading}
                      >
                        {t('Use')}
                      </button>
                    ) : (
                      <span className="loaded-overview__selection-pill loaded-overview__selection-pill--selected">
                        {t('Loaded')}
                      </span>
                    )}
                  </div>

                  <button
                    type="button"
                    className="loaded-overview__unload"
                    onClick={event => {
                      event.stopPropagation();
                      onUnloadModel(model.model_name);
                    }}
                    disabled={isUnloading}
                    aria-label={isUnloading ? `Unloading ${model.model_name}` : `Unload ${model.model_name}`}
                    title={isUnloading ? 'Unloading…' : `Unload ${model.model_name}`}
                  >
                    <Icon name={isUnloading ? 'clock' : 'eject'} size={20} aria-hidden="true" />
                  </button>
                </article>
              );
            })}
          </div>
        </section>
      )}
    </>
  );
};

/* ─── Message bubble ──────────────────────────────────── */

/* ── Tool call indicator ─────────────────────────────────── */

const TOOL_LABELS: Record<string, string> = {
  list_models: 'List models',
  get_model_info: 'Get model info',
  load_model: 'Load model',
  unload_model: 'Unload model',
  get_loaded_models: 'Get loaded models',
  get_server_health: 'Server health',
  pull_model: 'Pull model',
  delete_model: 'Delete model',
  get_system_info: 'System info',
  list_backends: 'List backends',
  install_backend: 'Install backend',
  ask_question: 'Asking you',
};

const ToolCallsDisplay: React.FC<{ calls: ToolCallEntry[]; onOptionSelect?: (text: string) => void }> = ({ calls, onOptionSelect }) => {
  const { t } = useI18n();
  // Track which choice was selected per call index. Map key is the call's position in the array.
  const [selections, setSelections] = useState<Map<number, string>>(() => new Map());

  if (calls.length === 0) return null;
  return (
    <div className="message__tool-calls">
      {calls.map((tc, i) => {
        // Render ask_question as interactive buttons directly from tool call data
        if (tc.name === 'ask_question' && tc.rawArgs && tc.status === 'done') {
          try {
            const parsed = JSON.parse(tc.rawArgs);
            const question = parsed.question || '';
            const choices: string[] = parsed.choices || [];
            const allowCustom = parsed.allowCustom !== false;
            const selectedChoice = selections.get(i);
            const handleSelect = (choice: string) => {
              if (selectedChoice) return;
              setSelections(prev => new Map(prev).set(i, choice));
              onOptionSelect?.(choice);
            };
            return (
              <div key={i} className="options-block">
                {question && <div className="options-block__question">{question}</div>}
                <div className="options-block__choices">
                  {choices.map((choice: string, ci: number) => (
                    <button
                      key={ci}
                      className={`options-block__btn${selectedChoice === choice ? ' options-block__btn--selected' : ''}`}
                      disabled={!!selectedChoice && selectedChoice !== choice}
                      aria-pressed={selectedChoice === choice}
                      onClick={() => handleSelect(choice)}
                    >
                      {selectedChoice === choice ? '\u2713 ' : ''}{choice}
                    </button>
                  ))}
                </div>
                {selectedChoice && (
                  <div className="options-block__confirmation">✓ You chose: {selectedChoice}</div>
                )}
                {!selectedChoice && allowCustom && (
                  <div className="options-block__custom">
                    <input className="options-block__input" placeholder={t('Or type your own…')}
                      onKeyDown={e => { if (e.key === 'Enter' && (e.target as HTMLInputElement).value.trim()) { handleSelect((e.target as HTMLInputElement).value.trim()); } }} />
                    <button className="options-block__submit" onClick={e => {
                      const input = (e.target as HTMLElement).previousElementSibling as HTMLInputElement;
                      if (input?.value.trim()) handleSelect(input.value.trim());
                    }}>{t('Send')}</button>
                  </div>
                )}
              </div>
            );
          } catch { /* fall through to normal display */ }
        }
        return (
          <details key={i} className={`message__tool-call message__tool-call--${tc.status}`}>
            <summary>
              <span className="message__tool-call-icon">{tc.status === 'running' ? <Icon name="clock" size={13} /> : tc.status === 'error' ? <Icon name="x" size={13} /> : <Icon name="check" size={13} />}</span>
              <span className="message__tool-call-name">{TOOL_LABELS[tc.name] || tc.name}</span>
              {tc.args && <span className="message__tool-call-args">{tc.args}</span>}
            </summary>
            {tc.result && <div className="message__tool-call-result">{tc.result}</div>}
          </details>
        );
      })}
    </div>
  );
};

/* ── Message bubble ──────────────────────────────────────── */

function imageDownloadExtension(src: string): string {
  const subtype = /^data:image\/([^;,]+)/i.exec(src)?.[1]?.toLowerCase();
  if (subtype) {
    if (subtype === 'jpeg' || subtype === 'pjpeg') return 'jpg';
    if (subtype === 'svg+xml') return 'svg';
    if (subtype === 'x-icon' || subtype === 'vnd.microsoft.icon') return 'ico';
    if (/^[a-z0-9]+$/.test(subtype)) return subtype;
  }
  const path = src.split(/[?#]/, 1)[0];
  return /\.(png|jpe?g|webp|gif|bmp|avif|svg|tiff?|heic|heif)$/i.exec(path)?.[1]?.toLowerCase() || 'png';
}

function imageDownloadName(src: string, name: string | undefined, fallbackStem: string): string {
  const stem = (name || '').replace(/\.[a-z0-9]+$/i, '') || fallbackStem;
  return `${stem}.${imageDownloadExtension(src)}`.replace(/[^a-z0-9._-]+/gi, '-');
}

async function downloadImage(src: string, filename: string): Promise<void> {
  if (src.startsWith('data:')) {
    downloadBlob(blobFromDataUrl(src), filename);
    return;
  }
  const response = await fetch(src);
  if (!response.ok) throw new Error(`Image download failed (${response.status}).`);
  downloadBlob(await response.blob(), filename);
}

type CopyState = 'idle' | 'copied' | 'failed';

const CopyButton: React.FC<{ text: string; disabled?: boolean }> = ({ text, disabled }) => {
  const { t } = useI18n();
  const [state, setState] = useState<CopyState>('idle');
  const resetTimerRef = useRef<number | null>(null);

  useEffect(() => () => {
    if (resetTimerRef.current) window.clearTimeout(resetTimerRef.current);
  }, []);

  const handleCopy = () => {
    void copyTextToClipboard(text)
      .then(() => setState('copied'))
      .catch(() => setState('failed'))
      .finally(() => {
        if (resetTimerRef.current) window.clearTimeout(resetTimerRef.current);
        resetTimerRef.current = window.setTimeout(() => setState('idle'), 2000);
      });
  };

  return (
    <button
      type="button"
      className={`message__action${state === 'idle' ? '' : ` message__action--${state}`}`}
      onClick={handleCopy}
      disabled={disabled}
    >
      <Icon name={state === 'copied' ? 'check' : 'copy'} size={13} />
      <span aria-live="polite">{state === 'copied' ? t('Copied') : state === 'failed' ? t('Copy failed') : t('Copy')}</span>
    </button>
  );
};

const MessageBubble: React.FC<{ message: Message; activeModel: ModelSnapshot | null; userLabel: string; defaultThinkingOpen?: boolean; onOptionSelect?: (text: string) => void; onRetry?: () => void; onSpeak?: () => void; onEditUser?: (text: string) => void; onResumeVideo?: () => void; onBranch?: () => void }> = ({ message, activeModel, userLabel, defaultThinkingOpen = false, onOptionSelect, onRetry, onSpeak, onEditUser, onResumeVideo, onBranch }) => {
  const { t } = useI18n();
  const [thinkingOpen, setThinkingOpen] = useState(defaultThinkingOpen);
  const [isEditing, setIsEditing] = useState(false);
  const [editDraft, setEditDraft] = useState(message.content || '');
  const [failedImageIndex, setFailedImageIndex] = useState<number | null>(null);

  useEffect(() => {
    if (!isEditing) setEditDraft(message.content || '');
  }, [isEditing, message.content]);

  const branchAction = onBranch && (
    <button type="button" className="message__action" onClick={onBranch}>
      <Icon name="git-branch-plus" size={13} /> {t('Branch conversation')}
    </button>
  );

  if (message.role === 'user') {
    const saveEdit = () => {
      const trimmed = editDraft.trim();
      if (!trimmed) return;
      setIsEditing(false);
      onEditUser?.(trimmed);
    };
    return (
      <article className="message message--user">
        <div className="message__avatar">{userLabel.charAt(0).toUpperCase()}</div>
        <div className="message__body">
          <div className="message__author">{userLabel}</div>
          {message.images && message.images.length > 0 && (
            <div className="message__images">
              {message.images.map((src, i) => (
                <img key={i} src={src} alt={`Attached image ${i + 1}`} className="message__image" />
              ))}
            </div>
          )}
          {message.audioName && (
            <div className="message__file-chip"><Icon name="mic" size={13} /> {message.audioName}</div>
          )}
          {isEditing ? (
            <div className="message__edit">
              <textarea
                className="message__edit-input"
                value={editDraft}
                onChange={event => setEditDraft(event.target.value)}
                rows={Math.max(3, Math.min(10, editDraft.split('\n').length + 1))}
                autoFocus
              />
              <div className="message__edit-actions">
                <button type="button" className="message__action" onClick={saveEdit} disabled={!editDraft.trim()}><Icon name="send" size={13} /> {t('Save & resend')}</button>
                <button type="button" className="message__action" onClick={() => { setEditDraft(message.content || ''); setIsEditing(false); }}><Icon name="x" size={13} /> {t('Cancel')}</button>
              </div>
            </div>
          ) : message.content ? (
            <div className="message__content message__content--user">
              <MarkdownMessage content={message.content} />
            </div>
          ) : null}
          {!isEditing && (message.content || onBranch) && (
            <div className="message__actions" aria-label={t('Message actions')}>
              {message.content && <CopyButton text={message.content} />}
              {onEditUser && message.content && (
                <button type="button" className="message__action" onClick={() => setIsEditing(true)}>
                  <Icon name="edit" size={13} /> {t('Edit & resend')}
                </button>
              )}
              {branchAction}
            </div>
          )}
        </div>
      </article>
    );
  }

  const displayModel = message.model || activeModel;
  const articleClass = `message message--assistant${message.isError ? ' message--error' : ''}`;

  return (
    <article className={articleClass}>
      <div className="message__avatar">
        {message.isError ? '!' : modelInitial(displayModel)}
      </div>
      <div className="message__body">
        <div className="message__author-row">
          <div className="message__author">{message.isError ? 'Lemonade' : modelDisplayName(displayModel)}</div>
        </div>
        {message.thinking && (
          <details
            className="message__thinking"
            open={thinkingOpen}
            onToggle={e => setThinkingOpen((e.target as HTMLDetailsElement).open)}
          >
            <summary>{t('Reasoning')}{reasoningSummary(message.stats)}</summary>
            <div className="message__thinking-content">
              <MarkdownMessage content={message.thinking} />
            </div>
          </details>
        )}
        {message.toolCalls && <ToolCallsDisplay calls={message.toolCalls} onOptionSelect={onOptionSelect} />}
        {message.content && <MarkdownMessage content={message.content} onOptionSelect={onOptionSelect} />}
        {message.completionWarning && <p role="alert">{message.completionWarning}</p>}
        {message.generatedImages && message.generatedImages.length > 0 && (
          <div className="message__images message__images--generated">
            {message.generatedImages.map((src, i) => (
              <div key={i} className="message__image-item">
                <img src={src} alt={`Generated image ${i + 1}`} className="message__image message__image--generated" />
                <button
                  type="button"
                  className={`message__image-download${failedImageIndex === i ? ' message__image-download--failed' : ''}`}
                  onClick={() => {
                    const filename = imageDownloadName(src, message.generatedImageNames?.[i], `${displayModel?.name || 'lemonade-image'}-${i + 1}`);
                    setFailedImageIndex(null);
                    void downloadImage(src, filename).catch(() => setFailedImageIndex(i));
                  }}
                  title={failedImageIndex === i ? t('Retry download') : t('Download')}
                  aria-label={`${failedImageIndex === i ? t('Retry download') : t('Download')} ${t('Image')} ${i + 1}`}
                >
                  <Icon name={failedImageIndex === i ? 'rotate-ccw' : 'download'} size={16} />
                </button>
                {failedImageIndex === i && (
                  <span className="message__image-download-status" role="alert">{t('Failed')}</span>
                )}
              </div>
            ))}
          </div>
        )}
        {message.audioUrl && (
          <div className="message__audio">
            <audio controls src={message.audioUrl}>{t('Your browser does not support audio playback.')}</audio>
            <a
              href={message.audioUrl}
              download={(message.audioName || `${displayModel?.name || 'lemonade-audio'}.wav`).replace(/[^a-z0-9._-]+/gi, '-')}
              className="message__action message__audio-download"
            >
              <Icon name="download" size={13} /> {t('Download audio')}
            </a>
          </div>
        )}
        {message.videoUrl && (
          <div className="message__video">
            <video controls loop playsInline src={message.videoUrl}>{t('Your browser does not support video playback.')}</video>
            <a
              href={message.videoUrl}
              download={(message.videoName || `${displayModel?.name || 'lemonade-video'}.webm`).replace(/[^a-z0-9._-]+/gi, '-')}
              className="message__action message__video-download"
            >
              <Icon name="download" size={13} /> {t('Download video')}
            </a>
          </div>
        )}
        {message.model3dUrl && (
          <Suspense fallback={<div className="model3d-viewer model3d-viewer--loading" role="status">{t('Preparing 3D result…')}</div>}>
            <Model3DResult src={message.model3dUrl} name={message.model3dName || displayModel?.name} />
          </Suspense>
        )}
        {message.stats && (
          <div className="message__metrics">
            {Number(message.stats.tps) > 0 && <span>{message.stats.tpsEstimated ? '≈' : ''}{message.stats.tps} tok/s</span>}
            {message.stats.ttft && <span>{(Number(message.stats.ttft) / 1000).toFixed(2)}s TTFT</span>}
            <span>{message.stats.context?.completionEstimated ? '≈' : ''}{message.stats.context?.completionTokens ?? message.stats.tokens} tokens</span>
            {message.stats.route && String((message.stats.route as any).route_to || '').trim() && (
              <span title={`Router route: ${String((message.stats.route as any).matched_rule || 'default')}`}>
                Routed → {String((message.stats.route as any).route_to)}
              </span>
            )}
          </div>
        )}
        <div className="message__actions" aria-label={t('Message actions')}>
          <CopyButton text={message.content || message.thinking || ''} disabled={!(message.content || message.thinking)} />
          {onSpeak && (
            <button type="button" className="message__action" onClick={onSpeak}>
              <Icon name="tts" size={13} /> {t('Read aloud')}
            </button>
          )}
          {onResumeVideo && (
            <button type="button" className="message__action" onClick={onResumeVideo}>
              <Icon name="play" size={13} /> {t('Resume video')}
            </button>
          )}
          {onRetry && (
            <button type="button" className="message__action" onClick={onRetry}>
              ↻ {t('Retry')}
            </button>
          )}
          {branchAction}
        </div>
      </div>
    </article>
  );
};

export default ChatView;
