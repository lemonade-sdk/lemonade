import React, { Suspense, useState, useEffect, useCallback, useMemo, useRef } from 'react';
import api, { LemonadeRequestError, ModelInfo, LoadedModel, PullCallbacks, PullVariantsResult, HFModelResult, ModelRegistryProvider, searchHuggingFace, searchModelScope, friendlyErrorMessage, type ModelLoadArgumentSource } from '../api';
import { copyTextToClipboard } from '../clipboard';
import { capabilityFromModelInfo, modelCapabilityTags, modelSupportsChatImageInput } from '../modelCapabilities';
import { Icon } from './Icon';
import { storageKey } from '../storage';
import { CUSTOM_CAPABILITIES, CustomModelCapability, normalizeModelName, generatedLabelsFor, buildCustomModelRecord, CustomOmniToolDefinition, customLoadOptions, customModelToModelInfo, customRegistrationOptions, customImageCompanionCheckpoints, customImagePurpose, customImageLabelsForPurpose, type CustomImagePurpose, exportCustomModelsPayload, parseCustomModelsImport, type CustomOmniToolTargetType } from '../features/customModels/customModelStore';
import { getCollectionComponents, isCollectionModel, isCollectionFullyDownloaded, withVirtualLoadedCollections } from '../features/collections/collectionModels';
import {
  detectHuggingFaceBackend,
  isCompatibleHuggingFaceRecipe,
  isCompatibleHuggingFaceVariantResult,
  isStrataGguf,
} from '../features/models/huggingFaceSearch';
import { DEFAULT_CONTEXT_SIZE } from '../modelConfiguration';
import { canAddEngineVariant, collectCompanionCheckpoints, companionCheckpointFields, engineVariantGroups, modelCompanionCheckpoints, variantNameTaken, variantSource, type VariantSource } from '../features/models/engineVariants';
import { DownloadListItem, activeDownloadForModel, downloadStore, isDownloadActive } from '../features/downloadManager/downloadStore';
import { isModelSyncRunning, modelSyncFailureText, modelSyncStore, openServerLogs, type ModelSyncSnapshot } from '../features/models/modelSyncStore';
import { ModelListPanel, capabilityTagIconTarget, modelIsCustom, modelMatchesBackends, modelMatchesTags, modelMatchesTasks } from './ModelListPanel';
import type { FilterTab, PrimaryFilter } from './ModelListPanel';
import { ModelNavRail } from './ModelNavRail';
import WorkspaceMobileMenuButton from './WorkspaceMobileMenuButton';
import { useWorkspaceMobileRail } from '../hooks/useWorkspaceMobileRail';
import { useWorkspacePanelResize } from '../hooks/useWorkspacePanelResize';
import { DEFAULT_OMNI_SYSTEM_PROMPT_TEMPLATE } from '../tools/omniTools';
import { remoteResultAsModelInfo } from '../remoteModelCapabilities';
import {WorkspaceActionButton, WorkspaceActionGroup, WorkspaceDetailPanel, WorkspaceList, WorkspaceListRow, WorkspaceMetadataChip, WorkspacePanelResizer } from './WorkspacePanels';
import Modal from './inspect/Modal';

import { ROUTER_RECIPE, routerDisplayName, type RouterPullRequest } from '../features/router/routerTypes';
import { isRouterModelInfo, preflightRouter, routerPreflightError } from '../features/router/routerRuntime';import { backendLabel } from '../modelPresentation';
import { useServerModelState } from '../features/models/modelState';
import { findRegisteredRemoteModel } from '../features/models/registeredRemoteModel';
import { useI18n } from '../i18n';
import {
  ModelDetailPanelPreloaded as ModelDetailPanel,
  RouterEditorPanelPreloaded as RouterEditorPanel,
  preloadModelManagerSecondarySurfaces,
} from '../interactionPreload';

export async function preloadModelManagerSecondary(): Promise<void> {
  await preloadModelManagerSecondarySurfaces();
}

/* ── Helpers ─────────────────────────────────────────────────── */

const EMPTY_MODELS: ModelInfo[] = [];
const EMPTY_LOADED_MODELS: LoadedModel[] = [];
const EXTRA_MODELS_DIR_SOURCE = 'extra_models_dir';

type GuiLoadToken = {
  modelName: string;
  id: string | null;
  cancelRequested: boolean;
  interruptSent: boolean;
};

type GuiLoadProgress = {
  modelName: string;
  completed: number;
  total: number;
  cancelling: boolean;
  activeStep: number | null;
  stepStartedAt: number | null;
  modelSizeGiB?: number;
};


type ExternalModelDeleteNotice = {
  displayName: string;
};

function modelName(m: ModelInfo | null | undefined): string {
  if (!m) return '';
  const raw = (m as any).model_name ?? m.name ?? m.id ?? '';
  return String(raw).trim();
}

function isExtraModelsDirModel(model: ModelInfo): boolean {
  return String(model.source || '').toLowerCase() === EXTRA_MODELS_DIR_SOURCE;
}

function canonicalCustomModelName(m: ModelInfo | null | undefined): string {
  const name = modelName(m);
  if (!name || !m || !modelIsCustom(m) || name.toLowerCase().startsWith('user.')) return name;
  return `user.${name}`;
}

function customModelNameKey(name: string): string {
  const normalized = name.trim().toLowerCase();
  return normalized.startsWith('user.') ? normalized.slice('user.'.length) : normalized;
}

function objectRecord(value: unknown): Record<string, unknown> {
  return value && typeof value === 'object' && !Array.isArray(value) ? value as Record<string, unknown> : {};
}

function modelLabels(m: ModelInfo | null | undefined): string[] {
  const labels = (m as any)?.labels;
  if (!Array.isArray(labels)) return [];
  return labels.map(label => String(label).trim()).filter(Boolean);
}

const recipeLabel = backendLabel;

function labelDisplay(label: string): string {
  const map: Record<string, string> = {
    'chat': 'Chat',
    'llm': 'Chat',
    'tool-calling': 'Tools',
    'tools': 'Tools',
    'vision': 'Vision',
    'image-input': 'Vision',
    'vlm': 'VLM',
    'omni': 'Omni',
    'multimodal': 'Multimodal',
    'multi-modal': 'Multimodal',
    'vision-language': 'Vision Language',
    'reasoning': 'Reasoning',
    'coding': 'Code',
    'code': 'Code',
    'hot': 'Hot',
    'popular': 'Popular',
    'mtp': 'MTP',
    'embedding': 'Embedding',
    'embeddings': 'Embeddings',
    'reranker': 'Reranking',
    'reranking': 'Reranking',
    'audio': 'Audio',
    'audio-generation': 'Audio generation',
    'music-generation': 'Music generation',
    'sound-generation': 'Sound generation',
    'asr': 'ASR',
    'stt': 'STT',
    'speech-to-text': 'Speech to Text',
    'transcription': 'Transcription',
    'realtime-transcription': 'Realtime',
    'chat-transcription': 'Chat ASR',
    'tts': 'TTS',
    'speech': 'Speech',
    'text-to-speech': 'Text to Speech',
    'image': 'Image',
    'image-generation': 'Image',
    '3d': '3D',
    '3d-generation': '3D',
    'image-to-3d': 'Image to 3D',
    'model3d': '3D',
    'diffusion': 'Image',
    'edit': 'Edit',
    'image-edit': 'Edit',
    'image-editing': 'Edit',
    'upscaling': 'Upscale',
    'custom': 'Custom',
  };
  const key = String(label || '').toLowerCase();
  return map[key] || label;
}

function formatDownloads(n: number): string {
  if (n >= 1_000_000) return `${(n / 1_000_000).toFixed(1)}M`;
  if (n >= 1_000) return `${(n / 1_000).toFixed(1)}K`;
  return String(n);
}



function safeFileName(value: string): string {
  return value.trim().replace(/[^a-zA-Z0-9._-]+/g, '-').replace(/-+/g, '-').replace(/^-|-$/g, '') || 'model';
}

function exportJsonFile(name: string, data: unknown): void {
  const blob = new Blob([JSON.stringify(data, null, 2)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const link = document.createElement('a');
  link.href = url;
  link.download = `${safeFileName(name)}.json`;
  document.body.appendChild(link);
  link.click();
  link.remove();
  window.setTimeout(() => URL.revokeObjectURL(url), 0);
}

function implicitCustomModelName(displayName: string, checkpoint: string, fallback = 'custom-model'): string {
  const fromDisplay = displayName.trim();
  if (fromDisplay) return fromDisplay;
  const checkpointName = checkpoint.trim().split(/[\\/]/).pop()?.split(':')[0]?.trim();
  return checkpointName || fallback;
}

const RECIPE_BADGES: Record<string, string> = {
  llamacpp: 'llama.cpp',
  strata: 'Strata',
  vllm: 'vLLM',
  sglang: 'SGLang',
  moonshine: 'Moonshine',
  acestep: 'ACE-Step',
  thinksound: 'ThinkSound',
  openmoss: 'OpenMOSS',
  trellis: 'TRELLIS.2',
  'ryzenai-llm': 'RyzenAI',
  'collection.omni': 'Omni Collection',
  'collection.router': 'Router',
};

type CustomRecipeOption = { value: string; recipe: string; backend?: string; label: string; hint: string };
type CustomCheckpointExample = { key: string; label: string; checkpoint: string; note: string };

type CustomRecipeSuggestion = { checkpoint: string; note: string; extraCheckpoints?: CustomCheckpointExample[] };

const CUSTOM_LLM_RECIPE_ORDER = ['llamacpp', 'strata', 'flm', 'ryzenai-llm', 'vllm', 'sglang'];

const CUSTOM_RECIPE_SUGGESTIONS: Record<string, CustomRecipeSuggestion> = {
  strata: {
    checkpoint: 'unsloth/Qwen3.6-35B-A3B-MTP-GGUF:Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf',
    note: 'Text-only Qwen3.6-35B-A3B GGUF: UD-Q4_K_XL, UD-Q6_K_XL or Q8_0. Shares weights with llama.cpp.',
  },
  llamacpp: {
    checkpoint: 'unsloth/Qwen3-8B-GGUF:Q4_K_M',
    note: 'GGUF repo plus quantization suffix; Lemonade can download the selected quantization.',
    extraCheckpoints: [
      {
        key: 'mmproj',
        label: 'Vision projector (mmproj)',
        checkpoint: 'ggml-org/gemma-3-4b-it-GGUF:mmproj-model-f16.gguf',
        note: 'Optional for llama.cpp vision models; leave empty for text-only GGUFs.',
      },
    ],
  },
  vllm: {
    checkpoint: 'Qwen/Qwen3-4B',
    note: 'Upstream Hugging Face transformer checkpoint; vLLM loads the repo directly.',
  },
  sglang: {
    checkpoint: 'Qwen/Qwen3-0.6B',
    note: 'Hugging Face text checkpoint; Lemonade downloads it and SGLang loads the local copy.',
  },
  flm: {
    checkpoint: 'qwen3-0.6b-FLM',
    note: 'FastFlowLM model id or local FastFlowLM artifact path for supported AMD NPU models.',
  },
  'ryzenai-llm': {
    checkpoint: 'amd/Llama-3.2-1B-Instruct_rai_1.9.0_npu',
    note: 'RyzenAI-compatible ONNX/HF checkpoint or local path.',
  },
  thenoise: {
    checkpoint: 'circlestone-labs/Anima:split_files/diffusion_models/anima-turbo-v1.1.safetensors',
    note: 'DiT, VAE and text encoder must all be provided as separate checkpoints.',
  },
  'sd-cpp': {
    checkpoint: 'unsloth/FLUX.2-klein-9B-GGUF:flux-2-klein-9b-Q8_0.gguf',
    note: 'Primary diffusion checkpoint. Extra fields below cover multi-file image models.',
    extraCheckpoints: [
      {
        key: 'text_encoder',
        label: 'Text encoder checkpoint',
        checkpoint: 'unsloth/Qwen3-8B-GGUF:Qwen3-8B-Q8_0.gguf',
        note: 'Optional text encoder checkpoint for Flux/Qwen-style image pipelines.',
      },
      {
        key: 'vae',
        label: 'VAE checkpoint',
        checkpoint: 'Comfy-Org/vae-text-encorder-for-flux-klein-9b:split_files/vae/flux2-vae.safetensors',
        note: 'Optional VAE checkpoint for image models that split the VAE from the main model.',
      },
    ],
  },
  whispercpp: {
    checkpoint: 'ggerganov/whisper.cpp:ggml-base.bin',
    note: 'Whisper.cpp checkpoint repo plus .bin model file.',
  },
  moonshine: {
    checkpoint: 'UsefulSensors/moonshine-streaming:onnx/tiny',
    note: 'Moonshine streaming checkpoint repo plus ONNX variant path.',
  },
  kokoro: {
    checkpoint: 'mikkoph/kokoro-onnx',
    note: 'Kokoro ONNX model repository or local model path.',
  },
  acestep: {
    checkpoint: 'Serveurperso/ACE-Step-1.5-GGUF:acestep-v15-xl-sft-Q8_0.gguf',
    note: 'ACE-Step checkpoint for music generation.',
  },
  thinksound: {
    checkpoint: 'ilintar/thinksound-gguf',
    note: 'ThinkSound checkpoint for prompt-driven sound effects.',
  },
  openmoss: {
    checkpoint: 'ilintar/moss-tts-gguf:moss-tts-1.5-q8_0.gguf',
    note: 'OpenMOSS checkpoint for speech synthesis or voice design.',
  },
  trellis: {
    checkpoint: 'ilintar/trellis2-gguf',
    note: 'TRELLIS.2 checkpoint for image-to-3D reconstruction.',
  },
};

const InlineCheckpointExample: React.FC<{ checkpoint: string; note?: string }> = ({ checkpoint, note }) => {
  const { t } = useI18n();
  return (
    <span className="custom-model-form__inline-example" title={note ? t(note) : checkpoint}>
      {t('Example:')} <code>{checkpoint}</code>
    </span>
  );
};

function optionValue(recipe: string, backend?: string): string {
  return backend ? `${recipe}:${backend}` : recipe;
}

function optionRecipe(value: string): string {
  return String(value || '').split(':')[0] || value;
}

function customRecipeOption(recipe: string, label: string, hint: string, backend?: string): CustomRecipeOption {
  return { value: optionValue(recipe, backend), recipe, backend, label, hint };
}

const CHAT_RECIPE_OPTIONS: CustomRecipeOption[] = [
  customRecipeOption('llamacpp', 'llama.cpp', 'Local GGUF / llama.cpp backend'),
  customRecipeOption('flm', 'FastFlowLM', 'FastFlowLM backend for supported AMD NPU models'),
  customRecipeOption('ryzenai-llm', 'RyzenAI', 'RyzenAI LLM backend for compatible ONNX/quantized models'),
  customRecipeOption('vllm', 'vLLM', 'vLLM backend for compatible HF transformer checkpoints'),
];

const CUSTOM_RECIPE_OPTIONS: Record<CustomModelCapability, CustomRecipeOption[]> = {
  chat: [...CHAT_RECIPE_OPTIONS, customRecipeOption('strata', 'Strata', 'Text-only Qwen3.6 GGUF backend')],
  omni: CHAT_RECIPE_OPTIONS,
  classification: [customRecipeOption('onnxruntime', 'ONNX Runtime', 'Text classification through /classify')],
  video: [customRecipeOption('sd-cpp', 'Stable Diffusion', 'Text-to-video generation through /videos')],
  image: [
    customRecipeOption('sd-cpp', 'Stable Diffusion', 'Stable Diffusion C++ backend'),
    customRecipeOption('thenoise', 'TheNoise', 'PyTorch image generation backend'),
  ],
  audio: [
    customRecipeOption('whispercpp', 'Whisper', 'Whisper C++ transcription backend'),
    customRecipeOption('moonshine', 'Moonshine', 'CPU streaming speech-to-text backend'),
  ],
  'audio-generation': [
    customRecipeOption('acestep', 'ACE-Step', 'Music generation backend'),
    customRecipeOption('thinksound', 'ThinkSound', 'Sound-effect generation backend'),
  ],
  tts: [
    customRecipeOption('openmoss', 'OpenMOSS TTS', 'OpenMOSS speech and voice-design backend'),
    customRecipeOption('kokoro', 'Kokoro TTS', 'Kokoro text-to-speech backend'),
  ],
  model3d: [customRecipeOption('trellis', 'TRELLIS.2', 'Image-to-3D reconstruction backend')],
  embedding: [customRecipeOption('llamacpp', 'llama.cpp', 'Embedding through llama.cpp-compatible model')],
  reranking: [customRecipeOption('llamacpp', 'llama.cpp', 'Reranking through llama.cpp-compatible model')],
};

function recipeOptionsForCustomDraft(capability: CustomModelCapability, omniSource: 'single' | 'collection'): CustomRecipeOption[] {
  if (capability === 'omni' && omniSource === 'collection') {
    return [customRecipeOption('collection.omni', 'Omni Collection', 'Virtual wrapper around selected component models')];
  }
  return CUSTOM_RECIPE_OPTIONS[capability] || CHAT_RECIPE_OPTIONS;
}

function dedupeRecipeOptions(options: CustomRecipeOption[]): CustomRecipeOption[] {
  const seen = new Set<string>();
  const out: CustomRecipeOption[] = [];
  for (const option of options) {
    const key = option.value.toLowerCase();
    if (seen.has(key)) continue;
    seen.add(key);
    out.push(option);
  }
  return out;
}

const CUSTOM_RECIPE_CAPABILITIES: Record<string, CustomModelCapability[]> = {
  strata: ['chat'],
  llamacpp: ['chat', 'omni', 'embedding', 'reranking'],
  vllm: ['chat', 'omni'],
  sglang: ['chat'],
  flm: ['chat', 'omni'],
  'ryzenai-llm': ['chat', 'omni'],
  'sd-cpp': ['image'],
  thenoise: ['image'],
  whispercpp: ['audio'],
  moonshine: ['audio'],
  kokoro: ['tts'],
  openmoss: ['tts'],
  acestep: ['audio-generation'],
  thinksound: ['audio-generation'],
  trellis: ['model3d'],
};

function recipeCapabilities(recipe: string, backendNames: string[], supportedModes?: unknown): CustomModelCapability[] {
  if (Array.isArray(supportedModes)) {
    const byMode: Record<string, CustomModelCapability[]> = {
      chat: ['chat', 'omni'],
      embeddings: ['embedding'],
      reranking: ['reranking'],
      classification: ['classification'],
      transcription: ['audio'],
      image: ['image'],
      tts: ['tts'],
      'audio-generation': ['audio-generation'],
      '3d': ['model3d'],
    };
    const capabilities = [...new Set(supportedModes.flatMap(mode => byMode[String(mode).toLowerCase()] || []))];
    // SGLang starts with --disable-multimodal, so its chat mode takes no images.
    return recipe === 'sglang' ? capabilities.filter(c => c !== 'omni') : capabilities;
  }
  const explicit = CUSTOM_RECIPE_CAPABILITIES[recipe];
  if (explicit) return explicit;
  const key = recipe.toLowerCase();
  if (key.includes('trellis') || key.includes('3d')) return ['model3d'];
  if (key.includes('acestep') || key.includes('ace-step') || key.includes('thinksound') || key.includes('sound-generation') || key.includes('music-generation')) return ['audio-generation'];
  if (key.includes('sd') || key.includes('diffusion') || key.includes('image')) return ['image'];
  if (key.includes('whisper') || key.includes('moonshine') || key.includes('transcrib') || key.includes('speech-to-text')) return ['audio'];
  if (key.includes('kokoro') || key.includes('openmoss') || key.includes('tts') || key.includes('text-to-speech')) return ['tts'];
  if (key.includes('embed')) return ['embedding'];
  if (key.includes('rerank')) return ['reranking'];
  const backendText = backendNames.join(' ').toLowerCase();
  if (backendText.includes('trellis') || backendText.includes('3d')) return ['model3d'];
  if (backendText.includes('acestep') || backendText.includes('thinksound')) return ['audio-generation'];
  if (backendText.includes('sd') || backendText.includes('diffusion')) return ['image'];
  if (backendText.includes('whisper') || backendText.includes('moonshine')) return ['audio'];
  if (backendText.includes('kokoro') || backendText.includes('openmoss') || backendText.includes('tts')) return ['tts'];
  return ['chat', 'omni'];
}

function backendState(value: unknown): string {
  return String((value as any)?.state || '').trim().toLowerCase();
}

function backendIsExplicitlyUnsupported(info: unknown): boolean {
  return backendState(info) === 'unsupported';
}

function systemRecipeEntries(info: Record<string, unknown> | null): Array<[string, Record<string, any>]> | null {
  if (!info || typeof info !== 'object') return null;
  const recipes = (info as any).recipes;
  if (!recipes || typeof recipes !== 'object' || Array.isArray(recipes)) return null;
  return Object.entries(recipes as Record<string, any>)
    .filter(([, raw]) => raw && typeof raw === 'object') as Array<[string, Record<string, any>]>;
}

function rawBackendMap(raw: Record<string, any>): Record<string, unknown> {
  return raw.backends && typeof raw.backends === 'object' && !Array.isArray(raw.backends)
    ? raw.backends as Record<string, unknown>
    : {};
}

function visibleBackendEntries(raw: Record<string, any>): Array<[string, unknown]> {
  // This is intentionally the same core rule used by the Backends matrix:
  // start from /system-info.recipes[*].backends and remove only explicit
  // unsupported entries for this custom-model selector.
  return Object.entries(rawBackendMap(raw)).filter(([, info]) => !backendIsExplicitlyUnsupported(info));
}

function optionSortRank(option: CustomRecipeOption): number {
  const recipeRank = CUSTOM_LLM_RECIPE_ORDER.indexOf(option.recipe);
  return recipeRank === -1 ? 1000 : recipeRank * 100;
}

function summarizeRecipeAvailability(backends: Array<[string, unknown]>): string {
  const stateLabels = Array.from(new Set(
    backends
      .map(([, info]) => backendState(info))
      .filter(Boolean)
      .map(state => state.replace(/_/g, ' '))
  ));
  if (stateLabels.length === 0) return 'Available on this Lemonade server.';
  if (stateLabels.length === 1) return `Available on this Lemonade server (${stateLabels[0]}).`;
  return `Available on this Lemonade server (${stateLabels.join(', ')}).`;
}

function recipeOptionsFromSystemInfo(info: Record<string, unknown> | null): Partial<Record<CustomModelCapability, CustomRecipeOption[]>> {
  const entries = systemRecipeEntries(info);
  if (!entries) return {};
  const result: Partial<Record<CustomModelCapability, CustomRecipeOption[]>> = {};

  for (const [recipe, raw] of entries) {
    const visibleBackends = visibleBackendEntries(raw);
    const backends = visibleBackends.length
      ? visibleBackends
      : Object.keys(rawBackendMap(raw)).length === 0
        ? [['default', {}] as [string, unknown]]
        : [];
    if (!backends.length) continue;

    const backendNames = backends.map(([name]) => name);
    const capabilities = recipeCapabilities(recipe, backendNames, raw.supported_modes);
    const option = customRecipeOption(
      recipe,
      recipeLabel(recipe),
      summarizeRecipeAvailability(backends),
    );

    for (const capability of capabilities) {
      result[capability] = dedupeRecipeOptions([...(result[capability] || []), option]);
    }
  }

  for (const [capability, options] of Object.entries(result) as Array<[CustomModelCapability, CustomRecipeOption[]]>) {
    result[capability] = [...options].sort((a, b) => optionSortRank(a) - optionSortRank(b) || a.label.localeCompare(b.label));
  }

  return result;
}

// Favorites are a DISTINCT client-local concept from Pinned (fl0rianr #2424).
// Pinned models float to the top of the middle list; favorites is a separate
// filter/count surfaced by the left-rail "Favorites" (star) entry. Stored under
// a separate `favorite_models` key so the two never alias.
function favoriteModelsKey(): string {
  return storageKey('favorite_models');
}

function loadFavoriteModels(): string[] {
  try {
    const raw = localStorage.getItem(favoriteModelsKey());
    const parsed = raw ? JSON.parse(raw) : [];
    return Array.isArray(parsed) ? parsed.map(v => String(v).trim()).filter(Boolean) : [];
  } catch { return []; }
}

function saveFavoriteModels(names: string[]): void {
  try {
    localStorage.setItem(favoriteModelsKey(), JSON.stringify(Array.from(new Set(names.filter(Boolean)))));
  } catch {}
}

/* ── Filter / search types ─────────────────────────────────── */

type ProviderEnabledState = Record<ModelRegistryProvider, boolean>;

const REMOTE_SEARCH_CACHE = new Map<string, HFModelResult[]>();
const REMOTE_VARIANT_CACHE = new Map<string, PullVariantsResult | null>();
const MODELSCOPE_RESULT_LIMIT = 10;
const REMOTE_VARIANT_CONCURRENCY = 4;
const FOCUS_SYSTEM_INFO_MAX_AGE_MS = 10_000;

const providerKey = (provider: ModelRegistryProvider, modelId: string): string => `${provider}:${modelId}`;
const providerSearchCacheKey = (provider: ModelRegistryProvider, query: string): string => `${provider}:${query.trim().toLowerCase()}`;

const PROVIDER_META: Record<ModelRegistryProvider, { label: string; compactLabel: string; url: (id: string) => string }> = {
  huggingface: {
    label: 'Hugging Face',
    compactLabel: 'Online Catalog: Hugging Face',
    url: id => `https://huggingface.co/${id}`,
  },
  modelscope: {
    label: 'ModelScope',
    compactLabel: 'Online Catalog: ModelScope',
    url: id => `https://modelscope.cn/models/${id}`,
  },
};

function remoteVariantCheckpoint(modelId: string, variantName: string, recipe: string, variants?: PullVariantsResult): string {
  if (recipe === 'strata') {
    const file = variants?.variants.find(variant => variant.name === variantName)?.primary_file || variantName;
    return `${modelId}:${file}`;
  }
  return String(recipe || '').toLowerCase() === 'llamacpp'
    ? `${modelId}:${variantName}`
    : modelId;
}

function remoteDefaultModelName(
  provider: ModelRegistryProvider,
  modelId: string,
  variants?: PullVariantsResult,
  variantName = '',
  recipe = variants?.recipe || '',
): string {
  const suggested = variants?.suggested_name || modelId.split('/').pop() || modelId;
  const providerScoped = provider === 'modelscope' ? `${suggested}-modelscope` : suggested;
  if (recipe === 'strata') return `${providerScoped}-${variantName}-Strata`;
  if (String(recipe || '').toLowerCase() !== 'llamacpp' || !variantName) return providerScoped;
  return `${providerScoped}-${variantName}`;
}

async function loadRemoteVariants(
  provider: ModelRegistryProvider,
  modelId: string,
  signal?: AbortSignal,
): Promise<PullVariantsResult | null> {
  const key = providerKey(provider, modelId);
  if (REMOTE_VARIANT_CACHE.has(key)) return REMOTE_VARIANT_CACHE.get(key) ?? null;
  try {
    const result = await api.pullVariants(modelId, provider, signal);
    REMOTE_VARIANT_CACHE.set(key, result);
    return result;
  } catch (error) {
    throw error;
  }
}
type CustomFormMode = 'model' | 'omni-collection';
type OmniComponentRole = 'llm' | 'vision' | 'image' | 'edit' | 'transcription' | 'speech';
type OmniCustomToolTemplate = 'generic' | 'coder' | 'reviewer' | 'vision' | 'image';
type OmniCustomToolDraft = {
  id: string;
  name: string;
  description: string;
  targetModel: string;
  targetType: CustomOmniToolTargetType;
  systemPrompt: string;
  promptTemplate: string;
  parametersJson: string;
  maxTokens: string;
};
type CustomModelDraftState = {
  variantSource?: VariantSource;
  name: string;
  displayName: string;
  checkpoint: string;
  companionCheckpoints: Record<string, string>;
  recipe: string;
  capability: CustomModelCapability;
  maxContextWindow: string;
  labels: string;
  omniSource: 'single' | 'collection';
  llmComponent: string;
  visionComponent: string;
  imageComponent: string;
  editComponent: string;
  transcriptionComponent: string;
  speechComponent: string;
  omniSystemPrompt: string;
  omniCustomTools: OmniCustomToolDraft[];
};


const DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS = {
  type: 'object',
  properties: {
    task: { type: 'string', description: 'The focused task to delegate to the target model.' },
    context: { type: 'string', description: 'Optional context, constraints, code, or review material for the target model.' },
  },
  required: ['task'],
  additionalProperties: false,
};

const DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON = JSON.stringify(DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS, null, 2);

const DEFAULT_CUSTOM_VISION_TOOL_PARAMETERS_JSON = JSON.stringify({
  type: 'object',
  properties: {
    question: { type: 'string', description: 'What the vision model should determine from the latest image.' },
    context: { type: 'string', description: 'Optional context or constraints for the analysis.' },
  },
  required: ['question'],
  additionalProperties: false,
}, null, 2);

const DEFAULT_CUSTOM_IMAGE_TOOL_PARAMETERS_JSON = JSON.stringify({
  type: 'object',
  properties: {
    prompt: { type: 'string', description: 'A detailed description of the image to generate.' },
    size: { type: 'string', description: 'Optional WIDTHxHEIGHT canvas size.' },
    steps: { type: 'integer', minimum: 1, maximum: 100 },
    cfg_scale: { type: 'number', minimum: 0 },
    seed: { type: 'integer' },
  },
  required: ['prompt'],
  additionalProperties: false,
}, null, 2);

function targetTypeForOmniToolTemplate(template: OmniCustomToolTemplate): CustomOmniToolTargetType {
  if (template === 'vision' || template === 'image') return template;
  return 'chat';
}

function defaultOmniToolParametersJson(targetType: CustomOmniToolTargetType): string {
  switch (targetType) {
    case 'vision': return DEFAULT_CUSTOM_VISION_TOOL_PARAMETERS_JSON;
    case 'image': return DEFAULT_CUSTOM_IMAGE_TOOL_PARAMETERS_JSON;
    default: return DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON;
  }
}

function sanitizeOmniToolName(value: string): string {
  return value
    .trim()
    .replace(/\s+/g, '_')
    .replace(/[^a-zA-Z0-9_-]/g, '_')
    .replace(/_+/g, '_')
    .replace(/^([^a-zA-Z_])/, '_$1')
    .slice(0, 64);
}

function nextOmniToolName(existing: OmniCustomToolDraft[], base: string): string {
  const used = new Set(existing.map(tool => tool.name.trim().toLowerCase()).filter(Boolean));
  let candidate = sanitizeOmniToolName(base) || 'ask_model';
  if (!used.has(candidate.toLowerCase())) return candidate;
  let i = 2;
  while (used.has(`${candidate}_${i}`.toLowerCase())) i += 1;
  return `${candidate}_${i}`;
}

function createOmniCustomToolDraft(existing: OmniCustomToolDraft[] = [], template: OmniCustomToolTemplate = 'generic', targetModel = ''): OmniCustomToolDraft {
  const id = `custom-tool-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 7)}`;
  const targetType = targetTypeForOmniToolTemplate(template);
  if (template === 'coder') {
    const name = nextOmniToolName(existing, 'ask_coder');
    return {
      id,
      name,
      description: 'Delegate a focused implementation task to a coding model.',
      targetModel,
      targetType,
      systemPrompt: 'You are a focused coding assistant. Implement small, well-scoped tasks. Prefer concrete code and mention important assumptions or edge cases briefly.',
      promptTemplate: 'Task:\n{task}\n\nContext:\n{context}\n\nReturn the implementation guidance or code the planner should use.',
      parametersJson: DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON,
      maxTokens: '',
    };
  }
  if (template === 'reviewer') {
    const name = nextOmniToolName(existing, 'ask_reviewer');
    return {
      id,
      name,
      description: 'Ask a reviewer model to check code, plans, or patches for bugs and regressions.',
      targetModel,
      targetType,
      systemPrompt: 'You are a strict but practical code reviewer. Look for correctness bugs, regressions, missing tests, and risky assumptions. Be concise and actionable.',
      promptTemplate: 'Review task:\n{task}\n\nMaterial to review:\n{context}\n\nReturn findings grouped by severity, plus a short verdict.',
      parametersJson: DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON,
      maxTokens: '',
    };
  }
  if (template === 'vision') {
    return {
      id,
      name: nextOmniToolName(existing, 'inspect_image'),
      description: 'Ask a selected vision model to inspect the latest attached or generated image.',
      targetModel,
      targetType,
      systemPrompt: 'You are a precise vision specialist. Analyze only what is visible and clearly separate observations from uncertainty.',
      promptTemplate: 'Question:\n{question}\n\nAdditional context:\n{context}',
      parametersJson: DEFAULT_CUSTOM_VISION_TOOL_PARAMETERS_JSON,
      maxTokens: '',
    };
  }
  if (template === 'image') {
    return {
      id,
      name: nextOmniToolName(existing, 'render_image'),
      description: 'Generate an image with a specifically selected image model.',
      targetModel,
      targetType,
      systemPrompt: '',
      promptTemplate: '',
      parametersJson: DEFAULT_CUSTOM_IMAGE_TOOL_PARAMETERS_JSON,
      maxTokens: '',
    };
  }
  const name = nextOmniToolName(existing, 'ask_model');
  return {
    id,
    name,
    description: 'Delegate a focused task to another local chat model and return its result to the planner.',
    targetModel,
    targetType,
    systemPrompt: 'You are a focused internal assistant tool. Complete the delegated task and return concise, actionable results.',
    promptTemplate: 'Task:\n{task}\n\nContext:\n{context}\n\nReturn a concise result for the planner model.',
    parametersJson: DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON,
    maxTokens: '',
  };
}

function createEmptyCustomDraft(mode: CustomFormMode = 'model'): CustomModelDraftState {
  const isOmniCollection = mode === 'omni-collection';
  return {
    name: '',
    displayName: '',
    checkpoint: '',
    companionCheckpoints: {},
    recipe: isOmniCollection ? 'collection.omni' : 'llamacpp',
    capability: isOmniCollection ? 'omni' : 'chat',
    maxContextWindow: '',
    labels: '',
    omniSource: isOmniCollection ? 'collection' : 'single',
    llmComponent: '',
    visionComponent: '',
    imageComponent: '',
    editComponent: '',
    transcriptionComponent: '',
    speechComponent: '',
    omniSystemPrompt: DEFAULT_OMNI_SYSTEM_PROMPT_TEMPLATE,
    omniCustomTools: [],
  };
}

function customDraftFromModel(model: ModelInfo): CustomModelDraftState {
  const checkpoints = objectRecord((model as any).checkpoints);
  const roles = objectRecord((model as any).component_roles);
  const rawTools = Array.isArray((model as any).custom_tools) ? (model as any).custom_tools as CustomOmniToolDefinition[] : [];
  const components = getCollectionComponents(model);
  const collection = isCollectionModel(model);
  const capability = (collection ? 'omni' : String((model as any).type || 'chat')) as CustomModelCapability;
  const structuralLabels = generatedLabelsFor(capability);
  return {
    name: modelName(model),
    displayName: String(model.display_name || modelName(model)),
    checkpoint: String((model as any).checkpoint || checkpoints.main || ''),
    companionCheckpoints: modelCompanionCheckpoints(model),
    recipe: String((model as any).recipe || (collection ? 'collection.omni' : 'llamacpp')),
    capability,
    maxContextWindow: String((model as any).max_context_window || ''),
    labels: modelLabels(model).filter(label => !structuralLabels.has(label.toLowerCase())).join(', '),
    omniSource: collection ? 'collection' : 'single',
    llmComponent: String(roles.llm || components[0] || ''),
    visionComponent: String(roles.vision || ''),
    imageComponent: String(roles.image || ''),
    editComponent: String(roles.edit || ''),
    transcriptionComponent: String(roles.transcription || ''),
    speechComponent: String(roles.speech || ''),
    omniSystemPrompt: String((model as any).system_prompt || DEFAULT_OMNI_SYSTEM_PROMPT_TEMPLATE),
    omniCustomTools: rawTools.map((tool, index) => ({
      id: String(tool.id || `custom-tool-${index + 1}`),
      name: String(tool.name || ''),
      description: String(tool.description || ''),
      targetModel: String(tool.target_model || ''),
      targetType: (['vision', 'image'].includes(String(tool.target_type || '')) ? String(tool.target_type) : 'chat') as CustomOmniToolTargetType,
      systemPrompt: String(tool.system_prompt || ''),
      promptTemplate: String(tool.prompt_template || ''),
      parametersJson: JSON.stringify(tool.parameters || DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS, null, 2),
      maxTokens: tool.max_tokens ? String(tool.max_tokens) : '',
    })),
  };
}

type OmniComponentOptionSource = 'custom' | 'downloaded' | 'registered';

interface OmniComponentOption {
  id: string;
  label: string;
  detail: string;
  source: OmniComponentOptionSource;
  downloaded: boolean;
  custom: boolean;
  recipe: string;
  labels: string[];
}

const OMNI_COMPONENT_ROLE_CONFIG: Record<OmniComponentRole, { label: string; placeholder: string; help: string; required?: boolean }> = {
  llm: {
    label: 'Planner LLM',
    placeholder: 'Search downloaded, registry, or custom LLMs…',
    help: 'Required planner model for chat and tool calls.',
    required: true,
  },
  vision: {
    label: 'Vision',
    placeholder: 'Search vision/VLM components…',
    help: 'Optional model used for image analysis.',
  },
  image: {
    label: 'Image generation',
    placeholder: 'Search image generation components…',
    help: 'Optional model used to generate images.',
  },
  edit: {
    label: 'Image editing',
    placeholder: 'Search image edit components…',
    help: 'Optional model used to edit existing images.',
  },
  transcription: {
    label: 'Transcription',
    placeholder: 'Search Whisper/Moonshine/audio components…',
    help: 'Optional speech-to-text model.',
  },
  speech: {
    label: 'Text to speech',
    placeholder: 'Search TTS/speech components…',
    help: 'Optional text-to-speech model.',
  },
};

function lowerLabels(m: ModelInfo): string[] {
  return (m.labels || []).map(label => label.toLowerCase().trim()).filter(Boolean);
}

function hasAnyLabel(m: ModelInfo, labels: string[]): boolean {
  const wanted = new Set(labels.map(label => label.toLowerCase()));
  return lowerLabels(m).some(label => wanted.has(label));
}

function isOmniComponentEligible(m: ModelInfo, role: OmniComponentRole): boolean {
  if (isCollectionModel(m)) return false;
  const cap = capabilityFromModelInfo(m);

  switch (role) {
    case 'llm':
      return cap === 'chat';
    case 'vision':
      return modelSupportsChatImageInput(m, null);
    case 'image':
      return cap === 'image' || hasAnyLabel(m, ['image', 'image-generation', 'diffusion']);
    case 'edit':
      return hasAnyLabel(m, ['edit', 'image-edit', 'image-editing', 'upscaling']);
    case 'transcription':
      return cap === 'audio' || hasAnyLabel(m, ['audio', 'transcription', 'realtime-transcription', 'asr', 'stt', 'speech-to-text']);
    case 'speech':
      return cap === 'tts' || hasAnyLabel(m, ['tts', 'speech', 'text-to-speech']);
    default:
      return false;
  }
}

function omniComponentOptionFromModel(m: ModelInfo): OmniComponentOption {
  const id = modelName(m);
  const downloaded = Boolean((m as any).downloaded);
  const custom = Boolean((m as any).custom);
  const recipe = String((m as any).recipe || '');
  const labels = lowerLabels(m);
  const source: OmniComponentOptionSource = custom ? 'custom' : downloaded ? 'downloaded' : 'registered';
  const detailParts = [
    custom ? 'custom' : downloaded ? 'downloaded' : 'registered · will download when pulled',
    recipeLabel(recipe),
    labels.slice(0, 3).map(labelDisplay).join(', '),
  ].filter(Boolean);
  return {
    id,
    label: String(m.display_name || id),
    detail: detailParts.join(' · '),
    source,
    downloaded,
    custom,
    recipe,
    labels,
  };
}

function compareOmniComponentOptions(a: OmniComponentOption, b: OmniComponentOption): number {
  const sourceRank: Record<OmniComponentOptionSource, number> = { custom: 0, downloaded: 1, registered: 2 };
  const diff = sourceRank[a.source] - sourceRank[b.source];
  if (diff !== 0) return diff;
  return a.label.localeCompare(b.label);
}

function configuredOmniToolTargetIds(draft: CustomModelDraftState, targetType: CustomOmniToolTargetType): string[] {
  const candidates = targetType === 'chat'
    ? [draft.llmComponent, draft.visionComponent]
    : targetType === 'vision'
      ? [draft.visionComponent]
      : [draft.imageComponent];
  const seen = new Set<string>();
  return candidates
    .map(value => value.trim())
    .filter(value => {
      const key = value.toLowerCase();
      if (!key || seen.has(key)) return false;
      seen.add(key);
      return true;
    });
}

interface OmniComponentPickerProps {
  role: OmniComponentRole;
  value: string;
  options: OmniComponentOption[];
  onChange: (value: string) => void;
  onHuggingFaceSearch?: (query: string) => void;
}

const OmniComponentPicker: React.FC<OmniComponentPickerProps> = ({ role, value, options, onChange, onHuggingFaceSearch }) => {
  const { t } = useI18n();
  const config = OMNI_COMPONENT_ROLE_CONFIG[role];
  const [open, setOpen] = useState(false);
  const [query, setQuery] = useState('');
  const [activeIndex, setActiveIndex] = useState(-1);
  const inputId = `omni-picker-input-${role}`;
  const listboxId = `omni-picker-listbox-${role}`;
  const optionId = (index: number) => `omni-picker-option-${role}-${index}`;
  const selected = options.find(option => option.id === value);
  const queryText = query.trim().toLowerCase();
  const visibleOptions = useMemo(() => {
    const filtered = queryText
      ? options.filter(option => {
        const haystack = `${option.label} ${option.id} ${option.detail} ${option.recipe} ${option.labels.join(' ')}`.toLowerCase();
        return haystack.includes(queryText);
      })
      : options;
    return filtered.slice(0, 40);
  }, [options, queryText]);

  // Keep keyboard focus stable while the progressive model catalog updates.
  // Resetting to -1 here races ArrowDown: an async model snapshot can arrive
  // immediately after the key press and erase aria-activedescendant. Query
  // edits/close paths already reset explicitly; catalog updates only need to
  // clamp an existing index to the new list bounds.
  useEffect(() => {
    setActiveIndex(previous => {
      if (previous < 0) return -1;
      if (visibleOptions.length === 0) return -1;
      return Math.min(previous, visibleOptions.length - 1);
    });
  }, [visibleOptions.length]);

  const groups: Array<{ source: OmniComponentOptionSource; label: string; options: OmniComponentOption[] }> = [
    { source: 'custom' as OmniComponentOptionSource, label: 'Custom models', options: visibleOptions.filter(option => option.source === 'custom') },
    { source: 'downloaded' as OmniComponentOptionSource, label: 'Downloaded locally', options: visibleOptions.filter(option => option.source === 'downloaded') },
    { source: 'registered' as OmniComponentOptionSource, label: 'Registered registry models', options: visibleOptions.filter(option => option.source === 'registered') },
  ].filter(group => group.options.length > 0);

  const handleKeyDown = (e: React.KeyboardEvent<HTMLInputElement>) => {
    const count = visibleOptions.length;

    if (e.key === 'ArrowDown') {
      e.preventDefault();
      if (!open) {
        setOpen(true);
        setActiveIndex(0);
        return;
      }
      setActiveIndex(prev => count > 0 ? (prev + 1) % count : 0);
    } else if (e.key === 'ArrowUp') {
      e.preventDefault();
      if (!open) {
        setOpen(true);
        setActiveIndex(count > 0 ? count - 1 : -1);
        return;
      }
      setActiveIndex(prev => count > 0 ? (prev <= 0 ? count - 1 : prev - 1) : -1);
    } else if (e.key === 'Enter') {
      e.preventDefault();
      if (open && activeIndex >= 0 && visibleOptions[activeIndex]) {
        onChange(visibleOptions[activeIndex].id);
        setQuery('');
        setOpen(false);
        setActiveIndex(-1);
      }
    } else if (e.key === 'Escape') {
      e.preventDefault();
      setOpen(false);
      setActiveIndex(-1);
    }
  };

  return (
    <div className="omni-component-picker">
      <label className="omni-component-picker__label" htmlFor={inputId} title={config.help}>{config.label}{config.required ? ' *' : ''}</label>
      <div className="omni-component-picker__control">
        <input
          id={inputId}
          role="combobox"
          aria-expanded={open}
          aria-controls={listboxId}
          aria-activedescendant={open && activeIndex >= 0 && visibleOptions[activeIndex] ? optionId(activeIndex) : undefined}
          aria-autocomplete="list"
          value={open ? query : (selected ? selected.label : '')}
          onFocus={() => { setOpen(true); setQuery(''); }}
          onChange={e => { setQuery(e.target.value); setOpen(true); setActiveIndex(-1); }}
          onBlur={() => window.setTimeout(() => { setOpen(false); setActiveIndex(-1); }, 120)}
          onKeyDown={handleKeyDown}
          placeholder={t(config.placeholder)}
          autoComplete="off"
        />
        {value && !config.required && (
          <button
            type="button"
            className="omni-component-picker__clear"
            onMouseDown={e => e.preventDefault()}
            onClick={() => onChange('')}
            title={`Clear ${config.label}`}
            aria-label={`Clear ${config.label}`}
          >×</button>
        )}
        <span className="omni-component-picker__chevron" aria-hidden="true">⌄</span>
        {open && (
          <div className="omni-component-picker__menu">
            <div role="listbox" id={listboxId} aria-label={`${config.label} options`}>
              {groups.length > 0 ? groups.map(group => (
                <div className="omni-component-picker__group" key={group.source} role="group" aria-label={group.label}>
                  <div className="omni-component-picker__group-label" aria-hidden="true">{group.label}</div>
                  {group.options.map(option => {
                    const flatIdx = visibleOptions.indexOf(option);
                    return (
                      <div
                        key={option.id}
                        id={optionId(flatIdx)}
                        className={`omni-component-picker__option${option.id === value ? ' omni-component-picker__option--selected' : ''}${flatIdx === activeIndex ? ' omni-component-picker__option--focused' : ''}`}
                        onMouseDown={e => e.preventDefault()}
                        onClick={() => { onChange(option.id); setQuery(''); setOpen(false); setActiveIndex(-1); }}
                        role="option"
                        aria-selected={option.id === value}
                      >
                        <span className="omni-component-picker__option-name">{option.label}</span>
                        <span className="omni-component-picker__option-id">{option.id}</span>
                        <span className="omni-component-picker__option-detail">{option.detail}</span>
                      </div>
                    );
                  })}
                </div>
              )) : (
                <div className="omni-component-picker__empty">
                  {t('No compatible {capability} model found. Use the main search or HuggingFace zone to download/register one first.', { capability: t(config.label).toLowerCase() })}
                </div>
              )}
            </div>
            {queryText.length >= 2 && onHuggingFaceSearch && (
              <button
                type="button"
                className="omni-component-picker__hf-search"
                onMouseDown={e => e.preventDefault()}
                onClick={() => { onHuggingFaceSearch(query.trim()); setOpen(false); setActiveIndex(-1); }}
              >
                {t('Search HuggingFace for "{query}"', { query: query.trim() })}
              </button>
            )}
          </div>
        )}
      </div>
    </div>
  );
};

/* ── Component ─────────────────────────────────────────────── */

interface ModelManagerProps {
  onModelSelect: (model: string) => void;
  openModelRequest?: { modelName: string; nonce: number } | null;
}

const ModelManager: React.FC<ModelManagerProps> = ({ onModelSelect, openModelRequest }) => {
  const { t } = useI18n();
  useEffect(() => {
    // Direct/deep-linked Models loads must also warm the details/editor modules
    // automatically. Never make selecting a model the event that starts them.
    void preloadModelManagerSecondarySurfaces().catch(() => undefined);
  }, []);
  const serverModelState = useServerModelState();
  const models = serverModelState.models?.data ?? EMPTY_MODELS;
  const fullModelStateReady = serverModelState.models !== null;
  const [fastLocalModels, setFastLocalModels] = useState<ModelInfo[]>(EMPTY_MODELS);
  const visibleServerModels = fullModelStateReady ? models : fastLocalModels;
  const loadedModels = serverModelState.health?.all_models_loaded ?? EMPTY_LOADED_MODELS;
  const connectionStatus = serverModelState.status;
  const modelsLoading = serverModelState.refreshing && !fullModelStateReady && fastLocalModels.length === 0;
  const [busyModels, setBusyModels] = useState<ReadonlySet<string>>(() => new Set());
  const connection = api.connectionId;
  const isCurrentConnection = () => api.connectionId === connection;
  const markBusy = (name: string) => setBusyModels(prev => isCurrentConnection() ? new Set(prev).add(name) : prev);
  const clearBusy = (name: string) => setBusyModels(prev => {
    if (!isCurrentConnection() || !prev.has(name)) return prev;
    const next = new Set(prev);
    next.delete(name);
    return next;
  });
  // Errors are keyed by model so overlapping operations keep each other's
  // messages, and each auto-clear timer removes only the entry it created.
  const [loadErrors, setLoadErrors] = useState<ReadonlyMap<string, { message: string }>>(() => new Map());
  useEffect(() => api.onServerChange(() => {
    setBusyModels(new Set());
    setLoadErrors(new Map());
  }), []);
  const clearModelError = (name: string, entry?: { message: string }) => setLoadErrors(prev => {
    const current = prev.get(name);
    if (!current || (entry && current !== entry)) return prev;
    const next = new Map(prev);
    next.delete(name);
    return next;
  });
  const showModelError = (name: string, message: string, autoClearMs: number | null = 6000) => {
    if (!isCurrentConnection()) return;
    const entry = { message };
    setLoadErrors(prev => new Map(prev).set(name, entry));
    if (autoClearMs !== null) window.setTimeout(() => clearModelError(name, entry), autoClearMs);
  };
  // Loads can overlap and finish out of order; only the most recently requested
  // one may move the user to Chat.
  const latestLoadRequestRef = useRef<string | null>(null);
  const [loadJobs, setLoadJobs] = useState<ReadonlyMap<string, GuiLoadProgress>>(() => new Map());
  const activeLoadRef = useRef<Map<string, GuiLoadToken>>(new Map());
  const [loadNotice, setLoadNotice] = useState<string | null>(null);
  const [pulling, setPulling] = useState<Record<string, number>>({});  // model -> percent
  const [modelSync, setModelSync] = useState<ModelSyncSnapshot>(() => modelSyncStore.snapshot());
  const [downloadItems, setDownloadItems] = useState<DownloadListItem[]>(() => downloadStore.snapshot());
  const unknownActiveModelDownloadsRef = useRef<Set<string>>(new Set());
  const pullAbortRef = useRef<Record<string, AbortController>>({});
  const [selectedDetailModelId, setSelectedDetailModelId] = useState<string | null>(null);
  const [mobileDetailOpen, setMobileDetailOpen] = useState(false);
  const [searchQuery, setSearchQuery] = useState('');
  // Left nav-rail dimensions. Empty sets mean "all"; values within a group
  // are OR-ed while Task, Backend, Tags and the primary bucket are AND-ed.
  const [taskFilters, setTaskFilters] = useState<Set<FilterTab>>(() => new Set());
  const [primaryFilter, setPrimaryFilter] = useState<PrimaryFilter>('all');
  const [backendFilters, setBackendFilters] = useState<Set<string>>(() => new Set());
  const [tagFilters, setTagFilters] = useState<Set<string>>(() => new Set());
  const mobileRail = useWorkspaceMobileRail();
  const [navRailCollapsed, setNavRailCollapsed] = useState(false);
  const panelResize = useWorkspacePanelResize<HTMLDivElement>({
    storageKey: 'lemonade_workspace_models_list_width_v2',
    railCollapsed: navRailCollapsed,
  });
  const searchRef = useRef<HTMLInputElement>(null);

  // Remote registry search state. Provider switches are intentionally separate
  // from rail/category state so those UI changes never retrigger online calls.
  const [providerEnabled, setProviderEnabled] = useState<ProviderEnabledState>({
    huggingface: true,
    modelscope: true,
  });
  const [copiedRemoteKey, setCopiedRemoteKey] = useState<string | null>(null);
  const [hfResults, setHfResults] = useState<HFModelResult[]>([]);
  const [hfLoading, setHfLoading] = useState(false);
  const [hfError, setHfError] = useState<string | null>(null);
  const [modelScopeResults, setModelScopeResults] = useState<HFModelResult[]>([]);
  const [modelScopeLoading, setModelScopeLoading] = useState(false);
  const [modelScopeError, setModelScopeError] = useState<string | null>(null);
  const [selectedRemoteModel, setSelectedRemoteModel] = useState<HFModelResult | null>(null);
  const selectedRemoteModelRef = useRef(selectedRemoteModel);
  selectedRemoteModelRef.current = selectedRemoteModel;
  const [selectedRemoteProvider, setSelectedRemoteProvider] = useState<ModelRegistryProvider>('huggingface');
  const [pullingRemote, setPullingRemote] = useState<Record<string, { percent: number; modelName: string; checkpoint: string }>>({});
  const pullRemoteAbortRef = useRef<Record<string, AbortController>>({});
  const [remoteVariants, setRemoteVariants] = useState<Record<string, PullVariantsResult>>({});
  const [remoteVariantsLoading, setRemoteVariantsLoading] = useState<Record<string, boolean>>({});
  const [hfDetectedRecipes, setHfDetectedRecipes] = useState<Record<string, string | null>>({});

  const [showRouterEditor, setShowRouterEditor] = useState(false);
  const [routerEditorModel, setRouterEditorModel] = useState<ModelInfo | null>(null);
  const [routerDeleteCandidate, setRouterDeleteCandidate] = useState<ModelInfo | null>(null);
  const [routerDeleteError, setRouterDeleteError] = useState<string | null>(null);
  const [deletingRouterDefinition, setDeletingRouterDefinition] = useState(false);
  const [showCustomForm, setShowCustomForm] = useState(false);
  const [editingCustomModelName, setEditingCustomModelName] = useState<string | null>(null);
  const [customError, setCustomError] = useState<string | null>(null);
  const [customJsonNotice, setCustomJsonNotice] = useState<string | null>(null);
  const [externalModelDeleteNotice, setExternalModelDeleteNotice] = useState<ExternalModelDeleteNotice | null>(null);
  const [customDraft, setCustomDraft] = useState<CustomModelDraftState>(() => createEmptyCustomDraft());
  const [dynamicRecipeOptions, setDynamicRecipeOptions] = useState<Partial<Record<CustomModelCapability, CustomRecipeOption[]>>>({});
  const [customRecipeAvailabilityLoaded, setCustomRecipeAvailabilityLoaded] = useState(false);
  const [systemInfo, setSystemInfo] = useState<Record<string, unknown> | null>(() => api.systemInfoData);
  const pinnedModels = useMemo(
    () => loadedModels.filter(model => model.pinned === true).map(model => model.model_name),
    [loadedModels],
  );
  const [favoriteModels, setFavoriteModels] = useState<string[]>(() => loadFavoriteModels());
  // Real disk usage for the storage meter (null until/unless lemond exposes it).
  const [storageInfo, setStorageInfo] = useState<import('../api').StorageInfo | null>(null);
  const customJsonInputRef = useRef<HTMLInputElement>(null);
  const externalModelDeleteNoticeTimerRef = useRef<number | null>(null);

  const [serverDefaultCtxSize, setServerDefaultCtxSize] = useState<number>(DEFAULT_CONTEXT_SIZE);

  useEffect(() => {
    const seenBackendDownloads = new Set<string>();
    const refreshBackendInfo = (options: { afterPending?: boolean; maxAgeMs?: number }) => {
      if (api.isConnected) void api.systemInfo(options).catch(() => undefined);
    };
    const unsubscribe = downloadStore.subscribe(items => {
      setDownloadItems(items);
      let changed = false;
      for (const item of items) {
        if (item.downloadType !== 'backend' || item.status !== 'completed' || isDownloadActive(item)) continue;
        const key = `${item.id}:${item.createdAt}`;
        if (seenBackendDownloads.has(key)) continue;
        seenBackendDownloads.add(key);
        changed = true;
      }
      if (changed) refreshBackendInfo({ afterPending: true });
    });

    const onFocus = () => {
      if (document.hidden) return;
      const recipes = systemRecipeEntries(api.systemInfoData) || [];
      const updatePending = recipes.some(([, recipe]) => Object.values(rawBackendMap(recipe))
        .some(info => ['update_required', 'update_available'].includes(backendState(info))));
      refreshBackendInfo(updatePending ? {} : { maxAgeMs: FOCUS_SYSTEM_INFO_MAX_AGE_MS });
    };
    window.addEventListener('focus', onFocus);
    return () => {
      unsubscribe();
      window.removeEventListener('focus', onFocus);
    };
  }, []);

  useEffect(() => () => {
    if (externalModelDeleteNoticeTimerRef.current != null) {
      window.clearTimeout(externalModelDeleteNoticeTimerRef.current);
    }
  }, []);

  // The full catalog uses /models?show_all=true and can take noticeably longer
  // than the optimized downloaded-only endpoint.  On a cold Models mount, show
  // the user's local models as soon as the server is connected while the global
  // model-state refresh continues loading the complete catalog in the background.
  useEffect(() => {
    if (fullModelStateReady || connectionStatus !== 'connected') return;
    let cancelled = false;
    void api.models(false)
      .then(data => {
        if (!cancelled && !fullModelStateReady && Array.isArray(data.data)) {
          setFastLocalModels(data.data);
        }
      })
      .catch(() => undefined);
    return () => { cancelled = true; };
  }, [connectionStatus, fullModelStateReady]);

  useEffect(() => {
    if (fullModelStateReady && fastLocalModels.length > 0) setFastLocalModels(EMPTY_MODELS);
  }, [fastLocalModels.length, fullModelStateReady]);




  useEffect(() => {
    setFavoriteModels(loadFavoriteModels());
  }, []);

  // Fetch real model-storage disk stats. Returns null in the POC (lemond has no
  // disk endpoint yet) → the rail derives a graceful fallback. Re-runs when the
  // model set changes so the meter refreshes as downloads complete.
  useEffect(() => {
    let cancelled = false;
    api.getStorageInfo()
      .then(info => { if (!cancelled) setStorageInfo(info); })
      .catch(() => { if (!cancelled) setStorageInfo(null); });
    return () => { cancelled = true; };
  }, [visibleServerModels.length]);

  const applySystemInfo = useCallback((info: Record<string, unknown>) => {
    if (!api.isConnected) return;
    const hasRecipeData = Boolean(systemRecipeEntries(info));
    setSystemInfo(info);
    setDynamicRecipeOptions(hasRecipeData ? recipeOptionsFromSystemInfo(info) : {});
    setCustomRecipeAvailabilityLoaded(hasRecipeData);
  }, []);

  const refreshCustomRecipeAvailability = useCallback(async () => {
    if (!api.isConnected) {
      setDynamicRecipeOptions({});
      setCustomRecipeAvailabilityLoaded(false);
      setSystemInfo(null);
      return;
    }

    const infoAtStart = api.systemInfoData;
    try {
      // The system-info subscriber applies the fresh snapshot to the model list.
      await api.systemInfo();
    } catch {
      if (!api.isConnected || api.systemInfoData !== infoAtStart) return;
      setSystemInfo(null);
      setDynamicRecipeOptions({});
      setCustomRecipeAvailabilityLoaded(false);
    }
  }, []);

  useEffect(() => api.onSystemInfoChange(applySystemInfo), [applySystemInfo]);

  useEffect(() => {
    void refreshCustomRecipeAvailability();
  }, [connectionStatus, refreshCustomRecipeAvailability]);

  const refresh = useCallback(async () => {
    if (!api.isConnected) return;
    try {
      await api.refresh();
    } catch (err) {
      console.warn('Failed to refresh model list:', err);
    }
  }, []);

  useEffect(() => modelSyncStore.subscribe(setModelSync), []);

  // App owns startup connection. This fallback supports isolated mounts without
  // creating a second request when the global refresh is already in flight.
  useEffect(() => {
    if (connectionStatus !== 'connected' || serverModelState.models || serverModelState.refreshing) return;
    void api.ensureModelState();
  }, [connectionStatus, serverModelState.models, serverModelState.refreshing]);

  const refreshServerDefaultCtxSize = useCallback(async () => {
    if (!api.isConnected) {
      setServerDefaultCtxSize(DEFAULT_CONTEXT_SIZE);
      return;
    }
    try {
      const defaultCtxSize = await api.getDefaultContextSize();
      setServerDefaultCtxSize(typeof defaultCtxSize === 'number' ? defaultCtxSize : DEFAULT_CONTEXT_SIZE);
    } catch {
      setServerDefaultCtxSize(DEFAULT_CONTEXT_SIZE);
    }
  }, []);

  useEffect(() => {
    if (connectionStatus === 'connected') refreshServerDefaultCtxSize();
    else setServerDefaultCtxSize(DEFAULT_CONTEXT_SIZE);
  }, [connectionStatus, refreshServerDefaultCtxSize]);

  /* ── Remote registry search ────────────────────────────────
     Deliberately keyed ONLY by the text query and provider switch. Changing
     categories, primary modes, backend filters, tags, or capabilities merely
     filters cached results and never starts another online request. */

  useEffect(() => {
    const q = searchQuery.trim();
    if (q.length < 2 || !providerEnabled.huggingface) {
      setHfResults([]);
      setHfLoading(false);
      setHfError(null);
      return;
    }

    const cacheKey = providerSearchCacheKey('huggingface', q);
    const cached = REMOTE_SEARCH_CACHE.get(cacheKey);
    if (cached) {
      setHfResults(cached);
      const cachedVariants: Record<string, PullVariantsResult> = {};
      for (const result of cached) {
        const key = providerKey('huggingface', result.id);
        const variants = REMOTE_VARIANT_CACHE.get(key);
        if (variants) cachedVariants[key] = variants;
      }
      if (Object.keys(cachedVariants).length > 0) {
        setRemoteVariants(prev => ({ ...prev, ...cachedVariants }));
      }
      setHfLoading(false);
      setHfError(null);
      return;
    }

    setHfResults([]);
    setHfLoading(true);
    setHfError(null);
    const ac = new AbortController();
    const timer = window.setTimeout(async () => {
      try {
        const results = await searchHuggingFace(q, ac.signal);
        REMOTE_SEARCH_CACHE.set(cacheKey, results);
        setHfResults(results);
      } catch (err) {
        if (!ac.signal.aborted) {
          setHfResults([]);
          setHfError(friendlyErrorMessage(err));
        }
      } finally {
        if (!ac.signal.aborted) setHfLoading(false);
      }
    }, 500);

    return () => {
      window.clearTimeout(timer);
      ac.abort();
    };
  }, [searchQuery, providerEnabled.huggingface]);

  useEffect(() => {
    const q = searchQuery.trim();
    if (q.length < 2 || !providerEnabled.modelscope) {
      setModelScopeResults([]);
      setModelScopeLoading(false);
      setModelScopeError(null);
      return;
    }

    const cacheKey = providerSearchCacheKey('modelscope', q);
    const cached = REMOTE_SEARCH_CACHE.get(cacheKey);
    if (cached) {
      setModelScopeResults(cached);
      const cachedVariants: Record<string, PullVariantsResult> = {};
      for (const result of cached) {
        const key = providerKey('modelscope', result.id);
        const variants = REMOTE_VARIANT_CACHE.get(key);
        if (variants) cachedVariants[key] = variants;
      }
      if (Object.keys(cachedVariants).length > 0) {
        setRemoteVariants(prev => ({ ...prev, ...cachedVariants }));
      }
      setModelScopeLoading(false);
      setModelScopeError(null);
      return;
    }

    setModelScopeResults([]);
    setModelScopeLoading(true);
    setModelScopeError(null);
    const ac = new AbortController();
    const timer = window.setTimeout(async () => {
      try {
        const candidates = await searchModelScope(q, ac.signal);
        const validated: Array<{ result: HFModelResult; order: number }> = [];
        let next = 0;
        const publishValidated = () => {
          const ordered = [...validated]
            .sort((a, b) => a.order - b.order)
            .slice(0, MODELSCOPE_RESULT_LIMIT)
            .map(item => item.result);
          setModelScopeResults(ordered);
        };
        const worker = async () => {
          while (!ac.signal.aborted && validated.length < MODELSCOPE_RESULT_LIMIT && next < candidates.length) {
            const order = next;
            const candidate = candidates[next++];
            try {
              const variants = await loadRemoteVariants('modelscope', candidate.id, ac.signal);
              if (!variants?.variants?.length || validated.some(item => item.result.id === candidate.id)) continue;
              setRemoteVariants(prev => ({ ...prev, [providerKey('modelscope', candidate.id)]: variants }));
              validated.push({ result: candidate, order });
              publishValidated();
            } catch {
              // Registry metadata is only a candidate hint. Repositories without
              // usable GGUF variants are omitted, matching Lemonade main.
            }
          }
        };
        await Promise.all(Array.from({ length: Math.min(REMOTE_VARIANT_CONCURRENCY, candidates.length) }, worker));
        if (!ac.signal.aborted) {
          const finalResults = [...validated]
            .sort((a, b) => a.order - b.order)
            .slice(0, MODELSCOPE_RESULT_LIMIT)
            .map(item => item.result);
          REMOTE_SEARCH_CACHE.set(cacheKey, finalResults);
          setModelScopeResults(finalResults);
        }
      } catch (err) {
        if (!ac.signal.aborted) {
          setModelScopeResults([]);
          setModelScopeError(friendlyErrorMessage(err));
        }
      } finally {
        if (!ac.signal.aborted) setModelScopeLoading(false);
      }
    }, 400);

    return () => {
      window.clearTimeout(timer);
      ac.abort();
    };
  }, [searchQuery, providerEnabled.modelscope]);

  // Enrich HF rows with server-derived suggested_labels/mmproj metadata. The
  // module cache makes this a one-time probe per provider/repository, and these
  // probes only follow a new search result set — never a local filter change.
  useEffect(() => {
    if (!providerEnabled.huggingface || hfResults.length === 0) return;
    const ac = new AbortController();
    let next = 0;
    const candidates = hfResults.slice(0, 12);
    const worker = async () => {
      while (!ac.signal.aborted && next < candidates.length) {
        const candidate = candidates[next++];
        const key = providerKey('huggingface', candidate.id);
        if (remoteVariants[key] || Object.prototype.hasOwnProperty.call(hfDetectedRecipes, key)) continue;
        try {
          const variants = await loadRemoteVariants('huggingface', candidate.id, ac.signal);
          if (ac.signal.aborted) continue;
          if (variants && isCompatibleHuggingFaceVariantResult(variants)) {
            setRemoteVariants(prev => ({ ...prev, [key]: variants }));
            setHfDetectedRecipes(prev => ({ ...prev, [key]: variants.recipe }));
            continue;
          }
        } catch (error) {
          if (ac.signal.aborted) continue;
        }
        try {
          const recipe = await detectHuggingFaceBackend(candidate.id, ac.signal);
          if (ac.signal.aborted) continue;
          setHfDetectedRecipes(prev => ({ ...prev, [key]: recipe }));
          if (recipe && isCompatibleHuggingFaceRecipe(recipe)) {
            setRemoteVariants(prev => ({
              ...prev,
              [key]: {
                checkpoint: candidate.id,
                source: 'huggingface',
                recipe,
                repo_kind: recipe === 'flm' ? 'flm' : 'onnx',
                suggested_name: candidate.id.split('/').pop() || candidate.id,
                suggested_labels: [],
                mmproj_files: [],
                variants: [],
              },
            }));
          }
        } catch {
          if (!ac.signal.aborted) setHfDetectedRecipes(prev => ({ ...prev, [key]: null }));
        }
      }
    };
    void Promise.all(Array.from({ length: Math.min(3, candidates.length) }, worker));
    return () => { ac.abort(); };
  }, [hfResults, providerEnabled.huggingface]);

  useEffect(() => {
    setSelectedRemoteModel(null);
  }, [searchQuery]);

  useEffect(() => {
    if (!selectedRemoteModel || selectedRemoteProvider !== 'huggingface') return;
    const key = providerKey('huggingface', selectedRemoteModel.id);
    if (!Object.prototype.hasOwnProperty.call(hfDetectedRecipes, key)
      || isCompatibleHuggingFaceRecipe(hfDetectedRecipes[key])) return;
    setSelectedRemoteModel(null);
    setMobileDetailOpen(false);
  }, [hfDetectedRecipes, selectedRemoteModel, selectedRemoteProvider]);

  /* ── Actions ─────────────────────────────────────────────── */

  const findCurrentModel = (name: string): ModelInfo | null => {
    const target = name.trim().toLowerCase();
    if (!target) return null;
    const targetCustomKey = customModelNameKey(target);
    const matchesName = (candidateName: string, custom: boolean): boolean => {
      const candidate = candidateName.toLowerCase();
      if (candidate === target) return true;
      return custom && customModelNameKey(candidate) === targetCustomKey;
    };
    return allModels.find(mi => matchesName(modelName(mi), modelIsCustom(mi))) || null;
  };

  const canonicalComponentName = (name: string): string => {
    const trimmed = name.trim();
    if (!trimmed) return '';
    const info = findCurrentModel(trimmed);
    return info && modelIsCustom(info) ? canonicalCustomModelName(info) : trimmed;
  };

  const modelCheckpoint = (model: ModelInfo | null | undefined): string => {
    if (!model) return '';
    return String((model as any).checkpoint || (model as any).checkpoints?.main || '').trim();
  };

  const resolveRemoteModelName = (
    provider: ModelRegistryProvider,
    modelId: string,
    variantName: string,
    recipe: string,
    variants?: PullVariantsResult,
  ): string => {
    const checkpoint = remoteVariantCheckpoint(modelId, variantName, recipe, variants);
    const defaultName = remoteDefaultModelName(provider, modelId, variants, variantName, recipe);
    const lookup = (bareName: string): ModelInfo | null => (
      findCurrentModel(`user.${bareName}`) || findCurrentModel(bareName)
    );
    const matchesCheckpoint = (info: ModelInfo | null): boolean =>
      modelCheckpoint(info) === checkpoint && String(info?.recipe || '').toLowerCase() === recipe.toLowerCase();

    const existingDefault = lookup(defaultName);
    if (!existingDefault || matchesCheckpoint(existingDefault)) return `user.${defaultName}`;

    const owner = modelId.split('/')[0]?.trim() || '';
    const safeOwner = owner.replace(/[^A-Za-z0-9_.-]+/g, '-').replace(/^-+|-+$/g, '');
    const fallbackBase = safeOwner ? `${defaultName}-${safeOwner}` : defaultName;
    let candidate = fallbackBase;
    let suffix = 2;
    let existingCandidate = lookup(candidate);
    while (existingCandidate && !matchesCheckpoint(existingCandidate)) {
      candidate = `${fallbackBase}-${suffix}`;
      suffix += 1;
      existingCandidate = lookup(candidate);
    }
    return `user.${candidate}`;
  };

  const activeRemotePull = (
    provider: ModelRegistryProvider,
    modelId: string,
    variants?: PullVariantsResult,
  ): { modelName: string; percent: number; downloadId?: string } | null => {
    const key = providerKey(provider, modelId);
    const local = pullingRemote[key];
    if (local) {
      const download = activeDownloadForModel(downloadItems, local.modelName);
      return {
        modelName: local.modelName,
        percent: download?.percent ?? local.percent,
        downloadId: download?.id,
      };
    }

    const sourceMatches = (model: ModelInfo): boolean => {
      const source = String((model as any).registry_source || (model as any).source || '').toLowerCase();
      return !source || source === provider;
    };
    const activeDownloadForRegisteredModel = (model: ModelInfo): DownloadListItem | undefined => {
      const name = modelName(model);
      return activeDownloadForModel(downloadItems, name)
        || activeDownloadForModel(downloadItems, `user.${name}`);
    };
    const registered = allModels.find(model => {
      const checkpoint = modelCheckpoint(model);
      return sourceMatches(model)
        && (checkpoint === modelId || checkpoint.startsWith(`${modelId}:`))
        && Boolean(activeDownloadForRegisteredModel(model));
    });
    if (registered) {
      const name = modelName(registered);
      const download = activeDownloadForRegisteredModel(registered);
      if (download) return { modelName: name, percent: download.percent, downloadId: download.id };
    }

    return null;
  };


  const ensureServerRouterReady = async (name: string): Promise<ModelInfo> => {
    const fresh = await api.models(true);
    const key = name.trim().toLowerCase();
    const serverRouter = fresh.data.find(candidate => modelName(candidate).toLowerCase() === key) || null;
    if (!isRouterModelInfo(serverRouter)) {
      throw new Error(`Router ${name} is not registered on the server. Save it before using it.`);
    }
    const health = await api.health().catch(() => null);
    const preflight = preflightRouter(serverRouter, fresh.data, health?.all_models_loaded || []);
    if (!preflight.ok) throw new Error(routerPreflightError(preflight));
    return serverRouter;
  };

  const loadModelRuntime = async (
    target: ModelInfo | string,
    targets: Array<{ name: string; recipeOptions?: Record<string, unknown>; info?: ModelInfo | null; argumentSource: ModelLoadArgumentSource }>,
    visited = new Set<string>(),
    overrideOptions?: Record<string, unknown>,
  ): Promise<void> => {
    const name = typeof target === 'string' ? target : modelName(target);
    if (!name) return;
    const key = name.toLowerCase();
    if (visited.has(key)) throw new Error(`Circular Omni collection reference: ${name}`);
    visited.add(key);
    try {
      const info = typeof target === 'string' ? findCurrentModel(name) : target;
      if (isRouterModelInfo(info)) {
        await ensureServerRouterReady(name);
        return;
      }
      const components = info && isCollectionModel(info) ? getCollectionComponents(info) : [];
      if (components.length > 0) {
        for (const componentName of components) {
          const componentInfo = findCurrentModel(componentName);
          await loadModelRuntime(componentInfo || componentName, targets, visited,
            overrideOptions === undefined ? undefined : {});
        }
        return;
      }
      const custom = info ? customLoadOptions(info) : undefined;
      const recipeOptions = overrideOptions || custom ? { ...custom, ...overrideOptions } : undefined;
      const argumentSource = overrideOptions === undefined ? 'local-overrides' : 'server-config';
      if (recipeOptions) {
        for (const key of Object.keys(recipeOptions)) {
          if ((key.endsWith('_args') || key === 'merge_args')
            && !Object.prototype.hasOwnProperty.call(overrideOptions ?? {}, key)) {
            delete recipeOptions[key];
          }
        }
      }
      if (!targets.some(item => item.name.toLowerCase() === key)) {
        targets.push({ name, recipeOptions, info, argumentSource });
      }
    } finally {
      visited.delete(key);
    }
  };

  const showLoadError = (name: string, err: unknown) =>
    showModelError(name, friendlyErrorMessage(err));

  const updateLoadJob = (
    name: string,
    value: GuiLoadProgress | null | ((prev: GuiLoadProgress | null) => GuiLoadProgress | null),
  ) => {
    setLoadJobs(prev => {
      const current = prev.get(name) ?? null;
      const nextValue = typeof value === 'function' ? value(current) : value;
      if (current === nextValue) return prev;
      const next = new Map(prev);
      if (nextValue === null) next.delete(name);
      else next.set(name, nextValue);
      return next;
    });
  };

  const requestLoadInterrupt = async (active: GuiLoadToken) => {
    if (!active.id || active.interruptSent) return;
    active.interruptSent = true;
    try {
      await api.interruptJob(active.id);
      const notice = t('{name}: cancellation could not be confirmed. Retrying.', { name: active.modelName });
      setLoadNotice(prev => prev === notice ? null : prev);
    } catch {
      if (activeLoadRef.current.get(active.modelName) !== active) return;
      active.interruptSent = false;
      setLoadNotice(prev => prev ?? t('{name}: cancellation could not be confirmed. Retrying.', { name: active.modelName }));
    }
  };

  const handleCancelLoad = (name: string) => {
    const active = activeLoadRef.current.get(name);
    if (!active || active.modelName !== name || active.cancelRequested) return;
    active.cancelRequested = true;
    updateLoadJob(name, prev => prev?.modelName === name ? { ...prev, cancelling: true } : prev);
    void requestLoadInterrupt(active);
  };

  const runLoadJob = async (
    model: ModelInfo, overrideOptions?: Record<string, unknown>,
    preMarkedBusy = false, recordLatest = true,
  ) => {
    const name = modelName(model);
    if (activeLoadRef.current.has(name)) return;
    const recoveringNotice = t('{name}: checking server jobs after a lost load response.', { name });
    const active: GuiLoadToken = {
      modelName: name, id: null, cancelRequested: false, interruptSent: false,
    };
    activeLoadRef.current.set(name, active);
    if (!preMarkedBusy) markBusy(name);
    if (recordLatest) latestLoadRequestRef.current = name;
    updateLoadJob(name, isRouterModelInfo(model) ? null : {
      modelName: name, completed: 0, total: 0, cancelling: false,
      activeStep: null, stepStartedAt: null,
    });
    const stopDownloadWatch = downloadStore.watchForModelLoad();
    let terminal = false;
    let failedJob = false;
    try {
      const targets: Array<{ name: string; recipeOptions?: Record<string, unknown>; info?: ModelInfo | null; argumentSource: ModelLoadArgumentSource }> = [];
      await loadModelRuntime(model, targets, new Set<string>(), overrideOptions);
      if (active.cancelRequested) return;
      if (targets.length === 0) {
        await refresh();
        if (latestLoadRequestRef.current === name) onModelSelect(name);
        return;
      }
      updateLoadJob(name, prev => prev?.modelName === name ? { ...prev, total: targets.length } : prev);
      const { id } = await api.createModelLoadJob(name, targets, () => setLoadNotice(recoveringNotice));
      setLoadNotice(prev => prev === recoveringNotice ? null : prev);
      active.id = id;
      if (active.cancelRequested) void requestLoadInterrupt(active);
      let failedPolls = 0;
      const trackingNotice = t('{name}: unable to read the load status. Retrying; the job may still be running.', { name });
      while (true) {
        let job;
        try {
          job = await api.getJob(id);
          if (!job || !Array.isArray(job.steps)) throw new Error('Invalid load-job response');
          failedPolls = 0;
          setLoadNotice(prev => prev === trackingNotice ? null : prev);
        } catch (err) {
          if ((err as { status?: number }).status === 404) {
            terminal = true;
            await refresh().catch(() => undefined);
            throw new Error(`Load job ${id} no longer exists on the server.`);
          }
          if (++failedPolls === 3) setLoadNotice(trackingNotice);
          if (active.cancelRequested && !active.interruptSent) void requestLoadInterrupt(active);
          await new Promise<void>(resolve => window.setTimeout(resolve, Math.min(5000, 800 * failedPolls)));
          continue;
        }
        const completed = job.steps.filter(step => step.status === 'completed').length;
        const activeStep = job.steps.findIndex(step => step.status === 'running');
        const modelSizeGiB = activeStep >= 0 ? Number(targets[activeStep]?.info?.size) : NaN;
        updateLoadJob(name, prev => {
          if (prev?.modelName !== name) return prev;
          return {
            ...prev,
            completed,
            activeStep: activeStep >= 0 ? activeStep : null,
            stepStartedAt: activeStep < 0 ? null
              : prev.activeStep === activeStep ? prev.stepStartedAt ?? Date.now() : Date.now(),
            modelSizeGiB: Number.isFinite(modelSizeGiB) && modelSizeGiB > 0 ? modelSizeGiB : undefined,
          };
        });
        if (job.status === 'completed') {
          terminal = true;
          await refresh().catch(() => undefined);
          if (active.cancelRequested) setLoadNotice(t('{name} finished loading before cancellation took effect.', { name }));
          else if (latestLoadRequestRef.current === name) onModelSelect(name);
          void api.systemInfo({ afterPending: true }).catch(() => undefined);
          return;
        }
        if (job.status === 'interrupted') {
          terminal = true;
          setLoadNotice(prev => prev === t('{name}: cancellation could not be confirmed. Retrying.', { name }) ? null : prev);
          await refresh().catch(() => undefined);
          return;
        }
        if (job.status === 'failed') {
          terminal = true;
          failedJob = true;
          await refresh().catch(() => undefined);
          throw new Error(job.steps.find(step => step.status === 'failed')?.error || `Failed to load ${name}`);
        }
        if (active.cancelRequested && !active.interruptSent) void requestLoadInterrupt(active);
        await new Promise<void>(resolve => window.setTimeout(resolve, 800));
      }
    } catch (err) {
      const reportError = failedJob || !active.cancelRequested;
      if (!terminal && active.id) {
        active.cancelRequested = true;
        updateLoadJob(name, prev => prev?.modelName === name ? { ...prev, cancelling: true } : prev);
        while (!terminal) {
          void requestLoadInterrupt(active);
          try {
            const job = await api.getJob(active.id);
            terminal = job.status === 'interrupted' || job.status === 'completed' || job.status === 'failed';
          } catch (pollError) {
            terminal = (pollError as { status?: number }).status === 404;
          }
          if (!terminal) await new Promise<void>(resolve => window.setTimeout(resolve, 2000));
        }
        await refresh().catch(() => undefined);
      }
      if (!active.id) {
        setLoadNotice(prev => prev === recoveringNotice
          ? t('{name}: could not confirm the load request. Check server jobs before retrying.', { name }) : prev);
      }
      if (reportError) {
        console.error('Load failed:', err);
        showLoadError(name, err);
      }
    } finally {
      stopDownloadWatch();
      if (terminal && active.id) void api.deleteJob(active.id).catch(() => undefined);
      if (activeLoadRef.current.get(name) === active) {
        activeLoadRef.current.delete(name);
        updateLoadJob(name, null);
        clearBusy(name);
      }
    }
  };

  const handleLoad = async (model: ModelInfo, overrideOptions?: Record<string, unknown>) => {
    const name = modelName(model);
    if (busyModels.has(name) || activeLoadRef.current.has(name)) return;
    if (activeDownloadForModel(downloadStore.snapshot(), name)) {
      showLoadError(name, new Error(`${name} is still downloading. Wait for the download to finish before loading it.`));
      return;
    }
    clearModelError(name);
    await runLoadJob(model, overrideOptions);
  };

  const handleUnload = async (model: LoadedModel) => {
    const name = model.model_name;
    if (busyModels.has(name)) return;
    clearModelError(name);
    markBusy(name);
    const virtualComponents = Array.isArray(model.recipe_options?.components) && model.recipe_options?.virtual_collection === true
      ? model.recipe_options.components.filter((component): component is string => typeof component === 'string')
      : [];
    try {
      if (virtualComponents.length > 0) {
        await Promise.allSettled(virtualComponents.map(component => api.unloadModel(component)));
      } else {
        await api.unloadModel(name);
      }
    } catch (err) {
      console.error('Unload failed:', err);
      showModelError(name, friendlyErrorMessage(err));
    }
    await refresh();
    clearBusy(name);
  };

  // #2356 (simplified): a load-time template change needs a real reload. The
  // detail panel already classifies live-vs-reload and rebinds the active
  // template; here we just perform the reload (unload + load via api.reloadModel)
  // and refresh so the loaded-model snapshot reflects the reinitialization.
  // Live (request-time) changes never reach here — they are a pure client-local
  // rebind handled entirely in the panel (no server round-trip).
  const handleReloadModel = async (
    model: LoadedModel,
    recipeOptions?: Record<string, unknown>,
  ) => {
    const name = model.model_name;
    const info = allModels.find(m => modelName(m) === name) ?? null;
    markBusy(name);
    try {
      await api.reloadModel(name, recipeOptions, info,
        recipeOptions === undefined ? 'local-overrides' : 'server-config');
    } finally {
      await refresh();
      clearBusy(name);
    }
  };

  const handleDeleteRouterDefinition = async (name: string): Promise<void> => {
    if (!api.isConnected) {
      throw new Error(`Could not delete ${name}: Lemonade is disconnected.`);
    }
    await api.deleteModel(name);
    await refresh();
    if (selectedDetailModelId === name) setSelectedDetailModelId(null);
  };

  const confirmRouterDefinitionDelete = async () => {
    const candidate = routerDeleteCandidate;
    if (!candidate || deletingRouterDefinition) return;
    const name = modelName(candidate);
    setDeletingRouterDefinition(true);
    setRouterDeleteError(null);
    try {
      await handleDeleteRouterDefinition(name);
      setRouterDeleteCandidate(null);
    } catch (err) {
      setRouterDeleteError(err instanceof Error ? err.message : 'Could not delete router definition.');
    } finally {
      setDeletingRouterDefinition(false);
    }
  };

  const showExternalModelDeleteNotice = (model: ModelInfo) => {
    if (externalModelDeleteNoticeTimerRef.current != null) {
      window.clearTimeout(externalModelDeleteNoticeTimerRef.current);
    }
    setExternalModelDeleteNotice({
      displayName: String(model.display_name || modelName(model)),
    });
    externalModelDeleteNoticeTimerRef.current = window.setTimeout(() => {
      externalModelDeleteNoticeTimerRef.current = null;
      setExternalModelDeleteNotice(null);
    }, 8000);
  };

  const handleDelete = async (model: ModelInfo) => {
    const name = modelName(model);
    if (busyModels.has(name)) return;
    if (isExtraModelsDirModel(model)) {
      showExternalModelDeleteNotice(model);
      return;
    }
    const custom = modelIsCustom(model);
    if (custom && String((model as any).recipe || '').toLowerCase() === ROUTER_RECIPE) {
      setRouterDeleteError(null);
      setRouterDeleteCandidate(model);
      return;
    }
    const displayName = model.display_name || name;
    const collection = custom && isCollectionModel(model);
    const message = collection
      ? `Delete Omni collection "${displayName}"? This removes only the collection definition. Component model files will not be removed.`
      : custom
        ? `Delete custom model "${displayName}"? This removes the model definition and downloaded model files, if present.`
        : `Delete the downloaded files for "${displayName}"? If the model is loaded, it will be unloaded first.`;
    const confirmation = collection ? message : `${message}

${t('Shared model files are kept while another registration references them.')}`;
    if (!confirm(confirmation)) return;
    clearModelError(name);
    markBusy(name);
    try {
      if (custom && !api.isConnected) throw new Error('Connect to the Lemonade server before deleting a custom model.');
      await api.deleteModel(name);
      if (!isCurrentConnection()) return;
      await refresh();
      if (custom && isCurrentConnection()) setSelectedDetailModelId(current => current === name ? null : current);
    } catch (err) {
      const failure = err as LemonadeRequestError;
      const reason = failure?.serverMessage === undefined
        ? friendlyErrorMessage(err)
        : failure.serverMessage || t('Could not delete {name} (HTTP {status}). Check the server log.', { name, status: String(failure.status) });
      showModelError(name, reason, null);
    } finally {
      clearBusy(name);
    }
  };

  const handlePull = async (model: ModelInfo) => {
    const name = modelName(model);
    if (pulling[name] !== undefined || activeDownloadForModel(downloadStore.snapshot(), name)) return;
    const ac = new AbortController();
    pullAbortRef.current[name] = ac;
    setPulling(p => ({ ...p, [name]: 0 }));
    downloadStore.wake(name, 'model');

    const callbacks: PullCallbacks = {
      onProgress: (data) => {
        const item = downloadStore.wake(name, 'model');
        setPulling(p => ({ ...p, [name]: item?.percent ?? p[name] ?? 0 }));
      },
      onComplete: (data) => {
        downloadStore.wake(name, 'model');
        delete pullAbortRef.current[name];
        setPulling(p => { const next = { ...p }; delete next[name]; return next; });
        refresh();
      },
      onError: (err) => {
        downloadStore.wake(name, 'model');
        showModelError(name, friendlyErrorMessage(err));
        delete pullAbortRef.current[name];
        setPulling(p => { const next = { ...p }; delete next[name]; return next; });
      },
      signal: ac.signal,
    };

    try {
      await api.pullModel(name, callbacks);
    } finally {
      delete pullAbortRef.current[name];
      setPulling(p => {
        if (p[name] === undefined) return p;
        const next = { ...p };
        delete next[name];
        return next;
      });
    }
  };

  const handleCancelPull = async (name: string) => {
    pullAbortRef.current[name]?.abort();
    await api.controlDownload(`model:${name}`, 'cancel').catch(() => undefined);
    delete pullAbortRef.current[name];
    await downloadStore.refresh();
    setPulling(p => { const next = { ...p }; delete next[name]; return next; });
  };

  const handlePullAndLoad = async (model: ModelInfo, overrideOptions?: Record<string, unknown>) => {
    const name = modelName(model);
    if (pulling[name] !== undefined || activeDownloadForModel(downloadStore.snapshot(), name)) return;
    const ac = new AbortController();
    pullAbortRef.current[name] = ac;
    setPulling(p => ({ ...p, [name]: 0 }));
    downloadStore.wake(name, 'model');
    latestLoadRequestRef.current = name;

    let completion: Promise<void> | undefined;

    const callbacks: PullCallbacks = {
      onProgress: (data) => {
        const item = downloadStore.wake(name, 'model');
        setPulling(p => ({ ...p, [name]: item?.percent ?? p[name] ?? 0 }));
      },
      onComplete: (data) => {
        // pullModel does not await onComplete; track the handoff until it settles.
        completion = (async () => {
          downloadStore.wake(name, 'model');
          markBusy(name);
          let handedOff = false;
          try {
            await refresh();
            if (ac.signal.aborted) return;
            setPulling(p => { const next = { ...p }; delete next[name]; return next; });
            if (activeLoadRef.current.has(name)) return;
            handedOff = true;
            await runLoadJob(model, overrideOptions, true, false);
          } finally {
            if (!handedOff && !activeLoadRef.current.has(name)) clearBusy(name);
          }
        })().catch(err => {
          if (!ac.signal.aborted) showModelError(name, friendlyErrorMessage(err));
        });
      },
      onError: (err) => {
        downloadStore.wake(name, 'model');
        showModelError(name, friendlyErrorMessage(err));
        delete pullAbortRef.current[name];
        setPulling(p => { const next = { ...p }; delete next[name]; return next; });
      },
      signal: ac.signal,
    };

    try {
      await api.pullModel(name, callbacks);
      if (completion) await completion;
    } finally {
      delete pullAbortRef.current[name];
      setPulling(p => {
        if (p[name] === undefined) return p;
        const next = { ...p };
        delete next[name];
        return next;
      });
    }
  };

  const handleRemotePull = async (provider: ModelRegistryProvider, modelId: string, variantName: string, recipe: string) => {
    const key = providerKey(provider, modelId);
    const vdata = remoteVariants[key];
    if (activeRemotePull(provider, modelId, vdata)) return;
    // Models already known to lemond are downloaded by their server-owned ID.
    const registeredModel = findRegisteredRemoteModel(allModels, provider, modelId, variantName, recipe, vdata);
    if (registeredModel) {
      setSelectedRemoteModel(null);
      setSelectedDetailModelId(modelName(registeredModel));
      await handlePull(registeredModel);
      return;
    }
    const checkpoint = remoteVariantCheckpoint(modelId, variantName, recipe, vdata);
    const targetModelName = resolveRemoteModelName(provider, modelId, variantName, recipe, vdata);
    const ac = new AbortController();
    pullRemoteAbortRef.current[key] = ac;
    setPullingRemote(p => ({ ...p, [key]: { percent: 0, modelName: targetModelName, checkpoint } }));
    downloadStore.wake(targetModelName, 'model');

    const callbacks: PullCallbacks = {
      onProgress: (data) => {
        const item = downloadStore.wake(targetModelName, 'model');
        setPullingRemote(p => ({
          ...p,
          [key]: {
            percent: item?.percent ?? p[key]?.percent ?? 0,
            modelName: targetModelName,
            checkpoint,
          },
        }));
      },
      onComplete: async (data) => {
        downloadStore.wake(targetModelName, 'model');
        delete pullRemoteAbortRef.current[key];
        setPullingRemote(p => { const next = { ...p }; delete next[key]; return next; });
        await refresh();
        if (selectedRemoteModelRef.current?.id === modelId) {
          const targetKey = customModelNameKey(targetModelName);
          const fresh = await api.models(true).catch(() => null);
          const pulled = fresh?.data.find(m => customModelNameKey(modelName(m)) === targetKey);
          setSelectedRemoteModel(null);
          setSelectedDetailModelId(pulled ? modelName(pulled) : targetModelName);
        }
      },
      onError: (err) => {
        downloadStore.wake(targetModelName, 'model');
        showModelError(targetModelName, friendlyErrorMessage(err));
        console.error(`${PROVIDER_META[provider].label} pull failed:`, err);
        delete pullRemoteAbortRef.current[key];
        setPullingRemote(p => { const next = { ...p }; delete next[key]; return next; });
      },
      signal: ac.signal,
    };

    const labels = new Set(vdata?.suggested_labels || []);
    if (recipe !== 'strata' && vdata?.mmproj_files?.length) labels.add('vision');
    if (recipe === 'strata') labels.delete('vision');

    const draftFile = recipe !== 'strata' ? vdata?.variants.find(v => v.name === variantName)?.draft_file : undefined;
    const checkpoints = draftFile
      ? { main: checkpoint, draft: `${modelId}:${draftFile}` }
      : undefined;
    try {
      await api.pullModel(targetModelName, callbacks, {
        checkpoint,
        recipe,
        source: provider,
        mmproj: recipe !== 'strata' ? vdata?.mmproj_files?.[0] : undefined,
        checkpoints,
        labels: [...labels],
        vision: labels.has('vision'),
        embedding: labels.has('embeddings'),
        reranking: labels.has('reranking'),
      });
    } finally {
      delete pullRemoteAbortRef.current[key];
      setPullingRemote(p => {
        if (!p[key]) return p;
        const next = { ...p };
        delete next[key];
        return next;
      });
    }
  };

  const handleCancelRemotePull = async (provider: ModelRegistryProvider, modelId: string) => {
    const key = providerKey(provider, modelId);
    pullRemoteAbortRef.current[key]?.abort();
    const vdata = remoteVariants[key];
    const active = activeRemotePull(provider, modelId, vdata);
    if (active) {
      await api.controlDownload(active.downloadId || `model:${active.modelName}`, 'cancel').catch(() => undefined);
      await downloadStore.refresh();
    }
    delete pullRemoteAbortRef.current[key];
    setPullingRemote(p => { const next = { ...p }; delete next[key]; return next; });
  };

  const fetchRemoteVariants = async (provider: ModelRegistryProvider, modelId: string) => {
    const key = providerKey(provider, modelId);
    if (remoteVariants[key] || remoteVariantsLoading[key]) return;
    setRemoteVariantsLoading(prev => ({ ...prev, [key]: true }));
    try {
      const result = await loadRemoteVariants(provider, modelId);
      if (result) setRemoteVariants(prev => ({ ...prev, [key]: result }));
    } catch (err) {
      console.error(`Failed to fetch ${PROVIDER_META[provider].label} variants for`, modelId, err);
    }
    setRemoteVariantsLoading(prev => ({ ...prev, [key]: false }));
  };


  const handleCustomDraftChange = (patch: Partial<CustomModelDraftState>) => {
    setCustomDraft(prev => ({ ...prev, ...patch }));
    setCustomError(null);
  };

  const openCustomForm = (mode: CustomFormMode = 'model') => {
    setShowRouterEditor(false);
    setRouterEditorModel(null);
    setEditingCustomModelName(null);
    setCustomDraft(createEmptyCustomDraft(mode));
    setCustomError(null);
    setShowCustomForm(true);
    setMobileDetailOpen(true);
    void refreshCustomRecipeAvailability();
  };

  const openEngineVariantForm = (model: ModelInfo) => {
    const source = variantSource(model);
    const capability = capabilityFromModelInfo(model);
    if (!source || !canAddEngineVariant(model, systemInfo) || !CUSTOM_CAPABILITIES.some(c => c.value === capability)) return;
    const draft = customDraftFromModel({ ...model, type: capability });
    const baseName = `${draft.displayName} variant`;
    let displayName = baseName;
    for (let n = 2; variantNameTaken(normalizeModelName(displayName), visibleServerModels); n++) {
      displayName = `${baseName} ${n}`;
    }
    openCustomForm('model');
    setCustomDraft({ ...draft, name: '', displayName, variantSource: source });
  };

  const openCustomCollectionEditor = (model: ModelInfo) => {
    setShowRouterEditor(false);
    setRouterEditorModel(null);
    const name = modelName(model);
    setSelectedDetailModelId(name);
    setMobileDetailOpen(true);
    setEditingCustomModelName(name);
    setCustomDraft(customDraftFromModel(model));
    setCustomError(null);
    setShowCustomForm(true);
    void refreshCustomRecipeAvailability();
  };

  const closeCustomForm = () => {
    setShowCustomForm(false);
    setEditingCustomModelName(null);
    setCustomError(null);
  };

  const openRouterEditor = (model?: ModelInfo | null) => {
    closeCustomForm();
    const routerModel = model && String((model as any).recipe || '').toLowerCase() === ROUTER_RECIPE ? model : null;
    setRouterEditorModel(routerModel);
    setShowRouterEditor(true);
    setMobileDetailOpen(true);
  };

  const closeRouterEditor = () => {
    setShowRouterEditor(false);
    setRouterEditorModel(null);
  };

  const handleRegisterRouter = async (
    request: RouterPullRequest,
    displayName?: string,
  ): Promise<void> => {
    if (!api.isConnected) throw new Error('Connect to the Lemonade server before saving a router.');

    const registered = new Set<string>();
    const registering = new Set<string>();
    const registerCustomDependency = async (component: ModelInfo): Promise<void> => {
      const name = modelName(component);
      const key = name.toLowerCase();
      if (!name || registered.has(key) || !modelIsCustom(component)) return;
      if (registering.has(key)) throw new Error(`Circular custom component reference: ${name}`);
      registering.add(key);
      if (isCollectionModel(component)) {
        for (const nestedName of getCollectionComponents(component)) {
          const nested = findCurrentModel(nestedName);
          if (nested) await registerCustomDependency(nested);
        }
      }
      await api.registerModelDefinition(canonicalCustomModelName(component), customRegistrationOptions(component));
      registering.delete(key);
      registered.add(key);
    };

    for (const componentName of request.components) {
      const component = findCurrentModel(componentName);
      if (component) await registerCustomDependency(component);
    }

    const routerInfo = {
      id: request.model_name,
      name: request.model_name,
      model_name: request.model_name,
      display_name: displayName?.trim() || routerDisplayName(request.model_name),
      recipe: request.recipe,
      type: 'chat',
      labels: ['custom', 'router', 'chat'],
      downloaded: true,
      custom: true,
      version: request.version,
      components: request.components,
      routing: request.routing,
    } as ModelInfo;
    const fresh = await api.models(true).catch(() => ({ data: allModels }));
    const health = await api.health().catch(() => null);
    const preflight = preflightRouter(routerInfo, fresh.data, health?.all_models_loaded || loadedModels);
    if (!preflight.ok) throw new Error(routerPreflightError(preflight));

    await api.registerModelDefinition(request.model_name, {
      version: request.version,
      recipe: request.recipe,
      components: request.components,
      routing: request.routing,
      display_name: displayName?.trim() || routerDisplayName(request.model_name),
    });
    await refresh();
  };


  const handleRouterSaved = (model: ModelInfo) => {
    setRouterEditorModel(model);
    setPrimaryFilter('all');
    setSearchQuery('');
    setSelectedDetailModelId(modelName(model));
  };

  const recipeOptionsForDraft = useCallback((capability: CustomModelCapability, omniSource: 'single' | 'collection') => {
    if (capability === 'omni' && omniSource === 'collection') {
      return recipeOptionsForCustomDraft(capability, omniSource);
    }

    const dynamic = dynamicRecipeOptions[capability] || [];
    if (dynamic.length > 0) return dynamic;

    // Fallback only when /system-info is unavailable. If /system-info.recipes
    // was loaded and has no non-unsupported backend for this capability, keep
    // the selector empty instead of re-introducing unsupported static options.
    if (customRecipeAvailabilityLoaded) return [];

    return recipeOptionsForCustomDraft(capability, omniSource);
  }, [customRecipeAvailabilityLoaded, dynamicRecipeOptions]);

  const defaultRecipeForCapability = (capability: CustomModelCapability, omniSource: 'single' | 'collection' = customDraft.omniSource) => {
    const options = recipeOptionsForDraft(capability, omniSource);
    return options[0]?.value || 'llamacpp';
  };

  const handleExportCustomModels = () => {
    const customServerModels = visibleServerModels.filter(model =>
      modelIsCustom(model) && String((model as any).recipe || '').toLowerCase() !== ROUTER_RECIPE
    );
    exportJsonFile('lemonade-custom-models', exportCustomModelsPayload(customServerModels));
    setCustomJsonNotice(t('Exported custom model JSON.'));
    window.setTimeout(() => setCustomJsonNotice(null), 2200);
  };

  const handleImportCustomModels = async (file: File | null | undefined) => {
    if (!file) return;
    setCustomError(null);
    try {
      if (!api.isConnected) throw new Error('Connect to the Lemonade server before importing custom models.');
      const payload = JSON.parse(await file.text());
      const parsed = parseCustomModelsImport(payload);
      const records = parsed.drafts.map(draft => buildCustomModelRecord(draft));
      records.sort((a, b) => Number(Boolean(a.components?.length)) - Number(Boolean(b.components?.length)));

      let imported = 0;
      const errors = [...parsed.errors];
      for (const record of records) {
        try {
          const info = customModelToModelInfo(record);
          await api.registerModelDefinition(record.name, customRegistrationOptions(info));
          imported += 1;
        } catch (err) {
          errors.push(`${record.name}: ${err instanceof Error ? err.message : String(err)}`);
        }
      }
      await refresh();
      const skipped = parsed.skipped + (records.length - imported);
      setCustomJsonNotice(`Imported ${imported} custom model${imported === 1 ? '' : 's'}${skipped ? `, skipped ${skipped}` : ''}.`);
      if (errors.length) setCustomError(errors.slice(0, 3).join(' '));
      window.setTimeout(() => setCustomJsonNotice(null), 3200);
    } catch (err) {
      setCustomError(`Could not import JSON: ${err instanceof Error ? err.message : String(err)}`);
    } finally {
      if (customJsonInputRef.current) customJsonInputRef.current.value = '';
    }
  };

  const togglePinnedModel = async (name: string) => {
    const loaded = loadedModels.find(model => model.model_name.toLowerCase() === name.toLowerCase());
    if (!loaded) {
      showModelError(name, `Cannot change pin state for ${name}: the model is no longer loaded.`, null);
      return;
    }

    try {
      clearModelError(name);
      await api.setModelPinned(name, loaded.pinned !== true);
    } catch (error) {
      showModelError(name, friendlyErrorMessage(error), null);
    }
  };

  const toggleFavoriteModel = (name: string) => {
    setFavoriteModels(prev => {
      const exists = prev.some(item => item.toLowerCase() === name.toLowerCase());
      const next = exists ? prev.filter(item => item.toLowerCase() !== name.toLowerCase()) : [name, ...prev];
      saveFavoriteModels(next);
      return next;
    });
  };

  const handleSaveCustomModel = async (e: React.FormEvent) => {
    e.preventDefault();
    setCustomError(null);
    try {
      if (!customDraft.displayName.trim()) {
        throw new Error('Enter a model name.');
      }
      if (customDraft.capability === 'omni' && customDraft.omniSource === 'collection' && !customDraft.llmComponent.trim()) {
        throw new Error('Select a planner LLM for the Omni collection.');
      }
      const isOmniCollection = customDraft.capability === 'omni' && customDraft.omniSource === 'collection';
      const componentRoles = {
        llm: canonicalComponentName(customDraft.llmComponent),
        vision: canonicalComponentName(customDraft.visionComponent),
        image: canonicalComponentName(customDraft.imageComponent),
        edit: canonicalComponentName(customDraft.editComponent),
        transcription: canonicalComponentName(customDraft.transcriptionComponent),
        speech: canonicalComponentName(customDraft.speechComponent),
      };
      const builtinToolNames = new Set(['generate_image', 'edit_image', 'text_to_speech', 'transcribe_audio', 'analyze_image']);
      const seenCustomToolNames = new Set<string>();
      const customTools = isOmniCollection
        ? customDraft.omniCustomTools.map((tool, index): CustomOmniToolDefinition | null => {
          const hasAnyValue = [tool.name, tool.description, tool.targetModel, tool.systemPrompt, tool.promptTemplate, tool.parametersJson, tool.maxTokens].some(value => String(value || '').trim());
          if (!hasAnyValue) return null;
          const name = sanitizeOmniToolName(tool.name);
          if (!name) throw new Error(`Custom tool ${index + 1}: enter a tool name.`);
          if (builtinToolNames.has(name)) throw new Error(`Custom tool ${name} conflicts with a built-in Omni tool.`);
          if (seenCustomToolNames.has(name.toLowerCase())) throw new Error(`Custom tool ${name} is duplicated.`);
          seenCustomToolNames.add(name.toLowerCase());
          const targetModel = tool.targetModel.trim();
          if (!targetModel) throw new Error(`Custom tool ${name}: select a target model.`);
          const configuredTargets = configuredOmniToolTargetIds(customDraft, tool.targetType);
          if (!configuredTargets.some(candidate => candidate.toLowerCase() === targetModel.toLowerCase())) {
            throw new Error(`Custom tool ${name}: target ${targetModel} is not configured in this Omni collection.`);
          }
          const description = tool.description.trim();
          if (!description) throw new Error(`Custom tool ${name}: enter a description so the planner knows when to call it.`);
          let parameters: Record<string, unknown>;
          try {
            const parsed = JSON.parse(tool.parametersJson || defaultOmniToolParametersJson(tool.targetType));
            if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) throw new Error('schema must be a JSON object');
            parameters = parsed as Record<string, unknown>;
          } catch (err) {
            throw new Error(`Custom tool ${name}: invalid JSON parameter schema (${err instanceof Error ? err.message : String(err)}).`);
          }
          const maxTokens = Number(tool.maxTokens);
          return {
            id: tool.id,
            name,
            description,
            target_model: canonicalComponentName(targetModel),
            target_type: tool.targetType,
            system_prompt: tool.systemPrompt.trim() || undefined,
            prompt_template: tool.promptTemplate.trim() || undefined,
            parameters,
            max_tokens: Number.isFinite(maxTokens) && maxTokens > 0 ? Math.floor(maxTokens) : undefined,
          };
        }).filter((tool): tool is CustomOmniToolDefinition => tool !== null)
        : [];
      const components = customDraft.omniSource === 'collection'
        ? Array.from(new Set(Object.values(componentRoles).map(v => v.trim()).filter(Boolean)))
        : [];
      const omniSystemPrompt = customDraft.omniSystemPrompt.trim();
      const availableRecipeOptions = recipeOptionsForDraft(customDraft.capability, customDraft.omniSource);
      const selectedRecipeOption = availableRecipeOptions.find(option => option.value === customDraft.recipe)
        || availableRecipeOptions[0];
      if (!selectedRecipeOption) {
        setCustomError(t('No compatible recipe/backend is available for this capability on the connected Lemonade server.'));
        return;
      }
      const selectedRecipe = selectedRecipeOption.recipe;
      const checkpoint = customDraft.checkpoint.trim();
      const labels = customDraft.labels.split(',');
      const fields = isOmniCollection ? [] : companionCheckpointFields(
        selectedRecipe, customDraft.capability, systemInfo,
        customImagePurpose(selectedRecipe, labels) === 'upscaling',
        customDraft.companionCheckpoints,
      );
      const extraCheckpoints: Record<string, string> = isOmniCollection ? {} : collectCompanionCheckpoints(
        fields, customDraft.companionCheckpoints, (kind, roles) => kind === 'unsupported'
          ? t('Selected recipe does not support checkpoint roles: {roles}. Choose another recipe or clear those fields.', { roles })
          : t('Missing required checkpoint roles: {roles}.', { roles }),
      );
      // Preserve the existing conditional image-pipeline validation. The
      // descriptor declares accepted roles, not per-model requirements.
      if (customDraft.capability === 'image') {
        customImageCompanionCheckpoints(selectedRecipe, labels,
          extraCheckpoints.text_encoder ?? '', extraCheckpoints.vae ?? '');
      }
      const checkpoints = checkpoint && Object.keys(extraCheckpoints).length > 0
        ? { main: checkpoint, ...extraCheckpoints }
        : undefined;
      const saveName = editingCustomModelName || implicitCustomModelName(customDraft.displayName, customDraft.checkpoint, customDraft.capability === 'omni' ? 'omni-model' : 'custom-model');
      const saved = buildCustomModelRecord({
        name: saveName,
        displayName: customDraft.displayName,
        checkpoint,
        checkpoints,
        recipe: selectedRecipe || customDraft.recipe,
        recipeOptions: undefined,
        system_prompt: isOmniCollection && omniSystemPrompt && omniSystemPrompt !== DEFAULT_OMNI_SYSTEM_PROMPT_TEMPLATE
          ? omniSystemPrompt
          : undefined,
        capability: customDraft.capability,
        maxContextWindow: undefined,
        labels: customDraft.labels.split(',').map(l => l.trim()).filter(Boolean),
        components,
        componentRoles,
        customTools,
      });
      if (!api.isConnected) throw new Error('Connect to the Lemonade server before saving a custom model.');
      const savedInfo = customModelToModelInfo(saved);

      // Custom model persistence is server-owned. Collections register custom
      // component definitions first, then every custom model is synchronously
      // persisted through lemond before the editor reports success.
      if (isOmniCollection) {
        for (const componentName of getCollectionComponents(savedInfo)) {
          const componentInfo = findCurrentModel(componentName);
          if (componentInfo && modelIsCustom(componentInfo)) {
            await api.registerModelDefinition(canonicalCustomModelName(componentInfo), customRegistrationOptions(componentInfo));
          }
        }
      }
      const definition = customRegistrationOptions(savedInfo);
      if (customDraft.variantSource) {
        // Register is an upsert. Check the latest server list before creating a
        // variant, rather than silently replacing an existing definition.
        const latest = await api.models(true);
        if (variantNameTaken(saved.name, latest.data)) {
          throw new Error(t('This model name already exists. Choose a different name.'));
        }
      }
      const registration = await api.registerModelDefinition(saved.name, customDraft.variantSource
        ? { ...definition, source: customDraft.variantSource }
        : definition);
      const persistedName = typeof registration.model_name === 'string' && registration.model_name.trim()
        ? registration.model_name.trim()
        : saved.name;
      await refresh();

      setShowCustomForm(false);
      setEditingCustomModelName(null);
      setPrimaryFilter('all');
      setSearchQuery('');
      setSelectedDetailModelId(persistedName);
      setMobileDetailOpen(true);
      setCustomDraft(createEmptyCustomDraft());
      setCustomJsonNotice(`Saved ${persistedName} to lemond.`);
      window.setTimeout(() => setCustomJsonNotice(null), 2600);
    } catch (err) {
      setCustomError(err instanceof Error ? err.message : 'Could not save custom model.');
    }
  };

  /* ── Derived data ────────────────────────────────────────── */

  const allModels = useMemo(() => {
    const seen = new Set<string>();
    const merged: ModelInfo[] = [];
    const loadedNames = new Set(loadedModels.map(lm => lm.model_name.toLowerCase()));
    for (const m of visibleServerModels) {
      const name = modelName(m).toLowerCase();
      if (!name || seen.has(name)) continue;
      // Hide models explicitly marked as not suggested, unless they are downloaded or loaded
      if ((m as any).suggested === false && !(m as any).downloaded && !loadedNames.has(name)) continue;
      seen.add(name);
      merged.push(m);
    }
    return merged;
  }, [visibleServerModels, loadedModels]);
  const variantGroups = useMemo(() => engineVariantGroups(allModels), [allModels]);

  useEffect(() => {
    const knownNames = new Set(visibleServerModels.map(model => customModelNameKey(modelName(model))));
    const unknownActiveIds = new Set(
      downloadItems
        .filter(item => item.downloadType === 'model' && isDownloadActive(item))
        .filter(item => !knownNames.has(customModelNameKey(item.modelName)))
        .map(item => item.id),
    );
    const appeared = [...unknownActiveIds].some(
      id => !unknownActiveModelDownloadsRef.current.has(id),
    );
    unknownActiveModelDownloadsRef.current = unknownActiveIds;
    if (appeared) void refresh();
  }, [downloadItems, refresh, visibleServerModels]);

  const omniComponentOptions = useMemo(() => {
    const roles: Record<OmniComponentRole, OmniComponentOption[]> = {
      llm: [],
      vision: [],
      image: [],
      edit: [],
      transcription: [],
      speech: [],
    };
    const seenByRole: Record<OmniComponentRole, Set<string>> = {
      llm: new Set<string>(),
      vision: new Set<string>(),
      image: new Set<string>(),
      edit: new Set<string>(),
      transcription: new Set<string>(),
      speech: new Set<string>(),
    };
    for (const m of allModels) {
      for (const role of Object.keys(roles) as OmniComponentRole[]) {
        if (!isOmniComponentEligible(m, role)) continue;
        const option = omniComponentOptionFromModel(m);
        const key = option.id.toLowerCase();
        if (seenByRole[role].has(key)) continue;
        seenByRole[role].add(key);
        roles[role].push(option);
      }
    }
    for (const role of Object.keys(roles) as OmniComponentRole[]) {
      roles[role].sort(compareOmniComponentOptions);
    }
    return roles;
  }, [allModels]);

  const omniCustomToolTargetOptions = useMemo<Record<CustomOmniToolTargetType, OmniComponentOption[]>>(() => {
    const byId = new Map(allModels.map(model => [modelName(model).toLowerCase(), model] as const));
    const optionsFor = (targetType: CustomOmniToolTargetType): OmniComponentOption[] => configuredOmniToolTargetIds(customDraft, targetType).map(id => {
      const model = byId.get(id.toLowerCase());
      if (model) return omniComponentOptionFromModel(model);
      return {
        id,
        label: id,
        detail: 'configured in this collection',
        source: 'registered',
        downloaded: false,
        custom: false,
        recipe: '',
        labels: [],
      };
    });
    return {
      chat: optionsFor('chat'),
      vision: optionsFor('vision'),
      image: optionsFor('image'),
    };
  }, [allModels, customDraft.llmComponent, customDraft.visionComponent, customDraft.imageComponent]);

  const defaultCustomToolTarget = (targetType: CustomOmniToolTargetType): string => {
    const options = omniCustomToolTargetOptions[targetType];
    if (targetType === 'vision' && customDraft.visionComponent) return customDraft.visionComponent;
    if (targetType === 'image' && customDraft.imageComponent) return customDraft.imageComponent;
    if (targetType === 'chat' && customDraft.llmComponent) return customDraft.llmComponent;
    return options[0]?.id || '';
  };

  const addOmniCustomTool = (template: OmniCustomToolTemplate = 'generic') => {
    const targetType = targetTypeForOmniToolTemplate(template);
    const next = createOmniCustomToolDraft(customDraft.omniCustomTools, template, defaultCustomToolTarget(targetType));
    handleCustomDraftChange({ omniCustomTools: [...customDraft.omniCustomTools, next] });
  };

  const addCoderReviewerPair = () => {
    const targetModel = defaultCustomToolTarget('chat');
    const coder = createOmniCustomToolDraft(customDraft.omniCustomTools, 'coder', targetModel);
    const reviewer = createOmniCustomToolDraft([...customDraft.omniCustomTools, coder], 'reviewer', targetModel);
    handleCustomDraftChange({ omniCustomTools: [...customDraft.omniCustomTools, coder, reviewer] });
  };

  const changeOmniCustomToolTargetType = (tool: OmniCustomToolDraft, targetType: CustomOmniToolTargetType) => {
    const knownDefaults = new Set([
      DEFAULT_CUSTOM_LLM_TOOL_PARAMETERS_JSON,
      DEFAULT_CUSTOM_VISION_TOOL_PARAMETERS_JSON,
      DEFAULT_CUSTOM_IMAGE_TOOL_PARAMETERS_JSON,
    ]);
    const targetOptions = omniCustomToolTargetOptions[targetType];
    const currentTargetIsCompatible = targetOptions.some(option => option.id.toLowerCase() === tool.targetModel.trim().toLowerCase());
    updateOmniCustomTool(tool.id, {
      targetType,
      targetModel: currentTargetIsCompatible ? tool.targetModel : defaultCustomToolTarget(targetType),
      parametersJson: !tool.parametersJson.trim() || knownDefaults.has(tool.parametersJson)
        ? defaultOmniToolParametersJson(targetType)
        : tool.parametersJson,
    });
  };

  const updateOmniCustomTool = (id: string, patch: Partial<OmniCustomToolDraft>) => {
    handleCustomDraftChange({
      omniCustomTools: customDraft.omniCustomTools.map(tool => tool.id === id ? { ...tool, ...patch } : tool),
    });
  };

  const removeOmniCustomTool = (id: string) => {
    handleCustomDraftChange({ omniCustomTools: customDraft.omniCustomTools.filter(tool => tool.id !== id) });
  };

  const displayLoadedModels = useMemo(
    () => withVirtualLoadedCollections(loadedModels, allModels),
    [loadedModels, allModels]
  );

  const loadedNames = useMemo(
    () => new Set(displayLoadedModels.map(m => m.model_name)),
    [displayLoadedModels]
  );

  // Local pull callbacks are lost when the user leaves/re-enters the Models
  // view, while the server-backed store keeps tracking the active download.
  const effectivePulling = useMemo(() => {
    const next = { ...pulling };
    downloadItems.forEach(item => {
      if (item.downloadType !== 'model' || !activeDownloadForModel(downloadItems, item.modelName)) return;
      if (next[item.modelName] === undefined) next[item.modelName] = item.percent;
    });
    return next;
  }, [downloadItems, pulling]);

  const pinnedNameSet = useMemo(() => new Set(pinnedModels.map(name => name.toLowerCase())), [pinnedModels]);
  const favoriteNameSet = useMemo(() => new Set(favoriteModels.map(name => name.toLowerCase())), [favoriteModels]);

  const modelSyncBusy = isModelSyncRunning(modelSync);
  const modelSyncProgress = modelSync.active?.progress;
  const modelSyncError = modelSync.error || modelSyncFailureText(modelSync.result);
  const handleUpdateAllModels = useCallback(() => { void modelSyncStore.startSync(); }, []);
  const handleUpdateModel = useCallback((model: ModelInfo) => {
    void modelSyncStore.startSync([modelName(model)]);
  }, []);

  const localRegistryRefs = useMemo(() => {
    const refs = new Set<string>();
    for (const model of allModels) {
      refs.add(modelName(model).toLowerCase());
      const checkpoint = String((model as any).checkpoint || '').split(':')[0].trim().toLowerCase();
      if (checkpoint) refs.add(checkpoint);
      const mainCheckpoint = String((model as any).checkpoints?.main || '').split(':')[0].trim().toLowerCase();
      if (mainCheckpoint) refs.add(mainCheckpoint);
    }
    return refs;
  }, [allModels]);

  const filterRemoteResults = useCallback((provider: ModelRegistryProvider, results: HFModelResult[]) => {
    if (!providerEnabled[provider] || searchQuery.trim().length < 2 || primaryFilter !== 'all') return [];
    const strataBackends = systemRecipeEntries(systemInfo)?.flatMap(
      ([recipe, raw]) => recipe === 'strata' ? visibleBackendEntries(raw).map(([backend]) => backend) : []) || [];
    return results.filter(result => {
      const key = providerKey(provider, result.id);
      const variants = remoteVariants[key];
      if (provider === 'huggingface'
        && Object.prototype.hasOwnProperty.call(hfDetectedRecipes, key)
        && !isCompatibleHuggingFaceRecipe(hfDetectedRecipes[key])) return false;
      const info = remoteResultAsModelInfo(result, variants);
      if (!modelMatchesTasks(info, taskFilters)) return false;
      const strataMatch = variants?.recipe === 'llamacpp'
        && variants.variants.some(variant => !variant.sharded && isStrataGguf(variant.primary_file, allModels, strataBackends))
        && modelMatchesBackends({ ...info, recipe: 'strata' }, backendFilters);
      if (provider !== 'huggingface' && localRegistryRefs.has(result.id.toLowerCase())
        && !(backendFilters.has('strata') && strataMatch)) return false;
      if (!modelMatchesBackends(info, backendFilters) && !strataMatch) return false;
      if (!modelMatchesTags(info, tagFilters)) return false;
      return true;
    });
  }, [providerEnabled, searchQuery, primaryFilter, localRegistryRefs, remoteVariants, hfDetectedRecipes, taskFilters, backendFilters, tagFilters, systemInfo, allModels]);

  const filteredHfResults = useMemo(
    () => filterRemoteResults('huggingface', hfResults),
    [filterRemoteResults, hfResults],
  );
  const filteredModelScopeResults = useMemo(
    () => filterRemoteResults('modelscope', modelScopeResults),
    [filterRemoteResults, modelScopeResults],
  );

  // Rough check: does any local model match the current search query?
  // Used to decide whether to elevate the remote-provider zones (top, prominent)
  // or keep them inline at the bottom with an anchor bar.
  const hasLocalMatches = useMemo(() => {
    const q = searchQuery.trim().toLowerCase();
    if (q.length < 2) return true;
    return allModels.some(m => {
      const mName = modelName(m).toLowerCase();
      const disp = String(m.display_name || '').toLowerCase();
      const recipe = String((m as any).recipe || '').toLowerCase();
      const labels = (m.labels || []).join(' ').toLowerCase();
      return `${mName} ${disp} ${recipe} ${labels} ${modelCheckpoint(m).toLowerCase()}`.includes(q);
    });
  }, [allModels, searchQuery]);
  const selectedDetailModel = selectedDetailModelId
    ? (allModels.find(m => modelName(m) === selectedDetailModelId) ?? null)
    : null;
  const showCustomEditor = showCustomForm;

  useEffect(() => {
    const requested = openModelRequest?.modelName?.trim();
    if (!requested) return;
    const match = allModels.find(model => modelName(model).toLowerCase() === requested.toLowerCase());
    const id = match ? modelName(match) : requested;
    setSelectedDetailModelId(id);
    setSelectedRemoteModel(null);
    setMobileDetailOpen(true);
    setSearchQuery('');
    setTaskFilters(new Set());
    setPrimaryFilter('all');
    setBackendFilters(new Set());
    setTagFilters(new Set());
    if (showCustomForm) closeCustomForm();
    if (showRouterEditor) closeRouterEditor();
  }, [allModels, openModelRequest?.modelName, openModelRequest?.nonce]);

  const handlePrimaryFilterChange = (next: PrimaryFilter) => {
    setPrimaryFilter(next);
    mobileRail.close();
    closeCustomForm();
  };


  /* One row per results list is the list's tab stop. Keying it off selection alone
     would leave a freshly returned list unreachable by Tab, since nothing is
     selected until the user picks something — so the first result stands in. */
  const remoteRovingId = (provider: ModelRegistryProvider, results: HFModelResult[]) => {
    const selected = selectedRemoteProvider === provider
      && results.some(item => item.id === selectedRemoteModel?.id)
      ? selectedRemoteModel?.id
      : null;
    return selected ?? results[0]?.id ?? null;
  };

  const renderRemoteRow = (provider: ModelRegistryProvider, result: HFModelResult, rovingId: string | null) => {
    const key = providerKey(provider, result.id);
    const variants = remoteVariants[key];
    const remotePull = activeRemotePull(provider, result.id, variants);
    const pullPercent = remotePull?.percent;
    const isPulling = pullPercent !== undefined;
    const recipeBadge = variants ? (RECIPE_BADGES[variants.recipe] || variants.recipe) : '';
    const isSelected = selectedRemoteModel?.id === result.id && selectedRemoteProvider === provider;

    // Provider identity stays on the zone header, so the row spends its lead
    // slot on modality — the same question the built-in catalog answers there.
    // Going through ModelInfo derives the capability evidence once and then
    // reads it back the same way the built-in catalog rows do.
    const remoteInfo = remoteResultAsModelInfo(result, variants);
    const primaryCapability = capabilityFromModelInfo(remoteInfo);
    const secondaryTags = modelCapabilityTags(remoteInfo)
      .filter(tag => tag !== (primaryCapability as string));
    const reach = `${formatDownloads(result.downloads)} ↓ · ${formatDownloads(result.likes)} ♥`;

    const handleSelect = () => {
      setSelectedRemoteModel(result);
      setSelectedRemoteProvider(provider);
      setSelectedDetailModelId(null);
      setMobileDetailOpen(true);
    };

    const handleCopy = async () => {
      try {
        await copyTextToClipboard(result.id);
        setCopiedRemoteKey(key);
        window.setTimeout(() => setCopiedRemoteKey(current => (current === key ? null : current)), 1200);
      } catch {
        setCopiedRemoteKey(null);
      }
    };

    return (
      <WorkspaceListRow
        key={key}
        rowId={result.id}
        capability={primaryCapability}
        title={result.id}
        meta={reach}
        glyphs={secondaryTags.map(capabilityTagIconTarget)}
        anchor={recipeBadge || undefined}
        status={isPulling ? 'busy' : undefined}
        statusText={isPulling ? `Downloading ${pullPercent.toFixed(0)}%` : undefined}
        statusLabel={isPulling ? `Downloading ${result.id}` : undefined}
        progress={isPulling ? pullPercent : undefined}
        selected={isSelected}
        tabIndex={rovingId === result.id ? 0 : -1}
        ariaLabel={`${result.id}, ${formatDownloads(result.downloads)} downloads, ${formatDownloads(result.likes)} likes${recipeBadge ? `, ${recipeBadge}` : ''}${isPulling ? `, downloading ${pullPercent.toFixed(0)}%` : ', not downloaded'}`}
        onClick={handleSelect}
        action={isPulling
          ? {
            icon: 'x',
            label: `Cancel download of ${result.id}`,
            onClick: () => { void handleCancelRemotePull(provider, result.id); },
            // Cancelling a download in flight must stay reachable without hover.
            latched: true,
          }
          : {
            icon: copiedRemoteKey === key ? 'check' : 'copy',
            label: copiedRemoteKey === key ? 'Copied' : `Copy repository name: ${result.id}`,
            onClick: () => { void handleCopy(); },
          }}
      />
    );
  };

  /* ── Stats ───────────────────────────────────────────────── */
  const searchActive = searchQuery.trim().length >= 2;
  const hasHuggingFaceActivity = searchActive && primaryFilter === 'all' && providerEnabled.huggingface;
  const hasModelScopeActivity = searchActive && primaryFilter === 'all' && providerEnabled.modelscope;
  const hasRemoteActivity = hasHuggingFaceActivity || hasModelScopeActivity;
  const providerCounts: Record<ModelRegistryProvider, number> = {
    huggingface: hasHuggingFaceActivity ? filteredHfResults.length : 0,
    modelscope: hasModelScopeActivity ? filteredModelScopeResults.length : 0,
  };
  const isCustomOmniCollectionDraft = customDraft.capability === 'omni' && customDraft.omniSource === 'collection';
  const customFormTitle = customDraft.variantSource ? t('Add engine variant') : editingCustomModelName ? 'Edit Omni collection' : (isCustomOmniCollectionDraft ? 'Custom Omni collection' : 'Custom model');
  const customRecipeOptions = recipeOptionsForDraft(customDraft.capability, customDraft.omniSource);
  const selectedCustomRecipe = customRecipeOptions.find(option => option.value === customDraft.recipe) || customRecipeOptions[0];
  const selectedCustomRecipeName = selectedCustomRecipe?.recipe || optionRecipe(customDraft.recipe);
  const imagePurpose = customImagePurpose(selectedCustomRecipeName, customDraft.labels.split(','));
  const isStandaloneUpscaler = imagePurpose === 'upscaling';
  const requiresTheNoiseCompanions = selectedCustomRecipeName === 'thenoise'
    && customDraft.capability === 'image' && !isStandaloneUpscaler;
  const missingTheNoiseCompanions = Boolean(customError?.startsWith('TheNoise requires a text encoder and VAE checkpoint'));
  const selectedCustomRecipeSuggestion: CustomRecipeSuggestion | undefined = isStandaloneUpscaler
    ? {
        checkpoint: selectedCustomRecipeName === 'sd-cpp'
          ? 'amd/realesrgan-x4plus:RealESRGAN_x4plus.pth'
          : 'mikkoph/upscalers:esrgan/4x-remacri.safetensors',
        note: 'Standalone pixel upscalers need only the main checkpoint.',
      }
    : CUSTOM_RECIPE_SUGGESTIONS[selectedCustomRecipeName];
  const primaryCheckpointPlaceholder = selectedCustomRecipeSuggestion?.checkpoint || t('org/model:Q4_K_M.gguf or /path/to/model.gguf');
  const companionFields = isCustomOmniCollectionDraft ? [] : companionCheckpointFields(
    selectedCustomRecipeName, customDraft.capability, systemInfo, isStandaloneUpscaler,
    customDraft.companionCheckpoints,
  );
  const updateImagePurpose = (purpose: CustomImagePurpose) => {
    const labels = customImageLabelsForPurpose(customDraft.labels.split(','), purpose);
    handleCustomDraftChange({ labels: labels.join(', ') });
  };
  const updateOmniComponent = (role: OmniComponentRole, value: string) => {
    if (role === 'llm') {
      const selectedInfo = allModels.find(m => modelName(m) === value);
      const plannerHasVision = !!selectedInfo && isOmniComponentEligible(selectedInfo, 'vision');
      const visionWasPlannerDefault = !customDraft.visionComponent || customDraft.visionComponent === customDraft.llmComponent;
      handleCustomDraftChange({
        llmComponent: value,
        ...(plannerHasVision && visionWasPlannerDefault ? { visionComponent: value } : {}),
        ...(!plannerHasVision && customDraft.visionComponent === customDraft.llmComponent ? { visionComponent: '' } : {}),
      });
      return;
    }
    if (role === 'image') {
      const selectedInfo = allModels.find(m => modelName(m) === value);
      const imageHasEdit = !!selectedInfo && isOmniComponentEligible(selectedInfo, 'edit');
      const editWasImageDefault = !customDraft.editComponent || customDraft.editComponent === customDraft.imageComponent;
      handleCustomDraftChange({
        imageComponent: value,
        ...(imageHasEdit && editWasImageDefault ? { editComponent: value } : {}),
        ...(!imageHasEdit && customDraft.editComponent === customDraft.imageComponent ? { editComponent: '' } : {}),
      });
      return;
    }
    handleCustomDraftChange({ [`${role}Component`]: value } as Partial<CustomModelDraftState>);
  };
  const searchHuggingFaceFromPicker = (query: string) => {
    setTaskFilters(new Set());
    setSearchQuery(query);
  };


  const toggleProvider = (provider: ModelRegistryProvider) => {
    setProviderEnabled(prev => ({ ...prev, [provider]: !prev[provider] }));
    if (selectedRemoteModel && selectedRemoteProvider === provider) {
      setSelectedRemoteModel(null);
      setMobileDetailOpen(false);
    }
  };

  const renderProviderZone = (provider: ModelRegistryProvider) => {
    const meta = PROVIDER_META[provider];
    const loading = provider === 'huggingface' ? hfLoading : modelScopeLoading;
    const error = provider === 'huggingface' ? hfError : modelScopeError;
    const results = provider === 'huggingface' ? filteredHfResults : filteredModelScopeResults;
    const enabled = providerEnabled[provider];
    if (!searchActive || !enabled) return null;
    const rovingId = remoteRovingId(provider, results);
    return (
      <section
        className={`zone zone--registry zone--${provider === 'huggingface' ? 'hf' : 'modelscope'}`}
        aria-label={`${meta.label} search results`}
        data-provider={provider}
      >
        <div className="zone__head">
          <span className={`zone__dot zone__dot--${provider === 'huggingface' ? 'hf' : 'modelscope'}`} aria-hidden="true" />
          <span className="zone__title">{meta.compactLabel}</span>
          {!loading && <span className="zone__count">{results.length}</span>}
          <span className="zone__rule" />
        </div>
        {loading ? (
          <div className="hf-zone__loading" role="status" aria-live="polite">
            <span className="hf-zone__spinner" aria-hidden="true" />
            <span>{t('Searching {provider}…', { provider: t(meta.label) })}</span>
          </div>
        ) : error ? (
          <div className="hf-zone__empty hf-zone__empty--error">
            <Icon name="alert" size={16} />
            <span>{t('{provider} search is unavailable: {error}', { provider: t(meta.label), error })}</span>
          </div>
        ) : results.length === 0 ? (
          <div className="hf-zone__empty">
            <Icon name="cloud-off" size={16} />
            <span>{t('No compatible {provider} models match the active filters.', { provider: t(meta.label) })}</span>
          </div>
        ) : (
          <WorkspaceList
            label={`${meta.label} results`}
            onRowActivate={id => {
              const match = results.find(item => item.id === id);
              if (!match) return;
              setSelectedRemoteModel(match);
              setSelectedRemoteProvider(provider);
              setSelectedDetailModelId(null);
              setMobileDetailOpen(true);
            }}
          >
            {results.map(result => renderRemoteRow(provider, result, rovingId))}
          </WorkspaceList>
        )}
      </section>
    );
  };

  const renderRegistryZones = () => !hasRemoteActivity ? null : (
    <div className="registry-zones" aria-label={t('Remote model search results')}>
      {renderProviderZone('huggingface')}
      {renderProviderZone('modelscope')}
    </div>
  );
  return (
    <div
      ref={panelResize.containerRef}
      className={`manager manager--detail workspace-three-panel${mobileDetailOpen ? ' manager--detail-mobile-open' : ''}${mobileRail.isOpen ? ' manager--nav-open' : ''}${navRailCollapsed ? ' workspace--rail-collapsed' : ''}`}
      style={panelResize.style}
    >
      {mobileRail.isOpen && <div className="workspace-mobile-rail-backdrop" onClick={mobileRail.close} aria-hidden="true" />}
      {(loadNotice || customJsonNotice) && (
        <div className={`manager__toast${loadNotice && !customJsonNotice ? ' manager__toast--sync' : ''}`}
          role="status" aria-live="polite" aria-atomic="true">
          {!customJsonNotice ? (
            <>
              <span className="manager__toast-message">{loadNotice}</span>
              <button type="button" className="manager__toast-dismiss" onClick={() => setLoadNotice(null)}
                aria-label={t('Dismiss notification')} title={t('Dismiss')}>
                <Icon name="x" size={14} aria-hidden="true" />
              </button>
            </>
          ) : customJsonNotice}
        </div>
      )}
      {(modelSyncBusy || modelSyncError) && (
        <div className="manager__toast manager__toast--sync" role={modelSyncError && !modelSyncBusy ? 'alert' : 'status'}>
          <span className="manager__toast-message">
            {modelSyncBusy ? (
              <>
                {t('Updating…')}
                {modelSyncProgress?.current_model && ` ${modelSyncProgress.current_model}`}
                {modelSyncProgress?.current_model && typeof modelSyncProgress.percent === 'number'
                  && ` (${modelSyncProgress.percent.toFixed(0)}%)`}
              </>
            ) : modelSyncError}
          </span>
          {!modelSyncBusy && (
            <>
              <button type="button" className="manager__toast-action" onClick={openServerLogs}>{t('View logs')}</button>
              <button type="button" className="manager__toast-dismiss" onClick={() => modelSyncStore.dismissResult()} aria-label={t('Dismiss notification')}>
                <Icon name="x" size={14} aria-hidden="true" />
              </button>
            </>
          )}
        </div>
      )}
      {externalModelDeleteNotice && (
        <div className="manager__toast manager__toast--external-model" role="status" aria-live="polite" aria-atomic="true">
          <span className="manager__toast-message">
            {t('{name} is managed in your external models folder. Delete it directly from that folder.', { name: externalModelDeleteNotice.displayName })}
          </span>
          <button
            type="button"
            className="manager__toast-dismiss"
            onClick={() => setExternalModelDeleteNotice(null)}
            aria-label={t('Dismiss notification')}
            title={t('Dismiss')}
          >
            <Icon name="x" size={14} aria-hidden="true" />
          </button>
        </div>
      )}
      <WorkspaceMobileMenuButton
        menuLabel={t('Open model filters')}
        panelId="model-nav-rail"
        expanded={mobileRail.isOpen}
        onClick={mobileRail.toggle}
        triggerRef={mobileRail.triggerRef}
      />

      <Modal
        isOpen={routerDeleteCandidate != null}
        onClose={() => {
          if (deletingRouterDefinition) return;
          setRouterDeleteCandidate(null);
          setRouterDeleteError(null);
        }}
        title={t('Delete router definition?')}
        maxWidth="480px"
      >
        <div className="inspect-modal-body">
          <p>{t('Delete {name}? This removes the saved router definition.', { name: routerDeleteCandidate?.display_name || modelName(routerDeleteCandidate) })}</p>
          {routerDeleteError && <div className="manager__inline-notice" role="alert">{routerDeleteError}</div>}
        </div>
        <div className="inspect-modal-footer">
          <WorkspaceActionButton appearance="secondary" disabled={deletingRouterDefinition} onClick={() => { setRouterDeleteCandidate(null); setRouterDeleteError(null); }}>{t('Cancel')}</WorkspaceActionButton>
          <WorkspaceActionButton appearance="danger" disabled={deletingRouterDefinition} onClick={() => { void confirmRouterDefinitionDelete(); }}>
            {deletingRouterDefinition ? t('Deleting…') : t('Delete router')}
          </WorkspaceActionButton>
        </div>
      </Modal>

      {/* Left rail: navigation / filter dimensions */}
      <ModelNavRail
        allModels={allModels}
        loadedNames={loadedNames}
        pinnedNames={pinnedNameSet}
        favoriteNames={favoriteNameSet}
        primaryFilter={primaryFilter}
        onPrimaryFilterChange={handlePrimaryFilterChange}
        taskFilters={taskFilters}
        onTaskFiltersChange={setTaskFilters}
        backendFilters={backendFilters}
        onBackendFiltersChange={setBackendFilters}
        tagFilters={tagFilters}
        onTagFiltersChange={setTagFilters}
        providerEnabled={providerEnabled}
        providerCounts={providerCounts}
        searchActive={searchActive}
        onToggleProvider={toggleProvider}
        storageInfo={storageInfo}
        collapsed={navRailCollapsed}
        onToggleCollapsed={() => setNavRailCollapsed(value => !value)}
        mobileOpen={mobileRail.isOpen}
        onMobileClose={mobileRail.close}
        railRef={mobileRail.panelRef}
      />

      {/* Middle panel: searchable model list; filtering lives in the left rail. */}
      <ModelListPanel
        allModels={allModels}
        engineVariants={variantGroups}
        loadedNames={loadedNames}
        pulling={pulling}
        downloadItems={downloadItems}
        selectedModelId={selectedDetailModelId}
        onSelectModel={(id) => {
          setSelectedDetailModelId(id);
          setSelectedRemoteModel(null);
          setMobileDetailOpen(true);
          if (showCustomForm) closeCustomForm();
          if (showRouterEditor) closeRouterEditor();
        }}
        searchQuery={searchQuery}
        onSearchChange={setSearchQuery}
        onlineSearchEnabled={providerEnabled.huggingface || providerEnabled.modelscope}
        taskFilters={taskFilters}
        primaryFilter={primaryFilter}
        backendFilters={backendFilters}
        tagFilters={tagFilters}
        searchInputRef={searchRef}
        onOpenRouter={() => openRouterEditor(selectedDetailModel)}
        onUpdateAllModels={handleUpdateAllModels}
        isUpdatingModels={modelSyncBusy}
        onOpenCustomModels={() => openCustomForm('model')}
        pinnedNames={pinnedNameSet}
        favoriteNames={favoriteNameSet}
        onToggleFavorite={toggleFavoriteModel}
        registryZoneTop={hasRemoteActivity && !hasLocalMatches ? renderRegistryZones() : undefined}
        registryZone={hasRemoteActivity && hasLocalMatches ? renderRegistryZones() : undefined}
        systemInfo={systemInfo}
      />

      <WorkspacePanelResizer label={t('Resize model list panel')} {...panelResize.resizerProps} />

      {/* Right panel: router editor, custom form, or model detail */}
      {showRouterEditor ? (
        <div className="manager__detail-form-panel manager__detail-form-panel--router">
          <Suspense
            fallback={
              <div className="view-loading" role="status">
                <span className="spinner" aria-hidden="true" />
              </div>
            }
          >
            <RouterEditorPanel
              models={allModels}
              initialModel={routerEditorModel}
              onRegister={handleRegisterRouter}
              onSaved={handleRouterSaved}
              onDeleted={handleDeleteRouterDefinition}
              onClose={closeRouterEditor}
            />
          </Suspense>
        </div>
      ) : showCustomEditor ? (
        <div className="manager__detail-form-panel">
          <WorkspaceDetailPanel
            className="custom-model-editor custom-model-form"
            ariaLabel={customFormTitle}
            leading={<Icon name="compose" size={20} aria-hidden="true" />}
            title={<h2 className="workspace-detail-panel__title custom-model-editor__title">{customFormTitle}</h2>}
            metadata={editingCustomModelName ? (
              <WorkspaceMetadataChip emphasis="medium">{t('Editing saved definition')}</WorkspaceMetadataChip>
            ) : undefined}
            description={<p>{customDraft.variantSource
              ? t('Review the checkpoint and choose an inference engine. Compatibility is not guaranteed.')
              : t('Register a model or collection that is not included in the Lemonade catalog.')}</p>}
            descriptionPlacement="identity"
            actions={(
              <WorkspaceActionGroup className="custom-model-editor__actions" label={`${customFormTitle} actions`}>
                <WorkspaceActionButton
                  appearance="primary"
                  icon="check"
                  type="submit"
                  form="custom-model-editor-form"
                  disabled={customRecipeOptions.length === 0}
                >
                  {t('Save')}
                </WorkspaceActionButton>
                <WorkspaceActionButton appearance="secondary" icon="x" onClick={closeCustomForm}>{t('Close')}</WorkspaceActionButton>
                <span className="workspace-action-group__spacer" />
                <WorkspaceActionButton appearance="quiet" icon="file" onClick={handleExportCustomModels}>{t('Export')}</WorkspaceActionButton>
                <WorkspaceActionButton appearance="quiet" icon="file-up" onClick={() => customJsonInputRef.current?.click()}>{t('Import')}</WorkspaceActionButton>
              </WorkspaceActionGroup>
            )}
          >
            <div className="custom-model-form__body">
            <div className="custom-model-form__toolbar">
              {editingCustomModelName ? (
                <span className="custom-model-form__editing-badge">{t('Editing saved collection')}</span>
              ) : (
                <div className="custom-model-form__mode-switch" role="group" aria-label={t('Custom model type')}>
                  <button
                    type="button"
                    className={!isCustomOmniCollectionDraft ? 'is-active' : ''}
                    aria-pressed={!isCustomOmniCollectionDraft}
                    onClick={() => openCustomForm('model')}
                  >
                    {t('Custom Model')}
                  </button>
                  <button
                    type="button"
                    className={isCustomOmniCollectionDraft ? 'is-active' : ''}
                    aria-pressed={isCustomOmniCollectionDraft}
                    onClick={() => openCustomForm('omni-collection')}
                  >
                    {t('Omni Collection')}
                  </button>
                </div>
              )}
            </div>
            <form id="custom-model-editor-form" className="custom-model-form__grid" onSubmit={handleSaveCustomModel}>
              <label className="custom-model-form__field">Name
                <input
                  className="input"
                  value={customDraft.displayName}
                  onChange={e => handleCustomDraftChange({ displayName: e.target.value })}
                  placeholder={isCustomOmniCollectionDraft ? 'My Omni collection' : 'My custom model'}
                />
              </label>
              <label className="custom-model-form__field">Extra labels
                <input className="input" value={customDraft.labels} onChange={e => handleCustomDraftChange({ labels: e.target.value })} placeholder={customDraft.capability === 'image' ? 'edit' : t('tool-calling, reasoning')} />
              </label>

              {!isCustomOmniCollectionDraft && (
                <>
                  {customDraft.variantSource && (
                    <label className="custom-model-form__field">{t('Model source')}
                      <select className="select" value={customDraft.variantSource}
                        onChange={e => handleCustomDraftChange({ variantSource: e.target.value as VariantSource })}>
                        <option value="huggingface">Hugging Face</option>
                        <option value="modelscope">ModelScope</option>
                        <option value="local_path">{t('Local path')}</option>
                      </select>
                    </label>
                  )}
                  <label className="custom-model-form__field">Capability
                    <select className="select" value={customDraft.capability} onChange={e => {
                      const nextCapability = e.target.value as CustomModelCapability;
                      handleCustomDraftChange({
                        capability: nextCapability,
                        omniSource: 'single',
                        recipe: defaultRecipeForCapability(nextCapability, 'single'),
                      });
                    }}>
                      {CUSTOM_CAPABILITIES.map(c => <option key={c.value} value={c.value}>{c.label}</option>)}
                    </select>
                  </label>
                  <label className="custom-model-form__field">Recipe/backend
                    <select className="select" value={selectedCustomRecipe?.value || ''} onChange={e => handleCustomDraftChange({ recipe: e.target.value })} disabled={customRecipeOptions.length === 0}>
                      {customRecipeOptions.length === 0
                        ? <option value="">{t('No compatible backend available')}</option>
                        : customRecipeOptions.map(option => <option key={option.value} value={option.value}>{option.label}</option>)}
                    </select>
                  </label>
                  {['sd-cpp', 'thenoise'].includes(selectedCustomRecipeName) && (
                    <label className="custom-model-form__field">{t('Model purpose')}
                      <select className="select" value={imagePurpose} onChange={e => updateImagePurpose(e.target.value as CustomImagePurpose)}>
                        <option value="image">{t('Image generation')}</option>
                        <option value="edit">{t('Image editing')}</option>
                        <option value="upscaling">{t('Standalone upscaling')}</option>
                      </select>
                    </label>
                  )}
                  <label className="custom-model-form__field custom-model-form__wide">Checkpoint, Hugging Face repo, or local path
                    {selectedCustomRecipeSuggestion && (
                      <InlineCheckpointExample
                        checkpoint={selectedCustomRecipeSuggestion.checkpoint}
                        note={selectedCustomRecipeSuggestion.note}
                      />
                    )}
                    <input
                      className="input"
                      value={customDraft.checkpoint}
                      onChange={e => handleCustomDraftChange({ checkpoint: e.target.value })}
                      placeholder={primaryCheckpointPlaceholder}
                    />
                  </label>
                  {companionFields.map(field => {
                    const { role, supported } = field;
                    const example = selectedCustomRecipeSuggestion?.extraCheckpoints?.find(item => item.key === role);
                    const label = role === 'mmproj' ? t('Vision projector (MMProj)')
                      : role === 'text_encoder' ? t('Text encoder checkpoint')
                      : role === 'vae' ? t('VAE checkpoint') : t('{role} checkpoint', { role });
                    const value = Object.prototype.hasOwnProperty.call(customDraft.companionCheckpoints, role)
                      ? customDraft.companionCheckpoints[role] : '';
                    const required = supported && (field.required || (requiresTheNoiseCompanions && ['text_encoder', 'vae'].includes(role)));
                    const invalid = !supported || (required && !value.trim() && (missingTheNoiseCompanions || Boolean(customError)));
                    const fallbackExample = role === 'mmproj' ? 'repo/model:mmproj-model-f16.gguf'
                      : role === 'text_encoder' ? 'repo/text-encoder:model.safetensors'
                      : role === 'vae' ? 'repo/vae:model.safetensors' : undefined;
                    const exampleCheckpoint = example?.checkpoint || fallbackExample;
                    return (
                      <label key={role} data-checkpoint-role={role}
                        className={`custom-model-form__field${role === 'mmproj' ? ' custom-model-form__wide' : ''}`}>
                        {label} {required && `(${t('Required')})`}
                        {exampleCheckpoint && <InlineCheckpointExample checkpoint={exampleCheckpoint} note={example?.note} />}
                        <input
                          className="input"
                          value={value}
                          onChange={e => handleCustomDraftChange({ companionCheckpoints: { ...customDraft.companionCheckpoints, [role]: e.target.value } })}
                          placeholder={required ? t('Required') : t('Optional')}
                          aria-required={required}
                          aria-invalid={invalid}
                          aria-describedby={invalid && customError ? 'custom-model-editor-error' : undefined}
                        />
                        {!supported && <small>{t('Not supported by the selected recipe. Clear this field to omit it or choose another recipe.')}</small>}
                      </label>
                    );
                  })}
                </>
              )}

              {isCustomOmniCollectionDraft && (
                <>
                  <div className="custom-model-form__hint custom-model-form__wide">
                    {t('Choose the models that make up this collection. Only the planner LLM is required.')}
                  </div>
                  <OmniComponentPicker role="llm" value={customDraft.llmComponent} options={omniComponentOptions.llm} onChange={value => updateOmniComponent('llm', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />
                  <OmniComponentPicker role="vision" value={customDraft.visionComponent} options={omniComponentOptions.vision} onChange={value => updateOmniComponent('vision', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />
                  <OmniComponentPicker role="image" value={customDraft.imageComponent} options={omniComponentOptions.image} onChange={value => updateOmniComponent('image', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />
                  <OmniComponentPicker role="edit" value={customDraft.editComponent} options={omniComponentOptions.edit} onChange={value => updateOmniComponent('edit', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />
                  <OmniComponentPicker role="transcription" value={customDraft.transcriptionComponent} options={omniComponentOptions.transcription} onChange={value => updateOmniComponent('transcription', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />
                  <OmniComponentPicker role="speech" value={customDraft.speechComponent} options={omniComponentOptions.speech} onChange={value => updateOmniComponent('speech', value)} onHuggingFaceSearch={searchHuggingFaceFromPicker} />

                  <details className="custom-model-form__advanced custom-model-form__wide">
                    <summary>
                      <span>{t('Advanced settings')}</span>
                      <small>{t('System prompt and custom model tools')}</small>
                    </summary>
                    <div className="custom-model-form__advanced-body">
                      <label className="custom-model-form__field custom-model-form__wide custom-model-form__textarea-field">Omni tool system prompt
                        <textarea
                          className="textarea"
                          value={customDraft.omniSystemPrompt}
                          onChange={e => handleCustomDraftChange({ omniSystemPrompt: e.target.value })}
                          rows={8}
                          spellCheck={false}
                        />
                      </label>
                      <div className="custom-model-form__prompt-actions custom-model-form__wide">
                        <WorkspaceActionButton size="small" icon="rotate-ccw" onClick={() => handleCustomDraftChange({ omniSystemPrompt: DEFAULT_OMNI_SYSTEM_PROMPT_TEMPLATE })}>{t('Reset to default')}</WorkspaceActionButton>
                      </div>
                      <div className="custom-model-form__tools custom-model-form__wide">
                        <div className="custom-model-form__section-head">
                          <div>
                            <strong>{t('Custom model tools')}</strong>
                            <span>{t('Add an editable example, choose its endpoint, then select one of the models configured in this collection.')}</span>
                          </div>
                          <div className="custom-model-form__section-actions">
                            <WorkspaceActionButton size="small" icon="plus" onClick={() => addOmniCustomTool('generic')}>{t('LLM example')}</WorkspaceActionButton>
                            <WorkspaceActionButton size="small" icon="plus" onClick={() => addOmniCustomTool('vision')}>{t('Vision example')}</WorkspaceActionButton>
                            <WorkspaceActionButton size="small" icon="plus" onClick={() => addOmniCustomTool('image')}>{t('Image example')}</WorkspaceActionButton>
                            <WorkspaceActionButton size="small" icon="plus" onClick={addCoderReviewerPair}>{t('Coding pair')}</WorkspaceActionButton>
                          </div>
                        </div>
                        {customDraft.omniCustomTools.length === 0 ? (
                          <div className="custom-model-form__empty-tools">{t('No custom model tools configured. The buttons above insert working examples that you can rename and adapt.')}</div>
                        ) : customDraft.omniCustomTools.map((tool, index) => {
                          const targetOptions = omniCustomToolTargetOptions[tool.targetType];
                          const selectedTarget = targetOptions.find(option => option.id.toLowerCase() === tool.targetModel.trim().toLowerCase())?.id || '';
                          const promptDriven = tool.targetType === 'chat' || tool.targetType === 'vision';
                          return (
                            <div className="custom-model-form__tool-card" key={tool.id}>
                              <div className="custom-model-form__tool-card-head">
                                <div>
                                  <strong>Tool {index + 1}</strong>
                                  <small>Editable example · {tool.targetType === 'chat' ? 'Chat / LLM' : tool.targetType === 'vision' ? 'Vision' : 'Image generation'}</small>
                                </div>
                                <WorkspaceActionButton appearance="danger" size="small" icon="trash" onClick={() => removeOmniCustomTool(tool.id)}>{t('Remove')}</WorkspaceActionButton>
                              </div>
                              <label className="custom-model-form__field">Tool name
                                <input
                                  className="input"
                                  value={tool.name}
                                  onChange={e => updateOmniCustomTool(tool.id, { name: sanitizeOmniToolName(e.target.value) })}
                                  placeholder="ask_coder"
                                />
                              </label>
                              <label className="custom-model-form__field">Execution type
                                <select
                                  className="select"
                                  value={tool.targetType}
                                  onChange={e => changeOmniCustomToolTargetType(tool, e.target.value as CustomOmniToolTargetType)}
                                >
                                  <option value="chat">{t('Chat / LLM')}</option>
                                  <option value="vision">{t('Vision LLM')}</option>
                                  <option value="image">{t('Image generation')}</option>
                                </select>
                                <small>{t('Selects the Lemonade endpoint used for this model.')}</small>
                              </label>
                              <label className="custom-model-form__field custom-model-form__wide">Target model
                                <select
                                  className="select"
                                  value={selectedTarget}
                                  onChange={e => updateOmniCustomTool(tool.id, { targetModel: e.target.value })}
                                  disabled={targetOptions.length === 0}
                                >
                                  <option value="">{targetOptions.length ? 'Select a configured target' : 'Configure a compatible collection component first'}</option>
                                  {targetOptions.map(option => (
                                    <option key={option.id} value={option.id}>{option.label}</option>
                                  ))}
                                </select>
                                <small>{t('Only models configured in this Omni collection are available as targets.')}</small>
                              </label>
                              <label className="custom-model-form__field custom-model-form__wide">Description
                                <input
                                  className="input"
                                  value={tool.description}
                                  onChange={e => updateOmniCustomTool(tool.id, { description: e.target.value })}
                                  placeholder={t('When should the planner use this tool?')}
                                />
                              </label>
                              {promptDriven && (
                                <>
                                  <label className="custom-model-form__field custom-model-form__wide custom-model-form__textarea-field custom-model-form__textarea-field--compact">Target system prompt
                                    <textarea
                                      className="textarea"
                                      value={tool.systemPrompt}
                                      onChange={e => updateOmniCustomTool(tool.id, { systemPrompt: e.target.value })}
                                      rows={4}
                                      spellCheck={false}
                                    />
                                  </label>
                                  <label className="custom-model-form__field custom-model-form__wide custom-model-form__textarea-field custom-model-form__textarea-field--compact">Target user prompt template
                                    <textarea
                                      className="textarea"
                                      value={tool.promptTemplate}
                                      onChange={e => updateOmniCustomTool(tool.id, { promptTemplate: e.target.value })}
                                      rows={4}
                                      spellCheck={false}
                                    />
                                  </label>
                                </>
                              )}
                              <label className="custom-model-form__field custom-model-form__wide custom-model-form__textarea-field custom-model-form__textarea-field--compact">Tool argument schema JSON
                                <textarea
                                  className="textarea"
                                  value={tool.parametersJson}
                                  onChange={e => updateOmniCustomTool(tool.id, { parametersJson: e.target.value })}
                                  rows={5}
                                  spellCheck={false}
                                />
                                <small>{t('This editable schema tells the planner which arguments it may send.')}</small>
                              </label>
                              {promptDriven && (
                                <label className="custom-model-form__field">Max tokens
                                  <input
                                    className="input"
                                    value={tool.maxTokens}
                                    inputMode="numeric"
                                    onChange={e => updateOmniCustomTool(tool.id, { maxTokens: e.target.value.replace(/[^0-9]/g, '') })}
                                    placeholder={t('Optional')}
                                  />
                                </label>
                              )}
                            </div>
                          );
                        })}
                      </div>
                    </div>
                  </details>
                </>
              )}
              {customError && <div id="custom-model-editor-error" role="alert" className="custom-model-form__error"><Icon name="alert" size={14} /> {customError}</div>}
            </form>
            </div>
          <input
            ref={customJsonInputRef}
            className="hidden-file-input"
            type="file"
            accept="application/json,.json"
            onChange={e => { void handleImportCustomModels(e.target.files?.[0]); }}
          />
          </WorkspaceDetailPanel>
        </div>
      ) : (!selectedDetailModel && !selectedRemoteModel) ? (
        <div className="model-detail-panel workspace-detail-panel workspace-detail-panel--empty model-detail-panel--empty" aria-label={t('Model detail')}>
          <div className="model-detail-panel__placeholder">
            <Icon name="model" size={40} aria-hidden="true" />
            <p>{allModels.length === 0 ? t('Loading model catalog…') : t('No model selected')}</p>
            <p className="model-detail-panel__placeholder-sub">
              {allModels.length === 0
                ? t('Downloaded models appear first while the full Lemonade catalog finishes loading.')
                : t('Select a model from the list to view its details.')}
            </p>
          </div>
        </div>
      ) : (
        <Suspense fallback={<div className="view-loading" role="status"><span className="spinner" aria-hidden="true" /></div>}>
        <ModelDetailPanel
          key={connection}
          model={selectedDetailModel}
          models={allModels}
          engineVariants={selectedDetailModelId ? variantGroups.get(selectedDetailModelId) : undefined}
          onSelectEngineVariant={setSelectedDetailModelId}
          onAddEngineVariant={fullModelStateReady && selectedDetailModel && canAddEngineVariant(selectedDetailModel, systemInfo)
            && CUSTOM_CAPABILITIES.some(c => c.value === capabilityFromModelInfo(selectedDetailModel))
            ? openEngineVariantForm : undefined}
          loadedModel={selectedDetailModelId
            ? (displayLoadedModels.find(m => m.model_name === selectedDetailModelId) ?? null)
            : null}
          busyModels={busyModels}
          loadJob={loadJobs.get(selectedDetailModelId || '') ?? null}
          onCancelLoad={handleCancelLoad}
          pulling={effectivePulling}
          loadErrors={loadErrors}
          onLoad={handleLoad}
          onUnload={handleUnload}
          onReloadModel={handleReloadModel}
          onPull={handlePull}
          onUpdate={handleUpdateModel}
          isUpdating={modelSyncBusy}
          onPullAndLoad={handlePullAndLoad}
          onDelete={handleDelete}
          onCancelPull={handleCancelPull}
          serverDefaultCtxSize={serverDefaultCtxSize}
          isPinned={selectedDetailModelId ? pinnedNameSet.has(selectedDetailModelId.toLowerCase()) : false}
          onTogglePin={selectedDetailModelId && loadedModels.some(m => m.model_name.toLowerCase() === selectedDetailModelId.toLowerCase()) ? togglePinnedModel : undefined}
          isFavorite={selectedDetailModelId ? favoriteNameSet.has(selectedDetailModelId.toLowerCase()) : false}
          onToggleFavorite={toggleFavoriteModel}
          onEditCustomCollection={(model) => {
            if (String((model as any).recipe || '').toLowerCase() === ROUTER_RECIPE) openRouterEditor(model);
            else openCustomCollectionEditor(model);
          }}
          noModelsAvailable={allModels.length === 0}
          hfModel={selectedRemoteModel}
          hfProvider={selectedRemoteProvider}
          hfVariants={selectedRemoteModel ? remoteVariants[providerKey(selectedRemoteProvider, selectedRemoteModel.id)] : undefined}
          onFetchHfVariants={(modelId) => { void fetchRemoteVariants(selectedRemoteProvider, modelId); }}
          onHfPull={(modelId, variantName, recipe) => { void handleRemotePull(selectedRemoteProvider, modelId, variantName, recipe); }}
          pullingHf={selectedRemoteModel
            ? (() => {
              const pull = activeRemotePull(
                selectedRemoteProvider,
                selectedRemoteModel.id,
                remoteVariants[providerKey(selectedRemoteProvider, selectedRemoteModel.id)],
              );
              return pull ? { [selectedRemoteModel.id]: pull.percent } : {};
            })()
            : {}}
          onCancelHfPull={(modelId) => { void handleCancelRemotePull(selectedRemoteProvider, modelId); }}
          onBack={() => {
            setMobileDetailOpen(false);
            if (selectedDetailModelId) {
              requestAnimationFrame(() => {
                const sel = document.querySelector<HTMLElement>(`[data-model-id="${CSS.escape(selectedDetailModelId)}"]`);
                sel?.focus();
              });
            }
          }}
          onClose={() => { setSelectedDetailModelId(null); setSelectedRemoteModel(null); }}
        />
        </Suspense>
      )}
    </div>
  );
};

export default ModelManager;
