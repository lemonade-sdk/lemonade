/**
 * ModelDetailPanel — right-side detail view for the selected model.
 * Contains: header (title, metadata, primary actions) + tablist (README / Configuration / Files).
 *
 * Part of the master-detail layout introduced in #2355 Slice 1.
 */
import React, { useState, useEffect, useLayoutEffect, useMemo, useRef, useCallback } from 'react';
import MarkdownIt from 'markdown-it';
import DOMPurify from 'dompurify';
import type { ModelInfo, LoadedModel, ModelFileInfo, HFModelResult, ModelRegistryProvider, PullVariantsResult, CloudProviderRow, ModelOptions } from '../api';
import api, { friendlyErrorMessage } from '../api';
import { copyTextToClipboard } from '../clipboard';
import { isStrataGguf } from '../features/models/huggingFaceSearch';
import {
  recipeBackendOptionName,
  recipeConfigurableOptionNames,
  recipeOptionChoices,
  recipeOptionHint,
  recipeOptionIsArgs,
  recipeOptionIsBackend,
  recipeOptionIsBoolean,
  recipeOptionIsDevice,
  recipeOptionIsNumeric,
  recipeOptionLabel,
  recipeOptionRange,
} from '../features/backends/recipeMetadata';
import { own } from '../features/backends/backendSchema';
import { LEGACY_OPTIONS_NOTICE, catalogRecipe, serverRecipeDisplayName } from '../features/backends/catalogState';
import { builtinOptionErrors } from '../features/backends/builtinOptions';
import { useBackendCatalog } from '../hooks/useBackendCatalog';
import { SchemaModelOptions } from './SchemaModelOptions';
import { capabilityFromModelInfo, capabilityLabel, identityFromModelInfo, isOnDemandModelInfo } from '../modelCapabilities';
import {
  modelBaseTuningForModel,
  modelSupportsContextSize, sanitizeRecipeOptions,
  type RecipeOptions,
} from '../modelConfiguration';
import { Icon, CapabilityIcon } from './Icon';
import { modelIsCustom } from './ModelListPanel';
import { backendCompactLabel } from '../modelPresentation';
import {
  WorkspaceActionButton,
  WorkspaceActionGroup,
  WorkspaceActionLink,
  WorkspaceDetailPanel,
  WorkspaceMetadataChip,
} from './WorkspacePanels';
import { getCollectionComponents, isCollectionModel } from '../features/collections/collectionModels';
import { TTS_VOICES } from '../features/audio/ttsSettings';
import {
  argsMapToString,
  axisSamplerFields,
  buildArgsMap,
  composeSamplerArgs,
  detailSamplerFields,
  parseCustomArgs,
  samplerFieldsForRecipe,
  splitSamplerArgs,
} from '../samplerArgs';
import type { ArgFieldSpec } from '../samplerArgs';
import { storageKey } from '../storage';
import {
  describeRouterModelConnection,
  providerEndpointNeedsInsecureOptIn,
  validateProviderEndpoint,
} from '../features/router/routerConnections';
import { useI18n } from '../i18n';

/* ── Helpers (local copies to keep component self-contained) ──── */

function mdName(m: ModelInfo | null | undefined): string {
  if (!m) return '';
  return String((m as any).model_name ?? m.name ?? m.id ?? '').trim();
}

const CopyModelNameButton: React.FC<{ modelName: string }> = ({ modelName }) => {
  const { t } = useI18n();
  const [copied, setCopied] = useState(false);

  const handleClick = async () => {
    try {
      await copyTextToClipboard(modelName);
      setCopied(true);
      window.setTimeout(() => setCopied(false), 1200);
    } catch {
      setCopied(false);
    }
  };

  const label = copied ? t('Copied model name: {name}', { name: modelName }) : t('Copy model name: {name}', { name: modelName });
  return (
    <button
      type="button"
      className={`model-detail-panel__copy-name${copied ? ' model-detail-panel__copy-name--copied' : ''}`}
      onClick={handleClick}
      title={label}
      aria-label={label}
    >
      <Icon name={copied ? 'check' : 'copy'} size={12} aria-hidden="true" />
    </button>
  );
};

function isImageOnlyModel(model: ModelInfo | null | undefined): boolean {
  return model ? capabilityFromModelInfo(model) === 'image' : false;
}

function fmtSize(gb: number): string {
  if (!Number.isFinite(gb) || gb <= 0) return '';
  if (gb >= 1) return `${gb.toFixed(1)} GB`;
  if (gb >= 0.01) return `${(gb * 1000).toFixed(0)} MB`;
  return '< 1 MB';
}

function fmtDownloads(n: number): string {
  if (n >= 1_000_000) return `${(n / 1_000_000).toFixed(1)}M`;
  if (n >= 1_000) return `${(n / 1_000).toFixed(1)}K`;
  return String(n);
}

function recipeDisplayLabel(recipe: string): string {
  const n = String(recipe || '').toLowerCase();
  const fromServer = serverRecipeDisplayName(n);
  if (fromServer) return fromServer;
  switch (n) {
    case 'llamacpp': return 'llama.cpp';
    case 'strata': return 'Strata';
    case 'vllm': return 'vLLM';
    case 'sglang': return 'SGLang';
    case 'flm': return 'FastFlowLM';
    case 'ryzenai-llm': return 'RyzenAI';
    case 'sd-cpp': return 'Stable Diffusion';
    case 'thenoise': return 'TheNoise';
    case 'whispercpp': return 'Whisper';
    case 'moonshine': return 'Moonshine';
    case 'kokoro': return 'Kokoro TTS';
    case 'acestep': return 'ACE-Step';
    case 'thinksound': return 'ThinkSound';
    case 'openmoss': return 'OpenMOSS TTS';
    case 'trellis': return 'TRELLIS.2';
    case 'collection.omni': return 'Omni Collection';
    case 'collection.router': return 'Router';
    case 'collection': return 'Collection';
    default: return recipe || 'Unknown';
  }
}

function activeRecipeForModel(model: ModelInfo | null | undefined): string {
  if (!model) return '';
  const direct = String((model as any).recipe || '').trim().toLowerCase();
  if (direct) return direct;
  const recipes = Array.isArray((model as any).recipes) ? ((model as any).recipes as Record<string, unknown>[]) : [];
  const first = recipes[0];
  return String(first?.recipe || first?.name || first?.id || '').trim().toLowerCase();
}

function recipesForDisplay(model: ModelInfo | null | undefined): string[] {
  if (!model) return [];
  const out: string[] = [];
  const active = activeRecipeForModel(model);
  if (active) out.push(active);
  const recipes = Array.isArray((model as any).recipes) ? ((model as any).recipes as Record<string, unknown>[]) : [];
  for (const recipe of recipes) {
    const name = String(recipe.recipe || recipe.name || recipe.id || '').trim().toLowerCase();
    if (name && !out.includes(name)) out.push(name);
  }
  return out;
}

interface VoiceOption {
  id: string;
  label: string;
}

function voiceOptionsFromValue(value: unknown): VoiceOption[] {
  const isArray = Array.isArray(value);
  const rawEntries: Array<[string, unknown]> = isArray
    ? value.map((item, index) => [String(index), item])
    : value && typeof value === 'object'
      ? Object.entries(value as Record<string, unknown>)
      : [];

  const options: VoiceOption[] = [];
  for (const [fallbackId, item] of rawEntries) {
    if (typeof item === 'string') {
      const text = item.trim();
      if (!text) continue;
      options.push(isArray ? { id: text, label: text } : { id: fallbackId, label: text });
      continue;
    }
    if (!item || typeof item !== 'object') continue;
    const entry = item as Record<string, unknown>;
    const id = String(entry.id ?? entry.value ?? entry.name ?? fallbackId).trim();
    if (!id) continue;
    const label = String(entry.label ?? entry.display_name ?? entry.name ?? id).trim() || id;
    options.push({ id, label });
  }
  return options;
}

function knownVoiceOptionsForModel(model: ModelInfo): VoiceOption[] {
  const modelRecord = model as Record<string, unknown>;
  const recipes = Array.isArray(model.recipes) ? model.recipes : [];
  const records = [
    modelRecord,
    modelRecord.recipe_options,
    modelRecord.options,
    modelRecord.tts,
    ...recipes,
  ].filter((value): value is Record<string, unknown> => !!value && typeof value === 'object' && !Array.isArray(value));

  const discovered: VoiceOption[] = [];
  for (const record of records) {
    for (const key of ['voices', 'available_voices', 'voice_options']) {
      discovered.push(...voiceOptionsFromValue(record[key]));
    }
  }

  if (discovered.length === 0 && recipesForDisplay(model).includes('kokoro')) {
    discovered.push(...TTS_VOICES);
  }

  const seen = new Set<string>();
  return discovered.filter(option => {
    const normalized = option.id.toLowerCase();
    if (!normalized || seen.has(normalized)) return false;
    seen.add(normalized);
    return true;
  });
}

function tuningValue(value: unknown): string {
  if (value === undefined || value === null || value === '') return 'auto';
  if (typeof value === 'boolean') return value ? 'true' : 'false';
  if (typeof value === 'number') return Number.isFinite(value) ? String(value) : 'auto';
  return String(value);
}

function optionalDisplayValue(value: unknown): string {
  const text = String(value ?? '').trim();
  return text && text.toLowerCase() !== 'unknown' ? text : '';
}

function fieldValue(value: unknown): string {
  if (value === undefined || value === null) return '';
  return String(value);
}

interface LoadSettingsDraft {
  ctxSize: string;
  recipe: Record<string, string>;
}

/** The form is what will load, so a field carries the value lemond resolved
    rather than the saved layer with the default hiding behind it. The exception
    is a field whose control already offers the resolved value as a labelled
    choice of its own: seeding those would select a value their option list
    deliberately omits, so the caller names them. */
function draftFromResolvedOptions(
  managedKeys: Array<keyof RecipeOptions>,
  saved: RecipeOptions,
  effective: RecipeOptions,
  offersResolvedValue: (key: keyof RecipeOptions) => boolean,
): LoadSettingsDraft {
  const recipe: Record<string, string> = {};
  for (const key of managedKeys) {
    const name = String(key);
    if (name === 'ctx_size') continue;
    recipe[name] = fieldValue((offersResolvedValue(key) ? saved : effective)[key]);
  }
  const ctxRaw = effective.ctx_size ?? saved.ctx_size;
  return {
    ctxSize: ctxRaw != null ? String(ctxRaw) : '-1',
    recipe,
  };
}

function parseNumberOrUndefined(value: string): number | undefined {
  if (!value.trim()) return undefined;
  const n = Number(value);
  return Number.isFinite(n) ? n : undefined;
}

/** Clearing a field leaves an empty string behind, which reads the same as an
    absent key to everything downstream. */
function draftFieldsEqual(
  keys: Array<keyof RecipeOptions>,
  left: Record<string, string>,
  right: Record<string, string>,
): boolean {
  return keys.every(key => (left[String(key)] || '') === (right[String(key)] || ''));
}

const TUNING_FIELD_LABELS: Partial<Record<keyof RecipeOptions, string>> = {
  ctx_size: 'Context size',
  parallel_requests: 'Parallel requests',
  strata_backend: 'Backend',
  strata_parallel: 'Parallel slots',
  strata_args: 'Additional backend CLI arguments',
  llamacpp_backend: 'Backend',
  llamacpp_device: 'Device',
  llamacpp_args: 'Additional backend CLI arguments',
  steps: 'Steps',
  cfg_scale: 'CFG scale',
  width: 'Width',
  height: 'Height',
  sampling_method: 'Sampling method',
  flow_shift: 'Flow shift',
  'sd-cpp_backend': 'Backend',
  sdcpp_args: 'Additional backend CLI arguments',
  whispercpp_backend: 'Backend',
  whispercpp_args: 'Additional backend CLI arguments',
  moonshine_backend: 'Backend',
  moonshine_args: 'Additional backend CLI arguments',
  acestep_backend: 'Backend',
  thinksound_backend: 'Backend',
  openmoss_backend: 'Backend',
  trellis_backend: 'Backend',
  vllm_backend: 'Backend',
  vllm_args: 'Additional backend CLI arguments',
  flm_args: 'Additional backend CLI arguments',
  voice: 'Voice',
  speed: 'Speed',
};

const TUNING_FIELD_HINTS: Partial<Record<keyof RecipeOptions, string>> = {
  ctx_size: 'Runtime context window for this exact model.',
  strata_args: 'Native Strata engine flags, applied on Load/Reload. Model paths, context and serving mode are managed by Lemonade.',
  llamacpp_backend: 'Backend for this model recipe. Switching back restores the last draft args for that backend in this browser session.',
  vllm_backend: 'Backend for this model recipe. Switching back restores the last draft args for that backend in this browser session.',
  whispercpp_backend: 'Backend for this model recipe. Switching back restores the last draft args for that backend in this browser session.',
  moonshine_backend: 'Backend for this model recipe. Switching back restores the last draft args for that backend in this browser session.',
  acestep_backend: 'ACE-Step accelerator backend for music generation.',
  thinksound_backend: 'ThinkSound accelerator backend for sound-effect generation.',
  openmoss_backend: 'OpenMOSS accelerator backend for speech generation.',
  trellis_backend: 'TRELLIS accelerator backend for 3D reconstruction.',
  'sd-cpp_backend': 'Stable Diffusion accelerator backend for this image model. Switching back restores the last draft args for that backend in this browser session.',
  llamacpp_device: 'Optional device selector for the selected backend.',
  thenoise_device: 'Select the GPU for TheNoise; CUDA device numbers refer to the NVIDIA GPU list.',
  'sd-cpp_device': 'Select the GPU for sd.cpp. CUDA selection uses GPU UUIDs to avoid index mismatches.',
  acestep_device: 'Choose the ROCm or CUDA GPU for ACE-Step; auto uses the backend default.',
  trellis_device: 'Choose the ROCm or CUDA GPU for TRELLIS; auto uses the backend default.',
  thinksound_device: 'Choose the ROCm or CUDA GPU for ThinkSound; auto uses the backend default.',
  openmoss_device: 'Choose the ROCm or CUDA GPU for OpenMOSS; auto uses the backend default.',
  llamacpp_args: 'CLI-style flags for llama-server, applied on Load/Reload. E.g. --gpu-layers 35 --threads 8 --batch-size 512. See llama-server --help for all options.',
  sdcpp_args: 'Raw backend args for this image model only.',
  whispercpp_args: 'Raw backend args for this transcription model only.',
  moonshine_args: 'Raw backend args for this transcription model only.',
  vllm_args: 'Raw backend args for this model only.',
  flm_args: 'Raw backend args for this model only.',
};

// Option names come from the server, so a lookup must not reach Object.prototype.
Object.setPrototypeOf(TUNING_FIELD_LABELS, null);
Object.setPrototypeOf(TUNING_FIELD_HINTS, null);

function formatContextSize(value: number): string {
  if (!Number.isFinite(value) || value <= 0) return 'auto';
  if (value >= 1024 && value % 1024 === 0) return `${Math.round(value / 1024)}K`;
  return value.toLocaleString();
}

function tuningKeysForModel(
  model: ModelInfo,
  info: SystemInfoLike,
): Array<keyof RecipeOptions> {
  const recipe = activeRecipeForModel(model);
  const keys = recipeConfigurableOptionNames(info, recipe)
    .map(key => key as keyof RecipeOptions);

  // voice/speed are model sampling fields rather than backend descriptor
  // options, so keep this small non-recipe-specific residue for TTS models.
  if (capabilityFromModelInfo(model) === 'tts') {
    if (!keys.includes('voice')) keys.push('voice');
    if (!keys.includes('speed')) keys.push('speed');
  }

  return keys.filter(key => key !== 'ctx_size' && key !== 'merge_args' && key !== 'mmproj_enabled');
}

type SystemInfoLike = Record<string, unknown> | null | undefined;

function systemRecipes(info: SystemInfoLike): Record<string, any> | null {
  const recipes = (info as any)?.recipes;
  return recipes && typeof recipes === 'object' && !Array.isArray(recipes) ? recipes as Record<string, any> : null;
}

function backendMapForRecipe(info: SystemInfoLike, recipe: string): Record<string, any> | null {
  const recipeInfo = own(systemRecipes(info) ?? undefined, recipe);
  const backends = recipeInfo?.backends;
  return backends && typeof backends === 'object' && !Array.isArray(backends) ? backends as Record<string, any> : null;
}

function backendState(info: unknown): string {
  return String((info as any)?.state || '').trim().toLowerCase();
}

function backendIsSelectable(recipe: string, backend: string, info: unknown): boolean {
  if (!backend || backendState(info) === 'unsupported') return false;
  // llama.cpp has no NPU backend; FLM/RyzenAI own the NPU paths.
  if (recipe === 'llamacpp' && backend.toLowerCase().includes('npu')) return false;
  return true;
}

function recipeDefaultBackend(info: SystemInfoLike, recipe: string): string {
  return optionalDisplayValue(own(systemRecipes(info) ?? undefined, recipe)?.default_backend);
}

function backendOptionsForKey(key: keyof RecipeOptions, current: string | undefined, model: ModelInfo, info: SystemInfoLike): string[] {
  const recipe = activeRecipeForModel(model);
  const fromServer = Object.entries(backendMapForRecipe(info, recipe) || {})
    .filter(([backend, backendInfo]) => backendIsSelectable(recipe, backend, backendInfo) && backendMatchesDetectedHardware(backend, info))
    .filter(([backend]) => !model.supported_backends || model.supported_backends.includes(backend))
    .map(([backend]) => backend);
  const normalizedCurrent = optionalDisplayValue(current);
  const base = fromServer.length ? ['auto', ...fromServer] : [normalizedCurrent || 'auto'];
  const options = normalizedCurrent && !base.includes(normalizedCurrent) ? [normalizedCurrent, ...base] : base;
  return Array.from(new Set(options.filter(Boolean)));
}

function activeBackendValue(key: keyof RecipeOptions, baseValue: unknown, model: ModelInfo, info: SystemInfoLike): string {
  const fromModel = optionalDisplayValue(baseValue);
  if (fromModel) return fromModel;
  const recipe = activeRecipeForModel(model);
  return recipeDefaultBackend(info, recipe) || 'auto';
}

function availableDeviceCounts(info: SystemInfoLike): { nvidia: number; amd: number; metal: boolean; npu: boolean; cpu: boolean } {
  const devices = (info as any)?.devices || {};
  const asList = (value: unknown): any[] => Array.isArray(value) ? value : (value ? [value] : []);
  const available = (device: any) => device?.available !== false;
  const nvidia = asList(devices.nvidia_gpu).filter(available).length;
  const amd = [...asList(devices.amd_gpu), ...asList(devices.amd_dgpu), ...asList(devices.amd_igpu)].filter(available).length;
  return {
    nvidia,
    amd,
    metal: !!devices.metal && available(devices.metal),
    npu: !!(devices.amd_npu || devices.npu) && available(devices.amd_npu || devices.npu),
    cpu: devices.cpu?.available !== false,
  };
}
function backendMatchesDetectedHardware(backend: string, info: SystemInfoLike): boolean {
  if (!(info as any)?.devices) return true;
  const b = backend.toLowerCase();
  const devices = availableDeviceCounts(info);
  if (b.includes('metal')) return devices.metal;
  if (b.includes('npu') || b.includes('ryzenai')) return devices.npu;
  if (b.includes('cuda') || b.includes('nvidia')) return devices.nvidia > 0;
  if (b.includes('rocm')) return devices.amd > 0;
  return true;
}


function indexed(prefix: string, count: number, fallbackCount = 1): string[] {
  const n = Math.max(count, fallbackCount);
  return Array.from({ length: n }, (_, i) => `${prefix}${i}`);
}

const SINGLE_GPU_RECIPES = ['thenoise', 'sd-cpp', 'acestep', 'trellis', 'thinksound', 'openmoss'];

function deviceBackendFor(recipe: string, selectedBackend: string, info: SystemInfoLike): string {
  const selected = selectedBackend.toLowerCase();
  return (selected === 'auto' || !selected) && SINGLE_GPU_RECIPES.includes(recipe)
    ? (recipeDefaultBackend(info, recipe) || selected)
    : selected;
}

interface RuntimeDevice { name: string; description: string }

/** Devices an installed build enumerated itself, in its runtime's own order. */
function runtimeDevicesFor(info: SystemInfoLike, recipe: string, backend: string): RuntimeDevice[] | null {
  const list = backendMapForRecipe(info, recipe)?.[backend]?.runtime_devices;
  return Array.isArray(list) ? list.filter((device: any) => typeof device?.name === 'string') : null;
}

interface GpuChoice {
  value: string;
  indexName: string;
  label: string;
}

const isGpuId = (value: string): boolean => /[-:]/.test(value);

/** Enough of a UUID to tell cards of one model apart; a PCI address is short already. */
function shortGpuId(id: string): string {
  return /^gpu-/i.test(id) ? id.slice(0, 12) : id;
}

/**
 * The GPUs a CUDA or ROCm backend can be pinned to. Each is saved under its stable
 * id (NVIDIA or ROCr uuid, else AMD pci_bus_id): unlike an index, an id still names
 * the same card after cards are added or removed, and names no card on another server.
 */
function gpuChoices(info: SystemInfoLike, kind: 'cuda' | 'rocm'): GpuChoice[] {
  const gpus: Array<{ index: number; name: string; id: string }> = [];
  if (kind === 'cuda') {
    const list = (info as any)?.devices?.nvidia_gpu;
    if (Array.isArray(list)) {
      list.forEach((gpu: any, ordinal: number) => {
        if (gpu?.available === false) return;
        const index = Number.isInteger(gpu?.index) && gpu.index >= 0 ? gpu.index : ordinal;
        gpus.push({ index, name: String(gpu?.name || ''), id: String(gpu?.uuid || '') });
      });
    }
  } else {
    for (const gpu of hipIndexedAmdGpus(info)) {
      gpus.push({ index: gpu.hip_index, name: gpu.name, id: gpu.uuid || gpu.pci_bus_id });
    }
  }
  const prefix = kind === 'cuda' ? 'CUDA' : 'ROCm';
  return gpus.map(gpu => {
    const shared = gpu.name && gpus.filter(other => other.name === gpu.name).length > 1;
    const detail = gpu.name ? ` (${gpu.name}${shared && gpu.id ? ` · ${shortGpuId(gpu.id)}` : ''})` : '';
    return {
      value: gpu.id || `${kind}${gpu.index}`,
      indexName: `${kind}${gpu.index}`,
      label: `${prefix}${gpu.index}${detail}`,
    };
  });
}

function gpuChoiceFor(value: string, info: SystemInfoLike): GpuChoice | undefined {
  const wanted = value.trim().toLowerCase();
  return [...gpuChoices(info, 'cuda'), ...gpuChoices(info, 'rocm')]
    .find(choice => choice.value.toLowerCase() === wanted || choice.indexName === wanted);
}

function matchingDeviceOption(value: string | undefined, options: readonly string[], info: SystemInfoLike): string | undefined {
  const wanted = (value || '').trim().toLowerCase();
  if (!wanted) return undefined;
  const direct = options.find(option => option.toLowerCase() === wanted);
  if (direct) return direct;
  const choice = gpuChoiceFor(wanted, info);
  return choice
    ? options.find(option => gpuChoiceFor(option, info)?.value === choice.value)
    : undefined;
}

function deviceOptionsForKey(key: keyof RecipeOptions, current: string | undefined, selectedBackend: string, model: ModelInfo, info: SystemInfoLike): string[] {
  const recipe = activeRecipeForModel(model);
  const singleGpuRecipe = SINGLE_GPU_RECIPES.includes(recipe);
  const backend = deviceBackendFor(recipe, selectedBackend, info);
  const runtimeDevices = runtimeDevicesFor(info, recipe, backend);
  const runtimeOptions = (prefix: string): string[] | null => runtimeDevices
    ? runtimeDevices.map(device => device.name.toLowerCase()).filter(name => name.startsWith(prefix))
      .map(name => gpuChoiceFor(name, info)?.value ?? name)
    : null;
  const devices = availableDeviceCounts(info);
  const cudaChoices = gpuChoices(info, 'cuda').map(choice => choice.value);
  const cudaOptions = cudaChoices.length ? cudaChoices : indexed('cuda', devices.nvidia, 1);
  let base: string[] = [];

  if (!backend || backend === 'auto') {
    base = ['cpu'];
    if (devices.nvidia > 0) base.push(...cudaOptions);
    if (devices.amd > 0) base.push(...indexed('vulkan', devices.amd, 0));
    if (devices.metal) base.push('metal');
    if (devices.npu && recipe !== 'llamacpp') base.push('npu0');
  } else if (backend.includes('cpu')) base = ['cpu'];
  else if (backend.includes('cuda')) base = cudaOptions;
  else if (backend.includes('vulkan')) base = runtimeOptions('vulkan') ?? indexed('vulkan', devices.amd + devices.nvidia, 1);
  else if (backend.includes('opencl')) base = indexed('opencl', devices.amd + devices.nvidia, 1);
  else if (backend.includes('rocm')) {
    const amdGpus = (info as any)?.devices?.amd_gpu;
    const count = Array.isArray(amdGpus) ? amdGpus.filter((gpu: any) => gpu?.available !== false).length : devices.amd;
    const hipOptions = gpuChoices(info, 'rocm').map(choice => choice.value);
    // Without HIP indices, SystemInfo's iGPU-first order may not be HIP's, so
    // several AMD GPUs cannot be told apart by position.
    base = runtimeOptions('rocm')
      ?? (hipOptions.length ? hipOptions
        : (recipe === 'sd-cpp' || count <= 1 ? indexed('rocm', count, 1) : []));
  }
  else if (backend.includes('metal') && devices.metal) base = ['metal'];
  else if (backend.includes('npu') && devices.npu && recipe !== 'llamacpp') base = ['npu0'];

  // An explicit 'auto' clears inherited per-model GPU selections.
  if (singleGpuRecipe) {
    base.unshift('auto');
    // Native GGML single-GPU engines share Vulkan visibility at process start.
    if (!['thenoise', 'sd-cpp'].includes(recipe)) {
      base = base.filter(device => device === 'auto' || isGpuId(device)
        || /^cuda\d+$/i.test(device) || /^rocm\d+$/i.test(device)
        || /^vulkan\d+$/i.test(device));
    }
  }
  const normalizedCurrent = optionalDisplayValue(current);
  const options = normalizedCurrent && !matchingDeviceOption(normalizedCurrent, base, info)
    ? [normalizedCurrent, ...base] : base;
  return Array.from(new Set(options.filter(Boolean)));
}

function deviceOptionLabel(option: string, info: SystemInfoLike, runtimeDevices?: RuntimeDevice[] | null,
  notOnServer = 'not on this server'): string {
  const choice = gpuChoiceFor(option, info);
  if (choice) return choice.label;

  const runtime = runtimeDevices?.find(device => device.name.toLowerCase() === option.toLowerCase());
  if (runtime) return runtime.description ? `${runtime.name} (${runtime.description})` : runtime.name;

  const rocm = /^rocm(\d+)$/i.exec(option);
  const amdGpus = (info as any)?.devices?.amd_gpu;
  if (rocm && Array.isArray(amdGpus) && gpuChoices(info, 'rocm').length === 0) {
    // Without HIP indices only a single GPU can be named: SystemInfo lists the iGPU
    // first, which may differ from HIP's order.
    const available = amdGpus.filter((gpu: any) => gpu?.available !== false);
    return available.length === 1 && Number(rocm[1]) === 0 && available[0]?.name
      ? `ROCm0 (${available[0].name})` : option;
  }
  // An id, or an index this server lists no GPU for, was saved against another
  // server or a card that has been removed. Show it as it is, marked.
  const kind = /^(cuda|rocm)\d+$/i.exec(option)?.[1]?.toLowerCase() as 'cuda' | 'rocm' | undefined;
  if (isGpuId(option) || (kind && gpuChoices(info, kind).length > 0)) return `${option} (${notOnServer})`;
  return option;
}

/** AMD GPUs lemond could place in HIP's own numbering, in that order. */
function hipIndexedAmdGpus(info: SystemInfoLike): Array<{ hip_index: number; name: string; uuid: string; pci_bus_id: string }> {
  const amdGpus = (info as any)?.devices?.amd_gpu;
  if (!Array.isArray(amdGpus)) return [];
  return amdGpus
    .filter((gpu: any) => gpu?.available !== false && Number.isInteger(gpu?.hip_index) && gpu.hip_index >= 0)
    .map((gpu: any) => ({
      hip_index: gpu.hip_index as number,
      name: String(gpu.name || ''),
      uuid: String(gpu.uuid || ''),
      pci_bus_id: String(gpu.pci_bus_id || ''),
    }))
    .sort((a, b) => a.hip_index - b.hip_index);
}

/** Regex: only attempt HF README fetch when the derived value looks like `owner/repo`. */
const HF_REPO_RE = /^[\w.-]+\/[\w.-]+$/;

/**
 * Derive the best-effort HF repo from model.checkpoint or model.checkpoints.main
 * (falling back to the first available checkpoint value).
 * Strips the variant/file suffix after `:`.
 * Returns null if no valid `owner/repo` can be derived.
 */
function deriveHFRepo(
  checkpoint: string | null | undefined,
  checkpoints: Record<string, string> | null | undefined,
): string | null {
  const candidates: (string | undefined)[] = [
    checkpoint ?? undefined,
    checkpoints?.main,
    ...(checkpoints ? Object.values(checkpoints) : []),
  ];
  for (const c of candidates) {
    if (!c) continue;
    const repo = c.split(':')[0].trim();
    if (HF_REPO_RE.test(repo)) return repo;
  }
  return null;
}

const REMOTE_PROVIDER_META: Record<ModelRegistryProvider, { label: string; url: (id: string) => string }> = {
  huggingface: { label: 'Hugging Face', url: id => `https://huggingface.co/${id}` },
  modelscope: { label: 'ModelScope', url: id => `https://modelscope.cn/models/${id}` },
};

const QUANT_RE = /(?:^|[-_.])((?:UD-)?(?:IQ|Q)\d+(?:_[A-Za-z0-9]+)*|BF16|F16|F32|FP8|MXFP4|INT4|INT8)(?=$|[-_.])/gi;

function quantFromVariant(variant: string): string | null {
  const value = variant.trim();
  if (!value) return null;
  const matches = [...value.matchAll(QUANT_RE)];
  if (matches.length > 0) return matches[matches.length - 1][1].toUpperCase();
  return /\.[a-z0-9]+$/i.test(value) ? null : value;
}

interface ModelSourceRef {
  provider: ModelRegistryProvider;
  providerLabel: string;
  repo: string;
  quant: string | null;
  url: string;
}

/** Where a model's weights come from: registry, `owner/repo`, and quant. */
function modelSourceRef(model: ModelInfo | null | undefined): ModelSourceRef | null {
  if (!model) return null;
  const checkpoints = (model as any).checkpoints as Record<string, string> | null ?? null;
  const candidates: Array<string | undefined> = [
    String((model as any).checkpoint || '') || undefined,
    checkpoints?.main,
    ...(checkpoints ? Object.values(checkpoints) : []),
  ];
  for (const candidate of candidates) {
    if (!candidate) continue;
    const separator = candidate.indexOf(':');
    const repo = (separator >= 0 ? candidate.slice(0, separator) : candidate).trim();
    if (!HF_REPO_RE.test(repo)) continue;
    const source = String((model as any).registry_source || (model as any).source || '').trim().toLowerCase();
    const provider: ModelRegistryProvider = source === 'modelscope' || source === 'ms' ? 'modelscope' : 'huggingface';
    const meta = REMOTE_PROVIDER_META[provider];
    return {
      provider,
      providerLabel: meta.label,
      repo,
      quant: separator >= 0 ? quantFromVariant(candidate.slice(separator + 1)) : null,
      url: meta.url(repo),
    };
  }
  return null;
}

/* ── Shared markdown-it instance for README rendering ─────────── */

// html:true is safe here because the rendered output is passed through the
// strict DOMPurify allowlist (README_PURIFY_CONFIG) below before injection.
// HF model READMEs commonly embed raw HTML (<div align="center">, <img>,
// tables, badges); with html:false markdown-it escapes those to literal text.
const readmeMd = new MarkdownIt({ html: true, linkify: true, typographer: true });

const README_PURIFY_CONFIG: DOMPurify.Config = {
  ALLOWED_TAGS: [
    'h1', 'h2', 'h3', 'h4', 'h5', 'h6', 'p', 'br', 'hr',
    'ul', 'ol', 'li', 'dl', 'dt', 'dd',
    'table', 'thead', 'tbody', 'tfoot', 'tr', 'th', 'td', 'caption', 'colgroup', 'col',
    'div', 'span', 'a', 'img', 'picture', 'source',
    'strong', 'em', 'b', 'i', 'u', 's', 'del', 'mark', 'code', 'pre',
    'sup', 'sub', 'kbd', 'samp', 'var',
    'blockquote', 'details', 'summary', 'figure', 'figcaption', 'abbr',
  ],
  ALLOWED_ATTR: ['class', 'href', 'target', 'rel', 'src', 'srcset', 'alt', 'title', 'width', 'height', 'align', 'colspan', 'rowspan', 'loading', 'decoding', 'hidden', 'aria-hidden', 'data-readme-asset-failed'],
};

/**
 * Strip a leading YAML frontmatter block from an HF README.
 * HF READMEs begin with metadata delimited by `---` ... `---`. With html:true
 * this would otherwise render as a stray <hr> plus dumped key/value text.
 * Defensive: only strips a well-formed leading block; never throws.
 */
function stripFrontmatter(source: string): string {
  if (typeof source !== 'string') return '';
  const leading = source.replace(/^\s+/, '');
  if (!leading.startsWith('---\n') && !leading.startsWith('---\r\n')) return source;
  const lines = leading.split('\n');
  // lines[0] is the opening '---'; find the next line that is exactly '---'.
  for (let i = 1; i < lines.length; i++) {
    if (lines[i].replace(/\r$/, '').trim() === '---') {
      return lines.slice(i + 1).join('\n');
    }
  }
  // No closing delimiter found: not a well-formed block, leave untouched.
  return source;
}

const readmeCache = new Map<string, string>();
const failedReadmeAssets = new Set<string>();

function isExternalReadmeUrl(value: string): boolean {
  return /^(?:[a-z][a-z\d+.-]*:|\/\/|#)/i.test(value);
}

function resolveHfReadmeUrl(repo: string, value: string, kind: 'asset' | 'link'): string {
  const trimmed = String(value || '').trim();
  if (!trimmed || isExternalReadmeUrl(trimmed)) return trimmed;
  // HF READMEs commonly use both `assets/foo.png` and `/assets/foo.png` for
  // repository-local files. A leading slash must therefore not resolve against
  // Lemonade's own web-server root.
  const repoRelative = trimmed.replace(/^\/+/, '');
  const base = kind === 'asset'
    ? `https://huggingface.co/${repo}/resolve/main/`
    : `https://huggingface.co/${repo}/blob/main/`;
  try { return new URL(repoRelative, base).toString(); } catch { return trimmed; }
}

function rewriteReadmeSrcset(repo: string, value: string): string {
  if (/^\s*data:/i.test(value)) return value;
  return String(value || '')
    .split(',')
    .map(candidate => {
      const trimmed = candidate.trim();
      if (!trimmed) return '';
      const match = trimmed.match(/^(\S+)(\s+.+)?$/);
      if (!match) return trimmed;
      const resolved = resolveHfReadmeUrl(repo, match[1], 'asset');
      if (failedReadmeAssets.has(resolved)) return '';
      return `${resolved}${match[2] || ''}`;
    })
    .filter(Boolean)
    .join(', ');
}

function renderHfReadmeHtml(source: string, repo: string): string {
  const sanitized = DOMPurify.sanitize(readmeMd.render(stripFrontmatter(source)), README_PURIFY_CONFIG);
  const parsed = new DOMParser().parseFromString(`<div id="readme-root">${sanitized}</div>`, 'text/html');
  const root = parsed.getElementById('readme-root');
  if (!root) return sanitized;

  root.querySelectorAll<HTMLImageElement>('img').forEach(image => {
    const rawSrc = image.getAttribute('src');
    let assetFailed = false;
    if (rawSrc) {
      const src = resolveHfReadmeUrl(repo, rawSrc, 'asset');
      assetFailed = failedReadmeAssets.has(src);
      if (assetFailed) {
        image.setAttribute('data-readme-asset-failed', 'true');
        image.classList.add('detail-readme__asset--failed');
        const fallback = parsed.createElement('span');
        fallback.className = 'detail-readme__asset-fallback';
        fallback.textContent = image.alt ? `Image unavailable: ${image.alt}` : 'README image unavailable';
        image.insertAdjacentElement('afterend', fallback);
      } else {
        image.setAttribute('src', src);
      }
    }
    const rawSrcset = image.getAttribute('srcset');
    if (rawSrcset && !assetFailed) {
      const srcset = rewriteReadmeSrcset(repo, rawSrcset);
      if (srcset) image.setAttribute('srcset', srcset);
      else image.removeAttribute('srcset');
    }
    image.setAttribute('loading', 'lazy');
    image.setAttribute('decoding', 'async');
  });

  root.querySelectorAll<HTMLSourceElement>('source').forEach(sourceNode => {
    const rawSrc = sourceNode.getAttribute('src');
    if (rawSrc) sourceNode.setAttribute('src', resolveHfReadmeUrl(repo, rawSrc, 'asset'));
    const rawSrcset = sourceNode.getAttribute('srcset');
    if (rawSrcset) {
      const srcset = rewriteReadmeSrcset(repo, rawSrcset);
      if (srcset) sourceNode.setAttribute('srcset', srcset);
      else sourceNode.removeAttribute('srcset');
    }
  });

  root.querySelectorAll<HTMLAnchorElement>('a[href]').forEach(anchor => {
    const rawHref = anchor.getAttribute('href');
    if (!rawHref) return;
    anchor.setAttribute('href', resolveHfReadmeUrl(repo, rawHref, 'link'));
    if (!rawHref.startsWith('#')) {
      anchor.setAttribute('target', '_blank');
      anchor.setAttribute('rel', 'noreferrer noopener');
    }
  });

  return DOMPurify.sanitize(root.innerHTML, README_PURIFY_CONFIG);
}

const ReadmeContent: React.FC<{ readme: string; hfRepo: string }> = ({ readme, hfRepo }) => {
  const ref = useRef<HTMLDivElement>(null);
  const html = useMemo(() => renderHfReadmeHtml(readme, hfRepo), [readme, hfRepo]);

  useEffect(() => {
    const node = ref.current;
    if (!node) return;
    const handleAssetError = (event: Event) => {
      const target = event.target;
      if (!(target instanceof HTMLImageElement)) return;
      if (target.dataset.readmeAssetFailed === 'true') return;
      const failedUrl = target.currentSrc || target.src || target.getAttribute('src') || '';
      if (failedUrl) failedReadmeAssets.add(failedUrl);
      target.dataset.readmeAssetFailed = 'true';
      target.classList.add('detail-readme__asset--failed');
      const fallback = document.createElement('span');
      fallback.className = 'detail-readme__asset-fallback';
      fallback.textContent = target.alt ? `Image unavailable: ${target.alt}` : 'README image unavailable';
      target.insertAdjacentElement('afterend', fallback);
    };
    node.addEventListener('error', handleAssetError, true);
    return () => node.removeEventListener('error', handleAssetError, true);
  }, [html]);

  return <div ref={ref} className="detail-tab-content detail-readme" dangerouslySetInnerHTML={{ __html: html }} />;
};

/* ── README tab ──────────────────────────────────────────────── */

const ModelReadmeTab: React.FC<{ model: ModelInfo | null | undefined; isActive: boolean }> = ({ model, isActive }) => {
  const { t } = useI18n();
  const checkpoint = model ? String((model as any).checkpoint || '') : '';
  const checkpoints = model ? ((model as any).checkpoints as Record<string, string> | null ?? null) : null;
  const hfRepo = deriveHFRepo(checkpoint || null, checkpoints);
  const readmeUrl = hfRepo ? `https://huggingface.co/${hfRepo}/raw/main/README.md` : null;

  const [readme, setReadme] = useState<string | null>(null);
  const [loading, setLoading] = useState(false);

  useEffect(() => {
    if (!isActive) return;
    if (!readmeUrl) { setReadme(''); return; }

    const cached = readmeCache.get(readmeUrl);
    if (cached !== undefined) { setReadme(cached); return; }

    let cancelled = false;
    setLoading(true);
    fetch(readmeUrl)
      .then(r => r.ok ? r.text() : null)
      .then(text => {
        if (cancelled) return;
        const content = text || '';
        readmeCache.set(readmeUrl, content);
        setReadme(content);
      })
      .catch(() => {
        if (!cancelled) { readmeCache.set(readmeUrl, ''); setReadme(''); }
      })
      .finally(() => { if (!cancelled) setLoading(false); });

    return () => { cancelled = true; };
  }, [readmeUrl, isActive]);

  if (loading) {
    return (
      <div className="detail-tab-content detail-readme detail-readme--loading" aria-live="polite" aria-busy="true">
        <span>{t('Loading README…')}</span>
      </div>
    );
  }

  if (!readme) {
    return (
      <div className="detail-tab-content detail-readme detail-readme--empty">
        <Icon name="book-open" size={32} aria-hidden="true" />
        <p>{t('README unavailable for this model.')}</p>
      </div>
    );
  }

  return <ReadmeContent readme={readme} hfRepo={hfRepo!} />;
};

/* ── HF README tab ────────────────────────────────────────────── */

const HfReadmeTab: React.FC<{ hfId: string; isActive: boolean }> = ({ hfId, isActive }) => {
  const { t } = useI18n();
  const readmeUrl = `https://huggingface.co/${hfId}/raw/main/README.md`;
  const [readme, setReadme] = useState<string | null>(null);
  const [loading, setLoading] = useState(false);

  useEffect(() => {
    if (!isActive) return;
    const cached = readmeCache.get(readmeUrl);
    if (cached !== undefined) { setReadme(cached); return; }
    let cancelled = false;
    setLoading(true);
    fetch(readmeUrl)
      .then(r => r.ok ? r.text() : null)
      .then(text => {
        if (cancelled) return;
        const content = text || '';
        readmeCache.set(readmeUrl, content);
        setReadme(content);
      })
      .catch(() => {
        if (!cancelled) { readmeCache.set(readmeUrl, ''); setReadme(''); }
      })
      .finally(() => { if (!cancelled) setLoading(false); });
    return () => { cancelled = true; };
  }, [readmeUrl, isActive]);

  if (loading) {
    return (
      <div className="detail-tab-content detail-readme detail-readme--loading" aria-live="polite" aria-busy="true">
        <span>{t('Loading README…')}</span>
      </div>
    );
  }
  if (!readme) {
    return (
      <div className="detail-tab-content detail-readme detail-readme--empty">
        <Icon name="book-open" size={32} aria-hidden="true" />
        <p>{t('README unavailable for this model.')}</p>
      </div>
    );
  }
  return <ReadmeContent readme={readme} hfRepo={hfId} />;
};

/* ── HF overview tab ──────────────────────────────────────────── */

const HfOverviewTab: React.FC<{
  hfModel: HFModelResult;
  hfVariants?: PullVariantsResult;
  recipeDraft: string;
  onRecipeChange: (recipe: string) => void;
  onHfPull?: (hfId: string, variantName: string, recipe: string) => void;
  isPulling: boolean;
  isActive: boolean;
}> = ({ hfModel, hfVariants, recipeDraft, onRecipeChange, onHfPull, isPulling, isActive }) => {
  const { t } = useI18n();
  const [selectedVariantName, setSelectedVariantName] = useState('');
  const strataBackends = Object.entries(backendMapForRecipe(api.systemInfoData, 'strata') || {})
    .filter(([, backend]) => backend.state !== 'unsupported').map(([backend]) => backend);
  const strataVariants = hfVariants?.recipe === 'llamacpp'
    ? hfVariants.variants.filter(v => !v.sharded && isStrataGguf(v.primary_file, api.allModels, strataBackends))
    : [];
  const canUseStrata = strataVariants.length > 0;
  const recipe = recipeDraft === 'strata' && canUseStrata ? 'strata' : hfVariants?.recipe || '';
  const variants = recipe === 'strata' ? strataVariants : hfVariants?.variants || [];
  const selectedVariant = variants.find(v => v.name === selectedVariantName) ?? variants[0];

  if (!isActive) return null;
  return (
    <div className="detail-tab-content hf-detail__overview">
      {hfVariants ? (
        <>
          {canUseStrata && (
            <label className="hf-detail__overview-section">
              <span className="hf-detail__overview-label">{t('Backend')}</span>
              <select value={recipe} disabled={isPulling} onChange={event => onRecipeChange(event.target.value)}>
                <option value="llamacpp">llama.cpp</option>
                <option value="strata">Strata</option>
              </select>
            </label>
          )}
          {recipe !== 'strata' && hfVariants.mmproj_files.length > 0 && (
            <div className="hf-detail__overview-section">
              <span className="hf-detail__overview-label">{t('Included components')}</span>
              <div className="hf-detail__overview-value">{t('Vision projector (MMProj)')}</div>
            </div>
          )}
          {variants.length > 0 ? (
            <div className="hf-detail__overview-section">
              <span className="hf-detail__overview-label">{t('Variants (select one)')}</span>
              {selectedVariant && (
                <div className="hf-detail__gguf-primary-action">
                  <WorkspaceActionButton
                    appearance="primary"
                    icon="download"
                    disabled={isPulling}
                    onClick={() => onHfPull?.(hfModel.id, selectedVariant.name, recipe)}
                    aria-label={t('Download {name} from {repo}', { name: selectedVariant.name, repo: hfModel.id })}
                  >
                    {t('Download {name}', { name: selectedVariant.name })}
                  </WorkspaceActionButton>
                </div>
              )}
              <div className="hf-detail__gguf-list" role="radiogroup" aria-label={`Variants for ${hfModel.id}`}>
                {variants.map(v => {
                  const isSelected = selectedVariant?.name === v.name;
                  return (
                    <button
                      key={v.name}
                      type="button"
                      role="radio"
                      aria-checked={isSelected}
                      className={`hf-detail__gguf-btn${isSelected ? ' hf-detail__gguf-btn--selected' : ''}`}
                      disabled={isPulling}
                      onClick={() => setSelectedVariantName(v.name)}
                    >
                      <span className="hf-detail__gguf-name">
                        {v.name}{v.sharded ? ' (sharded)' : ''}
                      </span>
                      <span className="hf-detail__gguf-size">{fmtBytes(v.size_bytes)}</span>
                    </button>
                  );
                })}
              </div>
            </div>
          ) : hfVariants.recipe !== 'llamacpp' ? (
            <div className="hf-detail__overview-section">
              <span className="hf-detail__overview-label">{t('Repository download')}</span>
              <div className="hf-detail__gguf-primary-action">
                <WorkspaceActionButton
                  appearance="primary"
                  icon="download"
                  disabled={isPulling}
                  onClick={() => onHfPull?.(hfModel.id, '', hfVariants.recipe)}
                  aria-label={t('Download {name}', { name: hfModel.id })}
                >
                  {t('Download model')}
                </WorkspaceActionButton>
              </div>
            </div>
          ) : (
            <div className="hf-detail__overview-section">
              <span className="hf-detail__overview-value hf-detail__overview-value--muted">{t('No downloadable variants found for this repository.')}</span>
            </div>
          )}
        </>
      ) : (
        <div className="hf-detail__overview-section">
          <span className="hf-detail__overview-value hf-detail__overview-value--muted">{t('Loading variant information…')}</span>
        </div>
      )}
    </div>
  );
};

/* ── HF detail view ───────────────────────────────────────────── */

type HfDetailTab = 'overview' | 'readme';

const HF_DETAIL_TABS: Array<{ id: HfDetailTab; label: string }> = [
  { id: 'overview', label: 'Overview' },
  { id: 'readme', label: 'README' },
];

const HfDetailView: React.FC<{
  hfModel: HFModelResult;
  provider: ModelRegistryProvider;
  hfVariants?: PullVariantsResult;
  onFetchHfVariants?: (hfId: string) => void;
  onHfPull?: (hfId: string, variantName: string, recipe: string) => void;
  pullingHf?: Record<string, number>;
  onCancelHfPull?: (hfId: string) => void;
  onBack?: () => void;
  onClose?: () => void;
}> = ({ hfModel, provider, hfVariants, onFetchHfVariants, onHfPull, pullingHf, onCancelHfPull, onBack, onClose }) => {
  const { t } = useI18n();
  const [activeTab, setActiveTab] = useState<HfDetailTab>('overview');
  const [recipeDraft, setRecipeDraft] = useState('');
  const tabRefs = useRef<Array<HTMLButtonElement | null>>([]);
  const panelHeadingRef = useRef<HTMLHeadingElement>(null);

  const repoName = hfModel.id;
  const providerMeta = REMOTE_PROVIDER_META[provider];
  const remoteDetailTabs = provider === 'huggingface' ? HF_DETAIL_TABS : HF_DETAIL_TABS.filter(tab => tab.id === 'overview');
  const pipelineTag = hfModel.pipeline_tag || '';
  const displayTags = (hfModel.tags || [])
    .filter(t => t !== 'gguf' && t !== 'transformers' && t !== 'pytorch' && t !== 'safetensors')
    .slice(0, 8);
  const isPulling = (pullingHf?.[hfModel.id]) !== undefined;
  const pullPct = pullingHf?.[hfModel.id] ?? 0;

  useEffect(() => {
    setActiveTab('overview');
    setRecipeDraft('');
    panelHeadingRef.current?.focus();
  }, [repoName]);

  useEffect(() => {
    if (!hfVariants && onFetchHfVariants) {
      onFetchHfVariants(hfModel.id);
    }
  }, [hfModel.id, hfVariants, onFetchHfVariants]);

  const handleTabKeyDown = (e: React.KeyboardEvent<HTMLButtonElement>, index: number) => {
    const count = remoteDetailTabs.length;
    let next = -1;
    if (e.key === 'ArrowRight') { e.preventDefault(); next = (index + 1) % count; }
    else if (e.key === 'ArrowLeft') { e.preventDefault(); next = (index - 1 + count) % count; }
    else if (e.key === 'Home') { e.preventDefault(); next = 0; }
    else if (e.key === 'End') { e.preventDefault(); next = count - 1; }
    if (next >= 0) {
      setActiveTab(remoteDetailTabs[next].id);
      tabRefs.current[next]?.focus();
    }
  };

  return (
    <WorkspaceDetailPanel
      className={`model-detail-panel model-detail-panel--hf model-detail-panel--${provider}`}
      ariaLabel={`${providerMeta.label} model: ${repoName}`}
      title={(
        <h2 className="workspace-detail-panel__title model-detail-panel__name" ref={panelHeadingRef} tabIndex={-1} id="detail-panel-heading">
          {repoName}
        </h2>
      )}
      metadata={(
        <>
          <WorkspaceMetadataChip emphasis="high" tone="accent" icon="cloud">{providerMeta.label}</WorkspaceMetadataChip>
          {pipelineTag && (
            <WorkspaceMetadataChip emphasis="medium" tone="accent" className="model-detail-panel__badge--pipeline">{pipelineTag}</WorkspaceMetadataChip>
          )}
          {hfVariants?.recipe && (
            <WorkspaceMetadataChip emphasis="medium">{recipeDisplayLabel(recipeDraft || hfVariants.recipe)}</WorkspaceMetadataChip>
          )}
          <WorkspaceMetadataChip emphasis="low">{fmtDownloads(hfModel.downloads)} downloads</WorkspaceMetadataChip>
          <WorkspaceMetadataChip emphasis="low">{fmtDownloads(hfModel.likes)} likes</WorkspaceMetadataChip>
          {hfModel.createdAt && (
            <WorkspaceMetadataChip emphasis="low">{new Date(hfModel.createdAt).toLocaleDateString()}</WorkspaceMetadataChip>
          )}
          {displayTags.map(tag => <WorkspaceMetadataChip key={tag} emphasis="low">{tag}</WorkspaceMetadataChip>)}
        </>
      )}
      actions={(
        <WorkspaceActionGroup className="model-detail-panel__actions" label={`Actions for ${repoName}`}>
          {isPulling && (
            <>
              <div className="row__progress">
                <div className="row__progress-bar">
                  <div className="row__progress-fill" style={{ width: `${pullPct}%` }} />
                </div>
                <span className="row__progress-text">{pullPct.toFixed(0)}%</span>
              </div>
              {onCancelHfPull && (
                <WorkspaceActionButton appearance="secondary" onClick={() => onCancelHfPull(hfModel.id)} aria-label={`Cancel download of ${repoName}`}>
                  {t('Cancel')}
                </WorkspaceActionButton>
              )}
            </>
          )}
          <WorkspaceActionLink
            appearance="secondary"
            icon="globe"
            href={providerMeta.url(repoName)}
            target="_blank"
            rel="noopener noreferrer"
            aria-label={`View ${repoName} on ${providerMeta.label} (opens in new tab)`}
          >
            {t('Open on {provider}', { provider: providerMeta.label })}
          </WorkspaceActionLink>
        </WorkspaceActionGroup>
      )}
      onBack={onBack}
      backLabel="Back to models"
      backClassName="model-detail-panel__back-btn"
      onClose={onClose}
      closeClassName="model-detail-panel__close-btn"
    >

      <div
        className="detail-tabs__tablist"
        role="tablist"
        aria-label={t('Model details sections')}
        aria-labelledby="detail-panel-heading"
      >
        {remoteDetailTabs.map((tab, i) => (
          <button
            key={tab.id}
            ref={el => { tabRefs.current[i] = el; }}
            role="tab"
            id={`detail-tab-${tab.id}`}
            aria-selected={activeTab === tab.id}
            aria-controls={`detail-panel-${tab.id}`}
            tabIndex={activeTab === tab.id ? 0 : -1}
            className={`detail-tabs__tab${activeTab === tab.id ? ' detail-tabs__tab--active' : ''}`}
            onClick={() => setActiveTab(tab.id)}
            onKeyDown={e => handleTabKeyDown(e, i)}
          >
            {t(tab.label)}
          </button>
        ))}
      </div>

      {remoteDetailTabs.map(tab => (
        <div
          key={tab.id}
          id={`detail-panel-${tab.id}`}
          role="tabpanel"
          aria-labelledby={`detail-tab-${tab.id}`}
          className={`detail-tabs__panel${activeTab === tab.id ? ' detail-tabs__panel--active' : ''}`}
          hidden={activeTab !== tab.id}
        >
          {tab.id === 'overview' && (
            <HfOverviewTab
              hfModel={hfModel}
              hfVariants={hfVariants}
              recipeDraft={recipeDraft}
              onRecipeChange={setRecipeDraft}
              onHfPull={onHfPull}
              isPulling={isPulling}
              isActive={activeTab === 'overview'}
            />
          )}
          {tab.id === 'readme' && provider === 'huggingface' && (
            <HfReadmeTab hfId={hfModel.id} isActive={activeTab === 'readme'} />
          )}
        </div>
      ))}
    </WorkspaceDetailPanel>
  );
};


/** One row tall until the text needs more, so a short flag list does not sit in
    a box sized for a paragraph. */
const AutoGrowTextarea: React.FC<React.TextareaHTMLAttributes<HTMLTextAreaElement>> = props => {
  const ref = useRef<HTMLTextAreaElement>(null);
  const { value } = props;

  const fit = useCallback(() => {
    const el = ref.current;
    if (!el) return;
    el.style.height = 'auto';
    el.style.height = `${el.scrollHeight}px`;
  }, []);

  useLayoutEffect(fit, [fit, value]);

  // The panel is drag-resizable, so the text can rewrap without a render. Only
  // a width change can do that; reacting to the height the effect above just
  // set would feed the observer its own output.
  useLayoutEffect(() => {
    const el = ref.current;
    if (!el || typeof ResizeObserver === 'undefined') return undefined;
    let lastWidth = el.clientWidth;
    const observer = new ResizeObserver(entries => {
      const width = entries[0]?.contentRect.width ?? 0;
      if (width === lastWidth) return;
      lastWidth = width;
      fit();
    });
    observer.observe(el);
    return () => observer.disconnect();
  }, [fit]);

  return <textarea {...props} ref={ref} rows={1} />;
};


const SAMPLER_DETAILS_OPEN_KEY = 'model_config_sampler_details_open';

function readSamplerDetailsOpen(): boolean {
  if (typeof localStorage === 'undefined') return false;
  try {
    return localStorage.getItem(storageKey(SAMPLER_DETAILS_OPEN_KEY)) === 'true';
  } catch {
    return false;
  }
}

function writeSamplerDetailsOpen(open: boolean): void {
  if (typeof localStorage === 'undefined') return;
  try {
    localStorage.setItem(storageKey(SAMPLER_DETAILS_OPEN_KEY), open ? 'true' : 'false');
  } catch {
    // Browser storage is best-effort; the section still opens for this session.
  }
}

interface SamplerAxisFieldProps {
  fieldId: string;
  spec: ArgFieldSpec;
  value: string;
  /** lemond's own value for this flag, restored when the field is emptied. */
  fallback: string;
  owned: boolean;
  onChange: (next: string) => void;
  onStep: (spec: ArgFieldSpec, direction: -1 | 1) => void;
}

/** A sampler people set by feel, drawn along the axis they feel it on. The
    track states where the advised range ends, so a value outside it is a choice
    rather than a surprise. */
const SamplerAxisField: React.FC<SamplerAxisFieldProps> = ({
  fieldId, spec, value, fallback, owned, onChange, onStep,
}) => {
  const { t } = useI18n();
  const axis = spec.axis!;
  const min = spec.min ?? 0;
  const max = spec.max ?? 2;
  const typed = Number(value);
  // An empty field sends no flag, so the axis shows where the backend's own
  // value sits rather than collapsing to the left end.
  const applied = value.trim() !== '' && Number.isFinite(typed) ? typed : Number(spec.backendDefault ?? min);
  const position = Math.min(max, Math.max(min, Number.isFinite(applied) ? applied : min));
  const span = max - min || 1;
  const caution = position < axis.advisedMin
    ? axis.belowAdvised
    : position > axis.advisedMax ? axis.aboveAdvised : '';
  const cautionId = `${fieldId}-caution`;

  return (
    <div className="detail-configuration__axis">
      <div className="detail-configuration__control-head">
        <label htmlFor={fieldId}>{t(spec.label)}</label>
        {caution && (
          <span className="detail-configuration__axis-caution" id={cautionId} role="status">
            {t(caution)}
          </span>
        )}
      </div>
      <div className="detail-configuration__axis-row">
        <div className="detail-configuration__axis-scale">
          <span className="detail-configuration__axis-pole">{t(axis.low)}</span>
          <input
            className="slider detail-configuration__axis-slider"
            type="range"
            min={min}
            max={max}
            step={spec.step}
            value={position}
            disabled={owned}
            aria-label={t('{label}, {low} to {high}', { label: t(spec.label), low: t(axis.low), high: t(axis.high) })}
            aria-describedby={caution ? cautionId : undefined}
            style={{
              '--axis-advised-start': `${((axis.advisedMin - min) / span) * 100}%`,
              '--axis-advised-end': `${((axis.advisedMax - min) / span) * 100}%`,
            } as React.CSSProperties}
            onChange={event => onChange(event.target.value)}
          />
          <span className="detail-configuration__axis-pole">{t(axis.high)}</span>
        </div>
        <div className="detail-configuration__axis-number">
          <input
            id={fieldId}
            className="input detail-configuration__number-input detail-configuration__axis-input"
            type="number"
            min={min}
            max={max}
            step={spec.step}
            value={value}
            disabled={owned}
            placeholder={owned ? 'set below' : 'default'}
            aria-describedby={caution ? cautionId : undefined}
            onChange={event => onChange(event.target.value)}
            onBlur={() => {
              if (fallback && !value.trim()) onChange(fallback);
            }}
          />
          <span className="detail-configuration__context-stepper">
            <button
              type="button"
              onClick={() => onStep(spec, 1)}
              disabled={owned}
              aria-label={t('Increase {label}', { label: t(spec.label) })}
            >
              <Icon name="chevron-up" size={11} aria-hidden="true" />
            </button>
            <button
              type="button"
              onClick={() => onStep(spec, -1)}
              disabled={owned}
              aria-label={t('Decrease {label}', { label: t(spec.label) })}
            >
              <Icon name="chevron-down" size={11} aria-hidden="true" />
            </button>
          </span>
        </div>
      </div>
    </div>
  );
};

interface BackendArgsFieldProps {
  fieldId: string;
  label: string;
  value: string;
  /** The flags this backend's command line spells in a way the form can type.
      Empty for a backend with none, whose arguments then stay whole below. */
  specs: ArgFieldSpec[];
  /** What lemond applies when the args key is sent unset. */
  fallbackArgs: string;
  exampleArgs?: string;
  onChange: (next: string) => void;
}

/** The args a model loads with, as a field per sampler plus whatever is left.
    Both halves compose back into one string, which is what actually gets sent. */
const BackendArgsField: React.FC<BackendArgsFieldProps> = ({
  fieldId, label, value, specs, fallbackArgs, exampleArgs, onChange,
}) => {
  const { t } = useI18n();
  const split = useMemo(() => splitSamplerArgs(specs, value), [specs, value]);
  const [freeformDraft, setFreeformDraft] = useState(split.rest);
  const compositionFieldsRef = useRef(split.fields);
  const lastEmittedValueRef = useRef<string | null>(null);
  useLayoutEffect(() => {
    if (lastEmittedValueRef.current === value) {
      return;
    }
    lastEmittedValueRef.current = null;
    compositionFieldsRef.current = split.fields;
    setFreeformDraft(split.rest);
  }, [split, value]);
  // A field lemond has a value for cannot be left empty: emptying every one of
  // them would send no args at all, and lemond reads that as "unset" and applies
  // these anyway — so "default" would mean llama.cpp's value in one field and
  // lemond's in the next.
  const flagDefaults = useMemo(
    () => splitSamplerArgs(specs, fallbackArgs).fields,
    [fallbackArgs, specs],
  );
  const axisSpecs = useMemo(() => axisSamplerFields(specs), [specs]);
  const detailSpecs = useMemo(() => detailSamplerFields(specs), [specs]);
  const [detailsOpen, setDetailsOpen] = useState(readSamplerDetailsOpen);
  const detailsId = `${fieldId}-detailed`;

  const setSampler = (flag: string, next: string) =>
    onChange(composeSamplerArgs(specs, { ...split.fields, [flag]: next }, split.rest));

  const handleFreeformChange = (nextRest: string) => {
    setFreeformDraft(nextRest);
    const nextValue = composeSamplerArgs(specs, compositionFieldsRef.current, nextRest);
    lastEmittedValueRef.current = nextValue;
    onChange(nextValue);
  };

  const handleFreeformBlur = () => {
    lastEmittedValueRef.current = null;
    compositionFieldsRef.current = split.fields;
    setFreeformDraft(split.rest);
  };

  // Stepping goes through the input so the browser applies the min/max/step it
  // was already given. An empty field starts from the value llama.cpp would
  // have used rather than from zero.
  const stepSampler = (spec: ArgFieldSpec, direction: -1 | 1) => {
    const input = document.getElementById(`${fieldId}-${spec.id}`);
    if (!(input instanceof HTMLInputElement)) return;
    if (!input.value) input.value = spec.backendDefault ?? '';
    if (direction > 0) input.stepUp();
    else input.stepDown();
    setSampler(spec.flag, input.value);
  };

  // Folding the rest away must not fold away what they will do, so the closed
  // section states the flags it is holding.
  const foldedFlags = detailSpecs
    .map(spec => {
      const held = (split.fields[spec.flag] || '').trim();
      return held ? `${spec.flag} ${held}` : '';
    })
    .filter(Boolean)
    .join('  ');

  return (
    <div className="detail-configuration__args-block">
      {axisSpecs.map(spec => (
        <SamplerAxisField
          key={spec.flag}
          fieldId={`${fieldId}-${spec.id}`}
          spec={spec}
          value={split.fields[spec.flag] ?? ''}
          fallback={flagDefaults[spec.flag] || ''}
          owned={split.claimedByRest.has(spec.flag)}
          onChange={next => setSampler(spec.flag, next)}
          onStep={stepSampler}
        />
      ))}

      {detailSpecs.length > 0 && (
        <div className="detail-configuration__sampler-details">
          <button
            type="button"
            className="detail-configuration__sampler-toggle"
            aria-expanded={detailsOpen}
            aria-controls={detailsId}
            onClick={() => {
              const next = !detailsOpen;
              setDetailsOpen(next);
              writeSamplerDetailsOpen(next);
            }}
          >
            <Icon name="chevron-right" size={12} className="detail-configuration__sampler-caret" aria-hidden="true" />
            <span className="detail-configuration__sampler-toggle-label">{specs.some(spec => spec.kind === 'boolean') ? t('Engine parameters') : t('Detailed sampling parameters')}</span>
            {!detailsOpen && (
              <span className="detail-configuration__sampler-folded">
                {foldedFlags || 'All on default'}
              </span>
            )}
          </button>
          <div className="detail-configuration__sampler-grid" id={detailsId} hidden={!detailsOpen}>
            {detailSpecs.map(spec => {
              const samplerId = `${fieldId}-${spec.id}`;
              const owned = split.claimedByRest.has(spec.flag);
              const isText = spec.kind === 'text';
              const isBoolean = spec.kind === 'boolean';
              return (
                <div
                  key={spec.flag}
                  className={`detail-tuning__field detail-configuration__field${isText ? ' detail-configuration__sampler-field--wide' : ''}`}
                >
                  <span id={`${samplerId}-label`}>{t(spec.label)}</span>
                  <div className="detail-configuration__number-control">
                    <input
                      id={samplerId}
                      className={isText ? 'input' : 'input detail-configuration__number-input'}
                      type={isBoolean ? 'checkbox' : isText ? 'text' : 'number'}
                      min={spec.min}
                      max={spec.max}
                      step={spec.step}
                      value={split.fields[spec.flag] ?? ''}
                      checked={isBoolean ? split.fields[spec.flag] === 'true' : undefined}
                      disabled={owned}
                      placeholder={owned ? 'set below' : 'default'}
                      aria-labelledby={`${samplerId}-label`}
                      onChange={e => setSampler(spec.flag, isBoolean ? (e.target.checked ? 'true' : '') : e.target.value)}
                      onBlur={() => {
                        const fallback = flagDefaults[spec.flag];
                        if (fallback && !(split.fields[spec.flag] || '').trim()) setSampler(spec.flag, fallback);
                      }}
                    />
                    {!isText && !isBoolean && (
                      <span className="detail-configuration__context-stepper">
                        <button
                          type="button"
                          onClick={() => stepSampler(spec, 1)}
                          disabled={owned}
                          aria-label={t('Increase {label}', { label: t(spec.label) })}
                        >
                          <Icon name="chevron-up" size={11} aria-hidden="true" />
                        </button>
                        <button
                          type="button"
                          onClick={() => stepSampler(spec, -1)}
                          disabled={owned}
                          aria-label={t('Decrease {label}', { label: t(spec.label) })}
                        >
                          <Icon name="chevron-down" size={11} aria-hidden="true" />
                        </button>
                      </span>
                    )}
                  </div>
                </div>
              );
            })}
          </div>
        </div>
      )}

      <label className="detail-tuning__field detail-tuning__field--wide detail-configuration__field detail-configuration__args-field" htmlFor={fieldId}>
        <span>{label}</span>
        <AutoGrowTextarea
          id={fieldId}
          className="detail-tuning__args"
          value={freeformDraft}
          placeholder={exampleArgs ? t('Example: {args}', { args: exampleArgs }) : t('Example: --threads 4')}
          /* A wrapping label names the field from its text content, which for a
             textarea includes whatever has been typed into it. */
          aria-label={label}
          onChange={e => handleFreeformChange(e.target.value)}
          onBlur={handleFreeformBlur}
        />
      </label>

      {!value.trim() && Boolean(fallbackArgs) && (
        <p className="detail-configuration__args-fallback">
          {t('Every field is on default, so nothing is sent and lemond applies its own defaults for this model:')} <code>{fallbackArgs}</code>
        </p>
      )}
    </div>
  );
};


const ModelConfigurationTab: React.FC<{
  model: ModelInfo;
  loadedModel: LoadedModel | null;
  isActive: boolean;
  serverDefaultCtxSize: number;
  isLoadingThis?: boolean;
  onAddEngineVariant?: () => void;
  onReloadModel?: (model: LoadedModel, recipeOptions?: Record<string, unknown>) => Promise<void>;
  onDirtyChange?: (dirty: boolean) => void;
  /** Filled with a getter for the load settings as shown, so the panel's Load
      action can apply them without saving them. */
  loadOptionsRef?: React.MutableRefObject<(() => Record<string, unknown>) | null>;
}> = ({ model, loadedModel, isActive, serverDefaultCtxSize, isLoadingThis, onAddEngineVariant, onReloadModel, onDirtyChange, loadOptionsRef }) => {
  const { t } = useI18n();
  const name = mdName(model);
  const [notice, setNotice] = useState<string | null>(null);
  // This tab is not remounted when the selected model changes, so reload state
  // and its result notice must stay with the model that was reloaded.
  const [reloadingNames, setReloadingNames] = useState<ReadonlySet<string>>(() => new Set());
  const isReloading = reloadingNames.has(name);
  const currentNameRef = useRef(name);
  currentNameRef.current = name;
  const saveSelectionRef = useRef(0);
  useLayoutEffect(() => {
    const invalidate = () => { saveSelectionRef.current++; };
    const unsubscribe = api.onServerChange(invalidate);
    return () => {
      unsubscribe();
      invalidate();
    };
  }, [name]);
  const [systemInfo, setSystemInfo] = useState<Record<string, unknown> | null>(() => api.systemInfoData);
  const [systemInfoSettled, setSystemInfoSettled] = useState(() => api.systemInfoData !== null);
  const [serverUrl, setServerUrl] = useState(() => api.baseUrl);
  const catalog = useBackendCatalog();
  const [schemaFormDirty, setSchemaFormDirty] = useState(false);

  useEffect(() => {
    if (!isActive) return;
    let alive = true;
    const cached = api.systemInfoData;
    if (cached) setSystemInfo(cached);
    api.systemInfo()
      .then(info => { if (alive) setSystemInfo(info); })
      .catch(() => { if (alive) setSystemInfo(api.systemInfoData); })
      .finally(() => { if (alive) setSystemInfoSettled(true); });
    return () => { alive = false; };
  }, [isActive, serverUrl]);

  const baseTuning = useMemo(
    () => modelBaseTuningForModel(model, serverDefaultCtxSize),
    [model, serverDefaultCtxSize],
  );
  const supportsContextSize = modelSupportsContextSize(model, systemInfo);
  const activeRecipe = activeRecipeForModel(model);
  const recipeKeys = useMemo(() => tuningKeysForModel(model, systemInfo), [model, systemInfo, catalog]);
  const schemaRecipe = catalog.status === 'ready' ? catalogRecipe(activeRecipe) : undefined;
  const schemaOwned = schemaRecipe?.source === 'external';
  // A selector labels its own resolved value, and voice keeps a custom entry
  // outside the recipe's option list, so both are seeded from the saved layer.
  const offersResolvedValue = useCallback((key: keyof RecipeOptions) => key === 'voice'
    || recipeOptionIsBackend(systemInfo, activeRecipe, String(key))
    || recipeOptionIsDevice(systemInfo, activeRecipe, String(key)), [activeRecipe, systemInfo]);
  const knownVoiceOptions = useMemo(() => knownVoiceOptionsForModel(model), [model]);
  const knownVoiceIds = useMemo(() => new Set(knownVoiceOptions.map(option => option.id.toLowerCase())), [knownVoiceOptions]);

  const [serverSavedRecipeOptions, setServerSavedRecipeOptions] = useState<RecipeOptions>({});
  const [serverEffectiveRecipeOptions, setServerEffectiveRecipeOptions] = useState<RecipeOptions>({});
  const [serverDefaultRecipeOptions, setServerDefaultRecipeOptions] = useState<RecipeOptions>({});
  // Never publish the previous variant's settings under a newly selected ID,
  // including the render before the normal options-fetch effect runs.
  const [optionsLoadedFor, setOptionsLoadedFor] = useState<string | null>(null);
  const serverOptionsLoaded = optionsLoadedFor === name;
  const [ctxSizeDraft, setCtxSizeDraft] = useState('-1');
  const [recipeDraft, setRecipeDraft] = useState<Record<string, string>>({});
  const [customVoiceMode, setCustomVoiceMode] = useState(false);
  const [resolvedCtxSize, setResolvedCtxSize] = useState<number | null>(null);

  const applyDraft = useCallback((draft: LoadSettingsDraft) => {
    setCtxSizeDraft(draft.ctxSize);
    setRecipeDraft(draft.recipe);
    const storedVoice = draft.recipe.voice || '';
    setCustomVoiceMode(Boolean(storedVoice && !knownVoiceIds.has(storedVoice.toLowerCase())));
  }, [knownVoiceIds]);

  const applyServerOptions = useCallback((result: ModelOptions, syncDraft: boolean) => {
    const saved = sanitizeRecipeOptions(result.saved);
    const effective = sanitizeRecipeOptions(result.effective);
    const defaults = sanitizeRecipeOptions(result.defaults);
    setServerSavedRecipeOptions(saved);
    setServerEffectiveRecipeOptions(effective);
    setServerDefaultRecipeOptions(defaults);
    const resolved = Number(result.resolved_ctx_size);
    setResolvedCtxSize(Number.isFinite(resolved) && resolved > 0 ? resolved : null);
    if (syncDraft) applyDraft(draftFromResolvedOptions(recipeKeys, saved, effective, offersResolvedValue));
  }, [applyDraft, offersResolvedValue, recipeKeys]);

  // Read through a ref: a save refreshes the model list, which hands this
  // component a new model object, and re-running the fetch on that would
  // overwrite whatever the user is in the middle of editing.
  const applyServerOptionsRef = useRef(applyServerOptions);
  applyServerOptionsRef.current = applyServerOptions;

  useEffect(() => {
    // The draft is seeded once, from what this fetch returns, into the fields
    // the recipe's option list names — so that list has to be in hand first.
    if (!systemInfoSettled) return;
    let cancelled = false;
    setNotice(null);
    setServerSavedRecipeOptions({});
    setServerEffectiveRecipeOptions({});
    setServerDefaultRecipeOptions({});
    setResolvedCtxSize(null);
    setOptionsLoadedFor(null);
    // The tab is mounted once for the whole panel, so the previous model's draft
    // has to go with its server state — otherwise it stays on screen, and in the
    // load body, until this fetch resolves.
    setCtxSizeDraft('-1');
    setRecipeDraft({});
    setCustomVoiceMode(false);
    void api.getModelOptions(name)
      .then(result => {
        if (cancelled) return;
        applyServerOptionsRef.current(result, true);
        setOptionsLoadedFor(name);
      })
      .catch(error => {
        if (cancelled) return;
        setNotice(`Could not load saved model options: ${friendlyErrorMessage(error)}`);
      });
    return () => { cancelled = true; };
  }, [name, systemInfoSettled, serverUrl]);

  useEffect(() => api.onServerChange(() => {
    setOptionsLoadedFor(null);
    setRecipeDraft({});
    setSystemInfo(null);
    setSystemInfoSettled(false);
    setServerUrl(api.baseUrl);
  }), []);

  const savedLoadSettings = useMemo(
    () => draftFromResolvedOptions(recipeKeys, serverSavedRecipeOptions, serverEffectiveRecipeOptions, offersResolvedValue),
    [offersResolvedValue, recipeKeys, serverEffectiveRecipeOptions, serverSavedRecipeOptions],
  );
  const hasLoadSettingChanges = (supportsContextSize && ctxSizeDraft !== savedLoadSettings.ctxSize)
    || !draftFieldsEqual(recipeKeys, recipeDraft, savedLoadSettings.recipe);

  useEffect(() => {
    onDirtyChange?.(schemaOwned ? schemaFormDirty : (serverOptionsLoaded && hasLoadSettingChanges));
  }, [serverOptionsLoaded, hasLoadSettingChanges, onDirtyChange, schemaFormDirty, schemaOwned]);

  useEffect(() => {
    if (hasLoadSettingChanges && notice === t('Saved for future loads')) setNotice(null);
  }, [hasLoadSettingChanges, notice, t]);

  const ctxSizeId = `config-${name}-ctx_size`.replace(/[^a-zA-Z0-9_-]/g, '-');
  const ctxSliderId = `${ctxSizeId}-slider`;
  const info = systemInfo || {};
  const ctxMin = 512;
  const ctxStep = 512;
  const positiveCtxValue = (value: unknown): number | undefined => {
    const n = parseNumberOrUndefined(String(value ?? ''));
    return n !== undefined && n >= ctxMin ? n : undefined;
  };
  const loadedCtxSize = positiveCtxValue(loadedModel?.recipe_options?.ctx_size);
  const baseCtxSize = positiveCtxValue(resolvedCtxSize)
    ?? loadedCtxSize
    ?? positiveCtxValue(serverEffectiveRecipeOptions.ctx_size)
    ?? positiveCtxValue(baseTuning.recipe_options.ctx_size)
    ?? positiveCtxValue(serverDefaultCtxSize)
    ?? 4096;
  const isAutoTuning = ctxSizeDraft === '-1';
  // Auto tuning still shows a number: the one lemond resolved for the next load.
  const currentCtxSize = positiveCtxValue(ctxSizeDraft) ?? baseCtxSize;
  const autoTuneTooltip = isAutoTuning
    ? 'Lemonade estimates the context size from available memory when the model loads. Uncheck to use a fixed value.'
    : `Context size is fixed at ${currentCtxSize.toLocaleString()} tokens. Check Auto tune context size to let Lemonade estimate it from available memory at load time.`;
  const ctxMax = Math.max(
    ctxMin,
    currentCtxSize,
    Number(model?.max_context_window) || 131072,
  );
  const stepContextSize = (direction: -1 | 1) => {
    const nextValue = Math.min(
      ctxMax,
      Math.max(ctxMin, currentCtxSize + direction * ctxStep),
    );
    setCtxSizeDraft(String(nextValue));
  };
  // What an empty field resolves to at load time. /load reads an explicit null
  // as "skip the saved layer for this load", so a field left empty lands on
  // lemond's defaults — not on the effective value the form was seeded from,
  // which is what Reset to defaults would otherwise keep showing.
  const defaultOptionValue = (key: keyof RecipeOptions): unknown =>
    serverDefaultRecipeOptions[key] ?? baseTuning.recipe_options[key];

  const selectorKeys = recipeKeys.filter(key =>
    recipeOptionIsBackend(systemInfo, activeRecipe, String(key))
    || recipeOptionIsDevice(systemInfo, activeRecipe, String(key))
  ).sort((a, b) =>
    Number(recipeOptionIsDevice(systemInfo, activeRecipe, String(a)))
    - Number(recipeOptionIsDevice(systemInfo, activeRecipe, String(b)))
  );
  const argsKeys = recipeKeys.filter(key => recipeOptionIsArgs(systemInfo, activeRecipe, String(key)));
  const otherRecipeKeys = recipeKeys.filter(key => !selectorKeys.includes(key) && !argsKeys.includes(key));
  // Only the options this panel manages count: a reset here cannot claim to
  // clear a saved key it never shows.
  const hasSavedOptions = Object.keys(serverSavedRecipeOptions)
    .some(key => (supportsContextSize && key === 'ctx_size') || key === 'merge_args' || recipeKeys.includes(key as keyof RecipeOptions));

  // Both sides of the comparison drop "auto" and the empty string, and an args
  // string is compared by what it sets rather than by how it was typed.
  const argsKeyNames = new Set(argsKeys.map(String));
  const canonicalOptionValue = (key: string, value: unknown): string => {
    const text = String(value ?? '').trim();
    if (!text || text.toLowerCase() === 'auto') return '';
    return argsKeyNames.has(key) ? argsMapToString(buildArgsMap(parseCustomArgs(text))) : text;
  };
  const runningOptions = loadedModel?.recipe_options || {};
  const runningCtxSize = positiveCtxValue(runningOptions.ctx_size);
  // Reload restarts the backend process, so it is offered only where it would
  // land somewhere other than where the running model already is.
  const reloadWouldChange = recipeKeys.some(key => {
    const option = String(key);
    const shown = (recipeDraft[option] || '').trim() || String(defaultOptionValue(key) ?? '');
    return canonicalOptionValue(option, shown) !== canonicalOptionValue(option, runningOptions[option]);
  }) || (supportsContextSize && runningCtxSize !== undefined && currentCtxSize !== runningCtxSize);

  const buildConfigOptions = (): RecipeOptions => {
    const raw: Partial<RecipeOptions> = {};
    for (const [key, value] of Object.entries(recipeDraft) as Array<[keyof RecipeOptions, string]>) {
      if (!value.trim()) continue;
      if (recipeOptionIsBoolean(systemInfo, activeRecipe, String(key))) {
        (raw as Record<string, unknown>)[key] = value === 'true';
      } else if (recipeOptionIsNumeric(systemInfo, activeRecipe, String(key))) {
        const n = parseNumberOrUndefined(value);
        if (n !== undefined) (raw as Record<string, unknown>)[key] = n;
      } else {
        (raw as Record<string, unknown>)[key] = value.trim();
      }
    }
    const ctxNum = parseNumberOrUndefined(ctxSizeDraft);
    if (supportsContextSize && ctxNum !== undefined) (raw as Record<string, unknown>).ctx_size = ctxNum;
    return sanitizeRecipeOptions(raw);
  };

  const schemaOptionErrors = builtinOptionErrors(
    schemaRecipe?.source === 'builtin' ? schemaRecipe : undefined,
    buildConfigOptions() as Record<string, unknown>,
  );

  const saveConfig = async (showNotice = true): Promise<boolean> => {
    if (!serverOptionsLoaded) {
      if (showNotice) setNotice(t('Saved model options are still loading from lemond.'));
      return false;
    }
    if (schemaOptionErrors.size > 0) {
      if (showNotice) setNotice(t('Correct the highlighted options before saving.'));
      return false;
    }

    const nextOptions = buildConfigOptions();
    const patch: Record<string, unknown> = {};
    // Save only what the user changed, and clear rather than pin a value that
    // already matches lemond's default, so the saved entry stays minimal.
    const clear = (key: string) => {
      if (Object.prototype.hasOwnProperty.call(serverSavedRecipeOptions, key)) patch[key] = null;
    };
    for (const key of recipeKeys.map(recipeKey => String(recipeKey))) {
      if ((savedLoadSettings.recipe[key] || '') === (recipeDraft[key] || '')) continue;
      if (Object.prototype.hasOwnProperty.call(nextOptions, key)) {
        patch[key] = (nextOptions as Record<string, unknown>)[key];
      } else {
        clear(key);
      }
    }
    if (supportsContextSize && ctxSizeDraft !== savedLoadSettings.ctxSize) {
      const ctxDraftValue = nextOptions.ctx_size;
      if (ctxDraftValue === undefined || ctxDraftValue === serverDefaultRecipeOptions.ctx_size) clear('ctx_size');
      else patch.ctx_size = ctxDraftValue;
    }

    if (Object.keys(patch).length === 0) {
      if (showNotice) setNotice(t('Saved for future loads'));
      return true;
    }
    const saveSelection = saveSelectionRef.current;
    try {
      const result = await api.saveModelOptions(name, patch);
      if (saveSelectionRef.current !== saveSelection) return false;
      applyServerOptions(result, false);
      const savedDraft = draftFromResolvedOptions(recipeKeys, sanitizeRecipeOptions(result.saved),
        sanitizeRecipeOptions(result.effective), offersResolvedValue);
      // The server normalizes argument order. Keep the accepted draft aligned
      // without overwriting edits made while the save was in flight.
      setRecipeDraft(current => {
        if (saveSelectionRef.current !== saveSelection) return current;
        const next = { ...current };
        for (const key of argsKeyNames) {
          if ((current[key] || '') === (recipeDraft[key] || '')) {
            next[key] = savedDraft.recipe[key] || '';
          }
        }
        return next;
      });
      if (showNotice) setNotice(t('Saved for future loads'));
      return true;
    } catch (error) {
      if (saveSelectionRef.current !== saveSelection) return false;
      setNotice(`Could not save model options: ${friendlyErrorMessage(error)}`);
      return false;
    }
  };

  // Defaults are already in hand from lemond, so this only refills the form:
  // nothing is written until the user saves, and Discard still goes back.
  const resetConfig = () => {
    applyDraft(draftFromResolvedOptions(recipeKeys, {}, serverDefaultRecipeOptions, offersResolvedValue));
    setNotice(hasSavedOptions
      ? 'Showing lemond defaults. Load uses them now; Save clears your saved settings.'
      : 'Already using lemond defaults.');
  };

  const discardConfig = () => {
    applyDraft(savedLoadSettings);
    onDirtyChange?.(false);
    setNotice(t('Reverted to your saved load settings.'));
  };

  // Unchanged backend arguments stay server-owned so an ordinary load does not
  // request a privileged override.
  const buildLoadOptions = (): Record<string, unknown> => {
    const configured = buildConfigOptions() as Record<string, unknown>;
    const options: Record<string, unknown> = {};
    for (const key of recipeKeys.map(recipeKey => String(recipeKey))) {
      if (argsKeyNames.has(key)
        && (recipeDraft[key] || '') === (savedLoadSettings.recipe[key] || '')) continue;
      options[key] = Object.prototype.hasOwnProperty.call(configured, key) ? configured[key] : null;
    }
    if (supportsContextSize) options.ctx_size = configured.ctx_size ?? -1;
    if (argsKeys.some(key => Object.prototype.hasOwnProperty.call(options, key))) options.merge_args = false;
    return options;
  };

  // Published during render rather than from an effect: the Load button lives in
  // the panel header, and a click can land in the same tick as the edit before
  // it, which an effect would still be one draft behind. Until the fetch lands
  // there is nothing on screen to apply, and an empty draft would read as a
  // tombstone for every option, so the button falls back to the saved ones.
  if (loadOptionsRef && !schemaOwned) loadOptionsRef.current = serverOptionsLoaded ? buildLoadOptions : null;
  useEffect(() => () => {
    if (loadOptionsRef) loadOptionsRef.current = null;
  }, [loadOptionsRef]);

  const reloadViaPanel = async () => {
    if (!loadedModel || !onReloadModel || !serverOptionsLoaded) return;
    const reloadName = name;
    const successNotice = hasLoadSettingChanges
      ? 'Model reloaded with the settings shown here. Save to keep them.'
      : 'Model reloaded with the settings shown here.';
    setReloadingNames(prev => new Set(prev).add(reloadName));
    try {
      await onReloadModel(loadedModel, buildLoadOptions());
      if (currentNameRef.current === reloadName) setNotice(successNotice);
    } catch {
      if (currentNameRef.current === reloadName) setNotice(t('Reload failed. Check the server logs.'));
    } finally {
      setReloadingNames(prev => {
        const next = new Set(prev);
        next.delete(reloadName);
        return next;
      });
    }
  };

  const renderConfigRecipeField = (key: keyof RecipeOptions) => {
    const fieldId = `config-${name}-${String(key)}`.replace(/[^a-zA-Z0-9_-]/g, '-');
    const label = t(TUNING_FIELD_LABELS[key] || recipeOptionLabel(systemInfo, activeRecipe, String(key)));
    const rawHint = TUNING_FIELD_HINTS[key] || recipeOptionHint(systemInfo, activeRecipe, String(key));
    const hint = rawHint ? t(rawHint) : rawHint;
    const draftValue = recipeDraft[String(key)] || '';
    const baseValue = defaultOptionValue(key);

    if (recipeOptionIsBackend(systemInfo, activeRecipe, String(key))) {
      const activeBackend = activeBackendValue(key, baseValue, model, info);
      const options = backendOptionsForKey(key, draftValue || undefined, model, info).filter(opt => opt !== activeBackend);
      return (
        <label key={String(key)} className="detail-tuning__field detail-configuration__field" htmlFor={fieldId}>
          <span>{label}</span>
          <select
            id={fieldId}
            className="select detail-configuration__select"
            title={hint || undefined}
            aria-description={hint || undefined}
            value={draftValue}
            onChange={e => setRecipeDraft(prev => {
              const next = { ...prev, [String(key)]: e.target.value };
              if (SINGLE_GPU_RECIPES.includes(activeRecipe)) {
                const defaultBackend = activeBackend.toLowerCase() === 'auto'
                  ? recipeDefaultBackend(info, activeRecipe).toLowerCase()
                  : activeBackend.toLowerCase();
                const effectiveBackend = (value: string) =>
                  value && value.toLowerCase() !== 'auto' ? value.toLowerCase() : defaultBackend;
                if (effectiveBackend(prev[String(key)] || '') !== effectiveBackend(e.target.value)) {
                  const deviceKey = activeRecipe === 'sd-cpp' ? 'sd-cpp_device' : `${activeRecipe}_device`;
                  next[deviceKey] = 'auto';
                }
              }
              return next;
            })}
          >
            <option value="">{activeBackend}</option>
            {options.map(opt => <option key={opt} value={opt}>{opt}</option>)}
          </select>
        </label>
      );
    }

    if (recipeOptionIsDevice(systemInfo, activeRecipe, String(key))) {
      const backendKey = recipeBackendOptionName(systemInfo, activeRecipe) as keyof RecipeOptions | null;
      const selectedBackend = backendKey
        ? recipeDraft[String(backendKey)] || activeBackendValue(backendKey, defaultOptionValue(backendKey), model, info)
        : 'auto';
      const activeDevice = optionalDisplayValue(serverDefaultRecipeOptions[key]) || 'auto';
      const options = deviceOptionsForKey(key, draftValue || undefined, selectedBackend, model, info)
        .filter(opt => !matchingDeviceOption(activeDevice, [opt], info));
      // A saved CUDA4 is the cuda4 option, and a saved index the option of that GPU's id.
      const selectedDevice = matchingDeviceOption(draftValue, options, info) ?? draftValue;
      const runtimeDevices = runtimeDevicesFor(info, activeRecipe, deviceBackendFor(activeRecipe, selectedBackend, info));
      return (
        <label key={String(key)} className="detail-tuning__field detail-configuration__field" htmlFor={fieldId}>
          <span>{label}</span>
          <select
            id={fieldId}
            className="select detail-configuration__select"
            title={hint || undefined}
            aria-description={hint || undefined}
            value={selectedDevice}
            onChange={e => setRecipeDraft(prev => ({ ...prev, [String(key)]: e.target.value }))}
          >
            <option value="">{deviceOptionLabel(activeDevice, info, runtimeDevices, t('not on this server'))}</option>
            {options.map(opt => <option key={opt} value={opt}>{deviceOptionLabel(opt, info, runtimeDevices, t('not on this server'))}</option>)}
          </select>
        </label>
      );
    }

    if (key === 'voice' && knownVoiceOptions.length > 0) {
      const customVoiceSentinel = '__custom_voice__';
      const isUnknownDraft = Boolean(draftValue && !knownVoiceIds.has(draftValue.toLowerCase()));
      const showCustomVoice = customVoiceMode || isUnknownDraft;
      const defaultVoice = optionalDisplayValue(baseValue);
      return (
        <div key={String(key)} className="detail-tuning__field detail-configuration__field">
          <span id={`${fieldId}-label`}>{label}</span>
          <select
            id={fieldId}
            className="select detail-configuration__select"
            value={showCustomVoice ? customVoiceSentinel : draftValue}
            aria-labelledby={`${fieldId}-label`}
            onChange={event => {
              const value = event.target.value;
              if (value === customVoiceSentinel) {
                setCustomVoiceMode(true);
                setRecipeDraft(previous => ({
                  ...previous,
                  [String(key)]: previous[String(key)] && !knownVoiceIds.has(previous[String(key)].toLowerCase())
                    ? previous[String(key)]
                    : '',
                }));
                return;
              }
              setCustomVoiceMode(false);
              setRecipeDraft(previous => ({ ...previous, [String(key)]: value }));
            }}
          >
            <option value="">{defaultVoice ? `Model default (${defaultVoice})` : 'Model default'}</option>
            {knownVoiceOptions.map(option => (
              <option key={option.id} value={option.id}>{option.label}</option>
            ))}
            <option value={customVoiceSentinel}>{t('Custom voice…')}</option>
          </select>
          {showCustomVoice && (
            <input
              id={`${fieldId}-custom`}
              className="input detail-configuration__voice-custom"
              type="text"
              value={isUnknownDraft ? draftValue : ''}
              placeholder={t('Enter custom voice ID')}
              aria-label={t('Custom voice ID')}
              onChange={event => setRecipeDraft(previous => ({ ...previous, [String(key)]: event.target.value }))}
            />
          )}
          <small>{t('Choose a known voice, or use a custom voice ID when the backend supports one.')}</small>
        </div>
      );
    }

    if (recipeOptionIsArgs(systemInfo, activeRecipe, String(key))) {
      const draftKey = String(key);
      return (
        <BackendArgsField
          key={draftKey}
          fieldId={fieldId}
          label={label}
          value={draftValue}
          specs={samplerFieldsForRecipe(activeRecipeForModel(model), optionalDisplayValue(model.checkpoint))}
          fallbackArgs={optionalDisplayValue(serverDefaultRecipeOptions[key])}
          exampleArgs={key === 'strata_args' ? '--pool-workers 4' : undefined}
          onChange={next => setRecipeDraft(prev => ({ ...prev, [draftKey]: next }))}
        />
      );
    }

    const schemaChoices = recipeOptionChoices(activeRecipe, String(key));
    if (schemaChoices.length > 0) {
      const options = draftValue && !schemaChoices.includes(draftValue) ? [draftValue, ...schemaChoices] : schemaChoices;
      return (
        <div key={String(key)} className="detail-tuning__field detail-configuration__field">
          <span id={`${fieldId}-label`}>{label}</span>
          <select
            id={fieldId}
            className="select detail-configuration__select"
            value={draftValue}
            aria-labelledby={`${fieldId}-label`}
            onChange={e => setRecipeDraft(prev => ({ ...prev, [String(key)]: e.target.value }))}
          >
            <option value="">{optionalDisplayValue(baseValue) ? `Model default (${optionalDisplayValue(baseValue)})` : 'Model default'}</option>
            {options.map(opt => <option key={opt} value={opt}>{opt}</option>)}
          </select>
          {hint && <small>{hint}</small>}
        </div>
      );
    }

    if (recipeOptionIsBoolean(systemInfo, activeRecipe, String(key))) {
      return (
        <div key={String(key)} className="detail-tuning__field detail-configuration__field">
          <span id={`${fieldId}-label`}>{label}</span>
          <select
            id={fieldId}
            className="select detail-configuration__select"
            value={draftValue}
            aria-labelledby={`${fieldId}-label`}
            onChange={e => setRecipeDraft(prev => ({ ...prev, [String(key)]: e.target.value }))}
          >
            <option value="">{baseValue === undefined ? 'Model default' : `Model default (${baseValue ? 'on' : 'off'})`}</option>
            <option value="true">{t('On')}</option>
            <option value="false">{t('Off')}</option>
          </select>
          {hint && <small>{hint}</small>}
        </div>
      );
    }

    if (recipeOptionIsNumeric(systemInfo, activeRecipe, String(key))) {
      const range = recipeOptionRange(activeRecipe, String(key));
      const stepNumericInput = (direction: -1 | 1) => {
        const input = document.getElementById(fieldId);
        if (!(input instanceof HTMLInputElement)) return;
        if (direction > 0) input.stepUp();
        else input.stepDown();
        setRecipeDraft(prev => ({ ...prev, [String(key)]: input.value }));
      };

      return (
        <div key={String(key)} className="detail-tuning__field">
          <span id={`${fieldId}-label`}>{label}</span>
          <div className="detail-configuration__number-control">
            <input
              id={fieldId}
              className="input detail-configuration__number-input"
              type="number"
              min={range.minimum ?? (key === 'strata_parallel' ? 1 : key === 'parallel_requests' ? 0 : undefined)}
              max={range.maximum ?? (key === 'strata_parallel' || key === 'parallel_requests' ? 8 : undefined)}
              value={draftValue}
              placeholder={optionalDisplayValue(baseValue) || ''}
              aria-labelledby={`${fieldId}-label`}
              onChange={e => setRecipeDraft(prev => ({ ...prev, [String(key)]: e.target.value }))}
            />
            <span className="detail-configuration__context-stepper">
              <button type="button" onClick={() => stepNumericInput(1)} aria-label={`Increase ${label}`}>
                <Icon name="chevron-up" size={11} aria-hidden="true" />
              </button>
              <button type="button" onClick={() => stepNumericInput(-1)} aria-label={`Decrease ${label}`}>
                <Icon name="chevron-down" size={11} aria-hidden="true" />
              </button>
            </span>
          </div>
          {hint && <small>{hint}</small>}
        </div>
      );
    }

    return (
      <label key={String(key)} className="detail-tuning__field" htmlFor={fieldId}>
        <span>{label}</span>
        <input
          id={fieldId}
          className="input"
          type="text"
          value={draftValue}
          placeholder={optionalDisplayValue(baseValue) || ''}
          onChange={e => setRecipeDraft(prev => ({ ...prev, [String(key)]: e.target.value }))}
        />
        {hint && <small>{hint}</small>}
      </label>
    );
  };

  const sectionHead = (
    <div className="detail-configuration__section-head">
      <div>
        <h3 className="detail-configuration__section-heading">{t('Load settings')}</h3>
        <p className="detail-configuration__section-copy">
          {t('Settings used when this model loads or reloads.')}
        </p>
      </div>
      {onAddEngineVariant && (
        <WorkspaceActionButton size="small" appearance="quiet" icon="plus" onClick={onAddEngineVariant}>
          {t('Add engine variant')}
        </WorkspaceActionButton>
      )}
    </div>
  );

  if (schemaRecipe && schemaOwned && catalog.status === 'ready') {
    return (
      <div className="detail-tab-content detail-configuration">
        <section className="detail-configuration__section" aria-label={t('Load settings')}>
          {sectionHead}
          <SchemaModelOptions
            modelName={name}
            recipe={schemaRecipe}
            catalogId={catalog.catalog.catalog_id}
            connection={catalog.connection}
            systemInfo={systemInfo}
            loadedModel={loadedModel}
            isLoadingThis={isLoadingThis}
            onReloadModel={onReloadModel}
            onDirtyChange={setSchemaFormDirty}
            loadOptionsRef={loadOptionsRef}
          />
        </section>
      </div>
    );
  }

  return (
    <div className="detail-tab-content detail-configuration">
      <section className="detail-configuration__section" aria-label={t('Load settings')}>
        {sectionHead}
        {catalog.status === 'missing' && (
          <p className="schema-recipe-options__notice" role="note">{t(LEGACY_OPTIONS_NOTICE)}</p>
        )}
        {(catalog.status === 'incompatible' || catalog.status === 'authentication') && (
          <p className="schema-recipe-options__error" role="alert">{catalog.message}</p>
        )}

        <div className="detail-configuration__load-controls">
          {supportsContextSize && (
            <div className="detail-configuration__context-card">
              <div className="detail-configuration__control-head">
                <label htmlFor={ctxSliderId}>{t('Context size')}</label>
              </div>
              <label
                className="detail-configuration__autotune"
                title={autoTuneTooltip}
              >
                <input
                  type="checkbox"
                  checked={isAutoTuning}
                  onChange={e => {
                    setNotice(current => current === t('Saved for future loads') ? null : current);
                    setCtxSizeDraft(e.target.checked ? '-1' : String(currentCtxSize));
                  }}
                />
                <span>{t('Auto tune context size')}</span>
                <Icon name="info" size={14} aria-hidden="true" />
              </label>
              <div className="detail-configuration__context-row">
                <div className="detail-configuration__slider-row">
                  <span>{formatContextSize(ctxMin)}</span>
                  <input
                    id={ctxSliderId}
                    className="slider detail-configuration__context-slider"
                    type="range"
                    min={ctxMin}
                    max={ctxMax}
                    step={ctxStep}
                    value={currentCtxSize}
                    disabled={isAutoTuning}
                    onChange={e => setCtxSizeDraft(e.target.value)}
                  />
                  <span>{formatContextSize(ctxMax)}</span>
                </div>
                <div className="detail-configuration__context-number">
                  <input
                    id={ctxSizeId}
                    className="input detail-configuration__context-input"
                    type="number"
                    min={ctxMin}
                    max={ctxMax}
                    step={ctxStep}
                    value={isAutoTuning ? String(currentCtxSize) : ctxSizeDraft}
                    disabled={isAutoTuning}
                    onChange={e => setCtxSizeDraft(e.target.value)}
                    aria-label={t('Context size tokens')}
                  />
                  <span className="detail-configuration__context-stepper">
                    <button
                      type="button"
                      onClick={() => stepContextSize(1)}
                      disabled={isAutoTuning || currentCtxSize >= ctxMax}
                      aria-label={t('Increase context size by {count} tokens', { count: ctxStep })}
                    >
                      <Icon name="chevron-up" size={11} aria-hidden="true" />
                    </button>
                    <button
                      type="button"
                      onClick={() => stepContextSize(-1)}
                      disabled={isAutoTuning || currentCtxSize <= ctxMin}
                      aria-label={t('Decrease context size by {count} tokens', { count: ctxStep })}
                    >
                      <Icon name="chevron-down" size={11} aria-hidden="true" />
                    </button>
                  </span>
                </div>
              </div>
            </div>
          )}

          {selectorKeys.length > 0 && (
            <div className="detail-configuration__selector-grid">
              {selectorKeys.map(key => renderConfigRecipeField(key))}
            </div>
          )}

          {otherRecipeKeys.length > 0 && (
            <div className="detail-configuration__selector-grid">
              {otherRecipeKeys.map(key => renderConfigRecipeField(key))}
            </div>
          )}

          {argsKeys.length > 0 && (
            <div className="detail-configuration__args-grid">
              {argsKeys.map(key => renderConfigRecipeField(key))}
            </div>
          )}

        </div>

        {schemaOptionErrors.size > 0 && (
          <ul className="schema-recipe-options__error detail-configuration__schema-errors" role="alert">
            {[...schemaOptionErrors].map(([key, error]) => (
              <li key={key}>
                {t(TUNING_FIELD_LABELS[key as keyof RecipeOptions] || recipeOptionLabel(systemInfo, activeRecipe, key))}: {error}
              </li>
            ))}
          </ul>
        )}

        <div className="detail-tuning__actions detail-configuration__actions">
          {loadedModel && onReloadModel && (reloadWouldChange ? (
            <button
              type="button"
              className="btn btn--primary btn--sm"
              onClick={reloadViaPanel}
              disabled={isReloading || isLoadingThis || !serverOptionsLoaded}
              aria-busy={isReloading}
            >
              <Icon name="rotate-ccw" size={13} aria-hidden="true" /> {isReloading ? t('Reloading…') : t('Reload model')}
            </button>
          ) : (
            <span className="detail-configuration__running-state">
              <Icon name="check" size={13} aria-hidden="true" /> {t('Running with these settings')}
            </span>
          ))}
          <button type="button" className={`btn ${hasLoadSettingChanges ? 'btn--primary' : 'btn--ghost'} btn--sm`} onClick={() => saveConfig()} disabled={!serverOptionsLoaded || schemaOptionErrors.size > 0}>{t('Save')}</button>
          {hasLoadSettingChanges && (
            <button type="button" className="btn btn--ghost btn--sm" onClick={discardConfig}>{t('Discard changes')}</button>
          )}
          <button type="button" className="btn btn--ghost btn--sm" onClick={resetConfig} disabled={!serverOptionsLoaded}>{t('Reset to defaults')}</button>
        </div>

        {notice && (
          <p className="detail-tuning__notice" role="status">{notice}</p>
        )}
      </section>
    </div>
  );
};

/* ── Files tab ───────────────────────────────────────────────── */

/** Human-readable byte size (B / KB / MB / GB) using binary units. */
function fmtBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let value = bytes;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  const decimals = unit === 0 ? 0 : value >= 100 ? 0 : value >= 10 ? 1 : 2;
  return `${value.toFixed(decimals)} ${units[unit]}`;
}

/** Title-case a role slug for display (e.g. "mmproj" → "Mmproj", "main" → "Main", "flash_attn" → "Flash Attn"). */
function roleLabel(role: string): string {
  const r = String(role || '').trim();
  if (!r) return 'File';
  return r
    .replace(/[_-]+/g, ' ')
    .replace(/\b\w/g, ch => ch.toUpperCase());
}

const FilePath: React.FC<{ path: string; fileName: string }> = ({ path, fileName }) => {
  const { t } = useI18n();
  const [copyState, setCopyState] = useState<'idle' | 'copied' | 'failed'>('idle');

  const handleClick = async () => {
    setCopyState('idle');
    try {
      await copyTextToClipboard(path);
      setCopyState('copied');
      window.setTimeout(() => setCopyState(state => (state === 'copied' ? 'idle' : state)), 1200);
    } catch {
      setCopyState('failed');
    }
  };

  const label = copyState === 'copied'
    ? t('Copied path for {name}', { name: fileName })
    : t('Copy path for {name}', { name: fileName });
  return (
    <div className="detail-files__path">
      <Icon name="hard-drive" size={14} aria-hidden="true" />
      <div className="detail-files__path-body">
        <span className="detail-files__path-text">{path}</span>
        <span className="detail-files__copy-error" role="status">
          {copyState === 'failed' ? t('Could not copy the path. Select it above and copy it manually.') : ''}
        </span>
      </div>
      <button
        type="button"
        className={`detail-files__copy-path${copyState === 'copied' ? ' detail-files__copy-path--copied' : ''}${copyState === 'failed' ? ' detail-files__copy-path--failed' : ''}`}
        onClick={handleClick}
        title={label}
        aria-label={label}
      >
        <Icon name={copyState === 'copied' ? 'check' : copyState === 'failed' ? 'alert' : 'copy'} size={14} aria-hidden="true" />
      </button>
    </div>
  );
};

const ModelFilesTab: React.FC<{ model: ModelInfo | null | undefined; isActive: boolean }> = ({ model, isActive }) => {
  const { t } = useI18n();
  const modelId = model ? String(model.id || '') : '';
  const [files, setFiles] = useState<ModelFileInfo[] | null>(null);
  const [loading, setLoading] = useState(false);
  const [error, setError] = useState(false);
  const [collapsed, setCollapsed] = useState<Set<number>>(() => new Set());

  useEffect(() => {
    if (!isActive) return;
    if (!modelId) { setFiles([]); return; }

    let cancelled = false;
    setLoading(true);
    setError(false);
    setCollapsed(new Set());
    api.getModelFiles(modelId)
      .then(resp => {
        if (cancelled) return;
        if (!resp) { setError(true); setFiles(null); return; }
        setFiles(resp.files);
      })
      .catch(() => { if (!cancelled) { setError(true); setFiles(null); } })
      .finally(() => { if (!cancelled) setLoading(false); });

    return () => { cancelled = true; };
  }, [modelId, isActive]);

  if (loading) {
    return (
      <div className="detail-tab-content detail-files detail-files--loading" aria-live="polite" aria-busy="true">
        <span>{t('Loading files…')}</span>
      </div>
    );
  }

  if (error) {
    return (
      <div className="detail-tab-content detail-files detail-files--empty">
        <Icon name="hard-drive" size={32} aria-hidden="true" />
        <p>{t('Unable to load files for this model.')}</p>
      </div>
    );
  }

  if (!files || files.length === 0) {
    return (
      <div className="detail-tab-content detail-files detail-files--empty">
        <Icon name="hard-drive" size={32} aria-hidden="true" />
        <p>{t('No files found for this model.')}</p>
        <small>{t('Files appear here once the model has been downloaded.')}</small>
      </div>
    );
  }

  const pathIndexes = files.flatMap((file, idx) => (file.path ? [idx] : []));
  const hasPaths = pathIndexes.length > 0;
  const allCollapsed = hasPaths && pathIndexes.every(idx => collapsed.has(idx));
  const toggleAll = () => setCollapsed(allCollapsed ? new Set() : new Set(pathIndexes));
  const toggleOne = (idx: number) => setCollapsed(prev => {
    const next = new Set(prev);
    if (next.has(idx)) next.delete(idx); else next.add(idx);
    return next;
  });
  const pathRowId = (idx: number) => `detail-files-path-${idx}`;

  return (
    <div className="detail-tab-content detail-files">
      <div className="detail-files__toolbar">
        <span className="detail-files__count">
          {files.length === 1 ? t('1 file') : t('{count} files', { count: files.length })}
          {hasPaths && <span className="detail-files__count-note"> · {t('Server paths')}</span>}
        </span>
        {hasPaths && (
          <button
            type="button"
            className="btn btn--ghost detail-files__toggle-all"
            onClick={toggleAll}
            aria-expanded={!allCollapsed}
          >
            <Icon name={allCollapsed ? 'chevron-down' : 'chevron-up'} size={12} aria-hidden="true" />
            <span>{allCollapsed ? t('Expand all') : t('Collapse all')}</span>
          </button>
        )}
      </div>
      <table className="detail-files__table">
        <caption className="sr-only">Files backing {mdName(model) || modelId}</caption>
        <thead>
          <tr>
            <th scope="col">{t('File')}</th>
                <th scope="col" className="detail-files__col-role">{t('Role')}</th>
                <th scope="col" className="detail-files__col-size">{t('Size')}</th>
                <th scope="col" className="detail-files__col-status">{t('Status')}</th>
          </tr>
        </thead>
        <tbody>
          {files.map((file, idx) => {
            const expanded = Boolean(file.path) && !collapsed.has(idx);
            return (
              <React.Fragment key={`${file.name}-${idx}`}>
                <tr className={`detail-files__row${expanded ? ' detail-files__row--expanded' : ''}`}>
                  <td className="detail-files__name">
                    <div className="detail-files__name-inner">
                      {file.path ? (
                        <button
                          type="button"
                          className="detail-files__toggle"
                          onClick={() => toggleOne(idx)}
                          aria-expanded={expanded}
                          aria-controls={expanded ? pathRowId(idx) : undefined}
                          aria-label={expanded ? t('Hide path for {name}', { name: file.name }) : t('Show path for {name}', { name: file.name })}
                        >
                          <Icon name={expanded ? 'chevron-down' : 'chevron-right'} size={14} aria-hidden="true" />
                        </button>
                      ) : null}
                      <Icon name="file" size={14} aria-hidden="true" />
                      <span title={file.name}>{file.name}</span>
                    </div>
                  </td>
                  <td>
                    <span className="detail-files__role-badge">{roleLabel(file.role)}</span>
                  </td>
                  <td className="detail-files__col-size">{fmtBytes(file.size_bytes)}</td>
                  <td>
                    {file.exists ? (
                      <span className="detail-files__status detail-files__status--present">
                        <Icon name="check" size={14} aria-hidden="true" />
                        <span>{t('Downloaded')}</span>
                      </span>
                    ) : (
                      <span className="detail-files__status detail-files__status--missing">
                        <Icon name="download" size={14} aria-hidden="true" />
                        <span>{t('Not downloaded')}</span>
                      </span>
                    )}
                  </td>
                </tr>
                {expanded && file.path && (
                  <tr id={pathRowId(idx)} className="detail-files__path-row">
                    <td colSpan={4}>
                      <FilePath path={file.path} fileName={file.name} />
                    </td>
                  </tr>
                )}
              </React.Fragment>
            );
          })}
        </tbody>
      </table>
    </div>
  );
};

const COLLECTION_ROLE_LABELS: Record<string, string> = {
  llm: 'Planner LLM',
  vision: 'Vision',
  image: 'Image generation',
  edit: 'Image editing',
  transcription: 'Transcription',
  speech: 'Text to speech',
};

function recordValue(value: unknown): Record<string, unknown> {
  return value && typeof value === 'object' && !Array.isArray(value)
    ? value as Record<string, unknown>
    : {};
}

const RouterCollectionSettingsTab: React.FC<{
  model: ModelInfo;
  models: ModelInfo[];
  onEdit?: (model: ModelInfo) => void;
}> = ({ model, models, onEdit }) => {
  const { t } = useI18n();
  const [providers, setProviders] = useState<CloudProviderRow[]>([]);
  const [providerError, setProviderError] = useState<string | null>(null);
  const [editingProvider, setEditingProvider] = useState<string | null>(null);
  const [editingConnectionModel, setEditingConnectionModel] = useState<string | null>(null);
  const [endpointDraft, setEndpointDraft] = useState('');
  const [allowInsecureDraft, setAllowInsecureDraft] = useState(false);
  const [savingProvider, setSavingProvider] = useState(false);

  const refreshProviders = useCallback(async () => {
    try {
      setProviders(await api.cloudProviders());
      setProviderError(null);
    } catch (error) {
      setProviderError(error instanceof Error ? error.message : 'Could not load external providers.');
    }
  }, []);

  useEffect(() => {
    void refreshProviders();
  }, [refreshProviders]);

  const routing = recordValue((model as any).routing);
  const candidates = Array.isArray(routing.candidates)
    ? routing.candidates.filter((item): item is string => typeof item === 'string' && Boolean(item.trim()))
    : [];
  const defaultModel = String(routing.default_model || '').trim();
  const nlRouter = recordValue(routing.router);
  const classifiers = Array.isArray(routing.classifiers)
    ? routing.classifiers.filter(item => item && typeof item === 'object') as Array<Record<string, unknown>>
    : [];
  const connectedRoles = new Map<string, string[]>();
  const addRole = (nameValue: unknown, role: string) => {
    const name = String(nameValue || '').trim();
    if (!name) return;
    const current = connectedRoles.get(name) || [];
    if (!current.includes(role)) current.push(role);
    connectedRoles.set(name, current);
  };
  candidates.forEach(name => addRole(name, 'Routing target'));
  if (String(nlRouter.type || '').toLowerCase() === 'llm') {
    addRole(nlRouter.model, 'Natural-language router');
  }
  classifiers.forEach(classifier => addRole(classifier.model, `Classifier · ${String(classifier.id || classifier.type || 'model')}`));
  getCollectionComponents(model).forEach(name => addRole(name, 'Collection component'));

  const connections = [...connectedRoles.keys()].map(name =>
    describeRouterModelConnection(name, models, providers)
  );
  const mode = Object.keys(nlRouter).length ? 'Natural-language router' : 'Ordered rules';

  const saveEndpoint = async () => {
    if (!editingProvider) return;
    const validationError = validateProviderEndpoint(endpointDraft, allowInsecureDraft);
    if (validationError) {
      setProviderError(validationError);
      return;
    }
    setSavingProvider(true);
    setProviderError(null);
    try {
      const provider = editingProvider;
      await api.installCloudProvider(provider, endpointDraft.trim(), undefined, allowInsecureDraft);
      await refreshProviders();
      setEditingProvider(null);
      setEditingConnectionModel(null);
      setEndpointDraft('');
      setAllowInsecureDraft(false);
    } catch (error) {
      setProviderError(error instanceof Error ? error.message : 'Could not update provider endpoint.');
    } finally {
      setSavingProvider(false);
    }
  };

  return (
    <div className="detail-tab-content custom-collection-settings router-collection-settings">
      <div className="custom-collection-settings__intro">
        <div>
          <h3>{t('Router settings')}</h3>
          <p>{t('Review every model connected to this virtual model, including provider endpoints used by external candidates.')}</p>
        </div>
        {onEdit && (
          <button
            type="button"
            className="btn btn--primary btn--sm custom-collection-settings__edit-button"
            aria-label={t('Edit router settings')}
            title={t('Edit router settings')}
            onClick={(event) => {
              event.preventDefault();
              event.stopPropagation();
              onEdit(model);
            }}
          >
            <Icon name="edit" size={13} aria-hidden="true" />
            <span>{t('Edit router')}</span>
          </button>
        )}
      </div>

      <section className="custom-collection-settings__section" aria-label={t('Router strategy summary')}>
        <h4>{t('Routing')}</h4>
        <div className="custom-collection-settings__summary">
          <span>{t('Strategy')}</span><strong>{mode}</strong>
          <span>{t('Default model')}</span><strong>{defaultModel || 'Not set'}</strong>
          <span>{t('Routing targets')}</span><strong>{candidates.length}</strong>
        </div>
      </section>

      <section className="custom-collection-settings__section" aria-label={t('Connected router models')}>
        <h4>{t('Connected models')}</h4>
        <p className="router-collection-settings__scope-note">{t('Endpoint changes are provider-wide and apply to all models registered through that provider.')}</p>
        <div className="router-collection-settings__connections">
          {connections.map(connection => (
            <article className="router-collection-settings__connection" key={connection.modelName}>
              <div className="router-collection-settings__identity">
                <div>
                  <strong>{connection.displayName}</strong>
                  {connection.modelName === defaultModel && <span className="router-editor__default-badge">{t('Default')}</span>}
                </div>
                <small>{connection.modelName}</small>
                <small>{(connectedRoles.get(connection.modelName) || []).join(' · ')}</small>
              </div>
              <div className="router-collection-settings__source">
                <span className={`router-editor__source-badge router-editor__source-badge--${connection.kind}`}>
                  {connection.kind === 'external' ? 'External' : connection.kind === 'internal' ? 'Internal' : 'Unresolved'}
                </span>
                <small>{connection.kind === 'external' ? (connection.provider || 'Unknown provider') : (connection.backend || connection.recipe || 'Local model')}</small>
              </div>
              <div className="router-collection-settings__endpoint">
                {connection.kind === 'external' ? (
                  editingProvider === connection.provider && editingConnectionModel === connection.modelName ? (
                    <div className="router-editor__endpoint-editor">
                      <input
                        className="input"
                        value={endpointDraft}
                        aria-label={`${connection.provider} endpoint`}
                        onChange={event => setEndpointDraft(event.target.value)}
                      />
                      {providerEndpointNeedsInsecureOptIn(endpointDraft) && (
                        <label className="router-editor__insecure-opt-in">
                          <input type="checkbox" checked={allowInsecureDraft} onChange={event => setAllowInsecureDraft(event.target.checked)} />
                          <span>{t('Allow insecure HTTP')}</span>
                        </label>
                      )}
                      <WorkspaceActionButton appearance="primary" size="small" disabled={savingProvider} onClick={() => { void saveEndpoint(); }}>
                        {savingProvider ? 'Saving…' : 'Save'}
                      </WorkspaceActionButton>
                      <WorkspaceActionButton size="small" onClick={() => { setEditingProvider(null); setEditingConnectionModel(null); setAllowInsecureDraft(false); setProviderError(null); }}>{t('Cancel')}</WorkspaceActionButton>
                    </div>
                  ) : (
                    <>
                      <span title={connection.endpoint || 'Endpoint unavailable'}>{connection.endpoint || 'Endpoint not configured'}</span>
                      <small>{connection.authConfigured ? t('Authentication configured') : t('Authentication required')}</small>
                      {connection.provider && (
                        <WorkspaceActionButton size="small" icon="edit" onClick={() => { setEditingProvider(connection.provider); setEditingConnectionModel(connection.modelName); setEndpointDraft(connection.endpoint); setAllowInsecureDraft(connection.allowInsecureHttp); setProviderError(null); }}>
                          {t('Edit endpoint')}
                        </WorkspaceActionButton>
                      )}
                    </>
                  )
                ) : (
                  <><span>{t('Managed by Lemonade')}</span><small>{t('Local registered model')}</small></>
                )}
              </div>
            </article>
          ))}
          {connections.length === 0 && <div className="router-editor__empty">{t('No connected models were found in this router definition.')}</div>}
        </div>
        {providerError && connections.some(connection => connection.kind === 'external') && <div className="router-editor__message router-editor__message--error"><Icon name="alert" size={14} /> {providerError}</div>}
      </section>
    </div>
  );
};

const CustomCollectionSettingsTab: React.FC<{
  model: ModelInfo;
  models: ModelInfo[];
  onEdit?: (model: ModelInfo) => void;
}> = ({ model, models, onEdit }) => {
  const { t } = useI18n();
  if (activeRecipeForModel(model) === 'collection.router') {
    return <RouterCollectionSettingsTab model={model} models={models} onEdit={onEdit} />;
  }

  const roles = ((model as any).component_roles || {}) as Record<string, string>;
  const components = getCollectionComponents(model);
  const displayRoles: Record<string, string> = { ...roles, llm: roles.llm || components[0] || '' };
  const assigned = new Set(Object.values(displayRoles).filter(Boolean));
  const unassigned = components.filter(component => !assigned.has(component));
  const tools = Array.isArray((model as any).custom_tools) ? (model as any).custom_tools as Array<Record<string, unknown>> : [];
  const hasCustomPrompt = Boolean(String((model as any).system_prompt || '').trim());

  return (
    <div className="detail-tab-content custom-collection-settings">
      <div className="custom-collection-settings__intro">
        <div>
          <h3>{t('Collection settings')}</h3>
          <p>{t('Components stay editable after the collection has been saved or downloaded.')}</p>
        </div>
        {onEdit && (
          <button
            type="button"
            className="btn btn--primary btn--sm custom-collection-settings__edit-button"
            aria-label={t('Edit collection settings')}
            title={t('Edit collection settings')}
            onClick={(event) => {
              event.preventDefault();
              event.stopPropagation();
              onEdit(model);
            }}
          >
            <Icon name="edit" size={13} aria-hidden="true" />
            <span>{t('Edit settings')}</span>
          </button>
        )}
      </div>

      <section className="custom-collection-settings__section" aria-label={t('Collection components')}>
        <h4>{t('Components')}</h4>
        <div className="custom-collection-settings__components">
          {Object.entries(COLLECTION_ROLE_LABELS).map(([role, label]) => (
            <div className="custom-collection-settings__component" key={role}>
              <span>{label}</span>
              <strong>{displayRoles[role] || 'Not set'}</strong>
            </div>
          ))}
          {unassigned.map(component => (
            <div className="custom-collection-settings__component" key={component}>
              <span>{t('Tool model')}</span>
              <strong>{component}</strong>
            </div>
          ))}
        </div>
      </section>

      <section className="custom-collection-settings__section" aria-label={t('Advanced collection settings summary')}>
        <h4>{t('Advanced')}</h4>
        <div className="custom-collection-settings__summary">
          <span>{t('System prompt')}</span>
          <strong>{hasCustomPrompt ? 'Customized' : 'Default'}</strong>
          <span>{t('Custom model tools')}</span>
          <strong>{tools.length}</strong>
        </div>
      </section>
    </div>
  );
};

/* ── ModelDetailPanel ────────────────────────────────────────── */

export interface ModelDetailPanelProps {
  model: ModelInfo | null;
  /** Registry models used to resolve collection component sources. */
  models?: ModelInfo[];
  loadedModel: LoadedModel | null;
  busyModels: ReadonlySet<string>;
  pulling: Record<string, number>;
  loadErrors: ReadonlyMap<string, { message: string }>;
  /** Load a model, optionally with load settings that override the stored ones. */
  onLoad: (model: ModelInfo, recipeOptions?: Record<string, unknown>) => void;
  onUnload: (model: LoadedModel) => void;
  /** Reload an already-loaded model with updated load-time configuration. */
  onReloadModel?: (
    model: LoadedModel,
    recipeOptions?: Record<string, unknown>,
  ) => Promise<void>;
  onPull: (model: ModelInfo) => void;
  onUpdate: (model: ModelInfo) => void;
  isUpdating?: boolean;
  onPullAndLoad: (model: ModelInfo, recipeOptions?: Record<string, unknown>) => void;
  onDelete: (model: ModelInfo) => void;
  onCancelPull: (name: string) => void;
  serverDefaultCtxSize: number;
  /** Whether this loaded model is currently pinned by lemond. */
  isPinned?: boolean;
  /** Toggle this model's pinned state. Receives the model name. */
  onTogglePin?: (name: string) => void;
  /** Whether this model is currently marked as a favorite. */
  isFavorite?: boolean;
  /** Toggle this model's favorite state. Receives the model name. */
  onToggleFavorite?: (name: string) => void;
  /** Open the persistent settings editor for a saved custom Omni collection. */
  onEditCustomCollection?: (model: ModelInfo) => void;
  engineVariants?: readonly ModelInfo[];
  onSelectEngineVariant?: (id: string) => void;
  onAddEngineVariant?: (model: ModelInfo) => void;
  /** Called when the "Back to models" button is clicked (narrow viewports). */
  onBack?: () => void;
  /** Called when the close button is clicked to dismiss the detail panel. */
  onClose?: () => void;
  /** True when the registry has no models at all (empty state guidance differs
      from the normal "nothing selected yet" copy). */
  noModelsAvailable?: boolean;
  /** HuggingFace model to show in the detail panel (alternative to a local model). */
  hfModel?: HFModelResult | null;
  /** Registry source for the remote model. */
  hfProvider?: ModelRegistryProvider;
  /** Pre-fetched variant data for the selected HF model. */
  hfVariants?: PullVariantsResult;
  /** Trigger fetching variants for an HF model id. */
  onFetchHfVariants?: (hfId: string) => void;
  /** Initiate a pull of a specific HF variant. */
  onHfPull?: (hfId: string, variantName: string, recipe: string) => void;
  /** Current pull progress per HF model id (0-100). */
  pullingHf?: Record<string, number>;
  /** Cancel an in-progress HF download. */
  onCancelHfPull?: (hfId: string) => void;
}

type DetailTab = 'settings' | 'readme' | 'config' | 'files';

const TABS: Array<{ id: DetailTab; label: string }> = [
  { id: 'config', label: 'Configuration' },
  { id: 'readme', label: 'README' },
  { id: 'files', label: 'Files' },
];

const CUSTOM_COLLECTION_TABS: Array<{ id: DetailTab; label: string }> = [
  { id: 'settings', label: 'Settings' },
  { id: 'files', label: 'Files' },
];

const IMAGE_MODEL_TABS: Array<{ id: DetailTab; label: string }> = TABS;
const ON_DEMAND_MODEL_TABS = TABS.filter(tab => tab.id !== 'config');

export const ModelDetailPanel: React.FC<ModelDetailPanelProps> = ({
  model,
  models = [],
  loadedModel,
  busyModels,
  pulling,
  loadErrors,
  onLoad,
  onUnload,
  onReloadModel,
  onPull,
  onUpdate,
  isUpdating = false,
  onPullAndLoad,
  onDelete,
  onCancelPull,
  serverDefaultCtxSize,
  isPinned = false,
  onTogglePin,
  isFavorite = false,
  onToggleFavorite,
  onEditCustomCollection,
  engineVariants,
  onSelectEngineVariant,
  onAddEngineVariant,
  onBack,
  onClose,
  noModelsAvailable = false,
  hfModel,
  hfProvider = 'huggingface',
  hfVariants,
  onFetchHfVariants,
  onHfPull,
  pullingHf,
  onCancelHfPull,
}) => {
  useBackendCatalog();
  const { t } = useI18n();
  const [activeTab, setActiveTab] = useState<DetailTab>('config');
  const tabRefs = useRef<Array<HTMLButtonElement | null>>([]);
  const panelHeadingRef = useRef<HTMLHeadingElement>(null);
  const [configHasUnsavedChanges, setConfigHasUnsavedChanges] = useState(false);
  const configLoadOptionsRef = useRef<(() => Record<string, unknown>) | null>(null);

  const loadWithShownConfiguration = useCallback((
    start: (model: ModelInfo, recipeOptions?: Record<string, unknown>) => void,
    target: ModelInfo,
  ) => {
    start(target, configLoadOptionsRef.current?.() ?? {});
  }, []);

  const detailName = model ? mdName(model) : '';
  const isRouterCollection = Boolean(model && activeRecipeForModel(model) === 'collection.router');
  const isCustomCollection = Boolean(model && modelIsCustom(model) && (isCollectionModel(model) || isRouterCollection));
  const imageOnly = isImageOnlyModel(model);
  const isOnDemandModel = isOnDemandModelInfo(model);
  const detailTabs = isCustomCollection ? CUSTOM_COLLECTION_TABS
    : (isOnDemandModel ? ON_DEMAND_MODEL_TABS : (imageOnly ? IMAGE_MODEL_TABS : TABS));

  // Move focus to heading when model changes.
  useEffect(() => {
    if (model) panelHeadingRef.current?.focus();
    setActiveTab(isCustomCollection ? 'settings' : (isOnDemandModel ? 'readme' : 'config'));
    setConfigHasUnsavedChanges(false);
  }, [detailName, isCustomCollection, imageOnly, isOnDemandModel]);

  const confirmDiscardLoadSettings = useCallback(() => (
    !configHasUnsavedChanges || window.confirm('Discard unsaved load setting changes?')
  ), [configHasUnsavedChanges]);

  const handleDetailClose = useCallback(() => {
    if (!confirmDiscardLoadSettings()) return;
    onClose?.();
  }, [confirmDiscardLoadSettings, onClose]);

  // Roving tabindex: keyboard navigation across tabs
  const handleTabKeyDown = (e: React.KeyboardEvent<HTMLButtonElement>, index: number) => {
    const count = detailTabs.length;
    let next = -1;
    if (e.key === 'ArrowRight') { e.preventDefault(); next = (index + 1) % count; }
    else if (e.key === 'ArrowLeft') { e.preventDefault(); next = (index - 1 + count) % count; }
    else if (e.key === 'Home') { e.preventDefault(); next = 0; }
    else if (e.key === 'End') { e.preventDefault(); next = count - 1; }
    if (next >= 0) {
      setActiveTab(detailTabs[next].id);
      tabRefs.current[next]?.focus();
    }
  };

  if (!model && hfModel) {
    return (
      <HfDetailView
        hfModel={hfModel}
        provider={hfProvider}
        hfVariants={hfVariants}
        onFetchHfVariants={onFetchHfVariants}
        onHfPull={onHfPull}
        pullingHf={pullingHf}
        onCancelHfPull={onCancelHfPull}
        onBack={onBack}
        onClose={onClose}
      />
    );
  }

  if (!model) {
    return (
      <div className="model-detail-panel workspace-detail-panel workspace-detail-panel--empty model-detail-panel--empty" aria-label={t('Model detail')}>
        {onBack && (
          <button
            type="button"
            className="model-detail-panel__back-btn"
            onClick={onBack}
            aria-label={t('Back to models list')}
          >
            ← {t('Back to models')}
          </button>
        )}
        <div className="model-detail-panel__placeholder">
          <Icon name="model" size={40} aria-hidden="true" />
          <p>{noModelsAvailable ? t('No models found') : t('No model selected')}</p>
          <p className="model-detail-panel__placeholder-sub">
            {noModelsAvailable
              ? t('No models are available in the registry yet. Pull a model or adjust your filters to get started.')
              : t('Select a model from the list to view its details.')}
          </p>
        </div>
      </div>
    );
  }

  const name = mdName(model);
  const recipe = String((model as any).recipe || '');
  const sourceRef = modelSourceRef(model);
  const sourceLinkLabel = sourceRef
    ? `Open ${sourceRef.repo}${sourceRef.quant ? ` (${sourceRef.quant})` : ''} on ${sourceRef.providerLabel} (opens in new tab)`
    : '';
  const isLoaded = !!loadedModel;
  const isLoadingThis = busyModels.has(name);
  const isPulling = pulling[name] !== undefined;
  const pullPct = pulling[name] ?? 0;
  const isDownloaded = Boolean((model as any).downloaded) && !isPulling;
  const isCustom = modelIsCustom(model);
  const cap = identityFromModelInfo(model);

  const detailMetadata = (
    <>
      {recipe && (
        <WorkspaceMetadataChip emphasis="medium" tone="accent">{recipeDisplayLabel(recipe)}</WorkspaceMetadataChip>
      )}
      {model.size != null && model.size > 0 && (
        <WorkspaceMetadataChip emphasis="low">{fmtSize(model.size)}</WorkspaceMetadataChip>
      )}
      {cap && (
        <WorkspaceMetadataChip emphasis="medium">
          <CapabilityIcon capability={cap} size={12} aria-hidden="true" />
          {capabilityLabel(cap)}
        </WorkspaceMetadataChip>
      )}
      {isLoaded && (
        <WorkspaceMetadataChip emphasis="high" tone="success">
          <span className="row__pulse" aria-hidden="true" /> {t('Running')}
        </WorkspaceMetadataChip>
      )}
      {isDownloaded && !isLoaded && (
        <WorkspaceMetadataChip emphasis="high" tone="success">{t('Ready')}</WorkspaceMetadataChip>
      )}
      {sourceRef && (
        <WorkspaceMetadataChip
          className="model-detail-panel__source"
          emphasis="low"
          icon="globe"
          href={sourceRef.url}
          target="_blank"
          rel="noopener noreferrer"
          title={sourceLinkLabel}
        >
          <span className="model-detail-panel__source-registry">{sourceRef.providerLabel}:</span>
          <span className="model-detail-panel__source-checkpoint">
            {sourceRef.repo}{sourceRef.quant ? `:${sourceRef.quant}` : ''}
          </span>
          <Icon name="external-link" size={11} aria-hidden="true" />
        </WorkspaceMetadataChip>
      )}
    </>
  );

  const detailActions = (
    <WorkspaceActionGroup className="model-detail-panel__actions" label={t('Actions for {name}', { name })}>
      {isPulling ? (
        <>
          <div className="row__progress">
            <div className="row__progress-bar">
              <div className="row__progress-fill" style={{ width: `${pullPct}%` }} />
            </div>
            <span className="row__progress-text">{pullPct.toFixed(0)}%</span>
          </div>
          <WorkspaceActionButton appearance="secondary" icon="x" onClick={() => onCancelPull(name)} aria-label={`Cancel download of ${name}`}>
            {t('Cancel')}
          </WorkspaceActionButton>
        </>
      ) : isLoaded ? (
        <>
          <WorkspaceActionButton
            appearance="primary"
            icon="eject"
            onClick={() => onUnload(loadedModel!)}
            disabled={isLoadingThis}
            aria-label={isLoadingThis ? `Working on ${name}…` : `Unload ${name}`}
          >
            {isLoadingThis ? t('Working…') : t('Unload')}
          </WorkspaceActionButton>
        </>
      ) : isOnDemandModel ? (
        isDownloaded ? null : (
          <WorkspaceActionButton appearance="primary" icon="download" onClick={() => onPull(model)} aria-label={`Download ${name}`}>
            {t('Download')}
          </WorkspaceActionButton>
        )
      ) : (isDownloaded || isRouterCollection) ? (
        isRouterCollection ? (
          <>
            <WorkspaceActionButton
              appearance="quiet"
              icon="sliders-horizontal"
              onClick={() => setActiveTab('settings')}
              title={t('Review Router policy and components')}
            >
              {t('Router settings')}
            </WorkspaceActionButton>
            <WorkspaceActionButton
              appearance="primary"
              icon="play"
              onClick={() => onLoad(model)}
              disabled={isLoadingThis}
              aria-label={isLoadingThis ? `Preparing Router ${name}…` : `Use Router ${name}`}
            >
              {isLoadingThis ? t('Preparing…') : t('Use Router')}
            </WorkspaceActionButton>
          </>
        ) : (
          <WorkspaceActionButton
            appearance="primary"
            icon="play"
            onClick={() => loadWithShownConfiguration(onLoad, model)}
            disabled={isLoadingThis}
            aria-label={isLoadingThis ? `Loading ${name}…` : `Load ${name}`}
          >
            {isLoadingThis ? t('Loading…') : t('Load')}
          </WorkspaceActionButton>
        )
      ) : (
        <>
          <WorkspaceActionButton appearance="primary" icon="download" onClick={() => loadWithShownConfiguration(onPullAndLoad, model)} aria-label={`Get and load ${name}`}>
            {t('Get & Load')}
          </WorkspaceActionButton>
          <WorkspaceActionButton appearance="secondary" icon="download" onClick={() => onPull(model)} aria-label={`Download ${name}`}>
            {t('Download')}
          </WorkspaceActionButton>
        </>
      )}
      {isLoaded && onTogglePin && (
        <WorkspaceActionButton
          className={`model-detail-panel__fav-btn${isPinned ? ' model-detail-panel__fav-btn--on' : ''}`}
          appearance="quiet"
          icon="pin"
          onClick={() => onTogglePin(name)}
          aria-pressed={isPinned}
          aria-label={isPinned ? `Unpin ${name}` : `Pin ${name}`}
          title={isPinned ? 'Unpin model' : 'Pin model'}
        >
          {isPinned ? t('Pinned') : t('Pin')}
        </WorkspaceActionButton>
      )}
      {onToggleFavorite && (
        <WorkspaceActionButton
          className={`model-detail-panel__fav-btn${isFavorite ? ' model-detail-panel__fav-btn--on' : ''}`}
          appearance="quiet"
          icon="star"
          onClick={() => onToggleFavorite(name)}
          aria-pressed={isFavorite}
          aria-label={isFavorite ? `Remove ${name} from favorites` : `Add ${name} to favorites`}
          title={isFavorite ? 'Remove from favorites' : 'Add to favorites'}
        >
          {isFavorite ? t('Favorited') : t('Favorite')}
        </WorkspaceActionButton>
      )}
      {!isPulling && (isCustom || isDownloaded || isLoaded) && (
        <WorkspaceActionButton
          appearance="secondary"
          icon="trash"
          onClick={() => onDelete(model)}
          disabled={isLoadingThis}
          aria-label={isCustom ? `Delete custom model definition for ${name}` : `Delete downloaded files for ${name}`}
          title={isCustom ? 'Delete model definition' : 'Delete downloaded files'}
        >
          {t('Delete')}
        </WorkspaceActionButton>
      )}
      {!isPulling && (isDownloaded || isLoaded) && model.update_available === true && (
        <WorkspaceActionButton
          appearance="secondary"
          icon="rotate-ccw"
          onClick={() => onUpdate(model)}
          disabled={isLoadingThis || isUpdating}
          aria-label={`Update ${name}`}
          title={isUpdating ? t('Updating…') : undefined}
        >
          {t('Update')}
        </WorkspaceActionButton>
      )}
    </WorkspaceActionGroup>
  );

  const modelError = loadErrors.get(name);
  const detailHeaderExtras = (
    <>
      {engineVariants && engineVariants.length > 1 && onSelectEngineVariant && (
        <WorkspaceActionGroup label={t('Inference Engine')}>
          <span>{t('Inference Engine')}</span>
          {engineVariants.map(variant => {
            const id = mdName(variant);
            const engine = String(variant.recipe || '');
            const label = backendCompactLabel(engine);
            const ambiguous = engineVariants.some(other => mdName(other) !== id && other.recipe === variant.recipe);
            return (
              <WorkspaceActionButton key={id} size="small" appearance={id === name ? 'secondary' : 'quiet'}
                aria-pressed={id === name} title={id}
                onClick={() => { if (id !== name && confirmDiscardLoadSettings()) onSelectEngineVariant(id); }}>
                {label}{ambiguous ? ` — ${id}` : ''}
              </WorkspaceActionButton>
            );
          })}
        </WorkspaceActionGroup>
      )}
      {modelError && (
        <div className="model-detail-panel__error" role="alert">
          <Icon name="alert" size={13} /> {modelError.message}
        </div>
      )}
    </>
  );

  return (
    <WorkspaceDetailPanel
      className="model-detail-panel"
      ariaLabel={t('Model details: {name}', { name })}
      title={(
        <div className="model-detail-panel__title-line">
          <h2 className="workspace-detail-panel__title model-detail-panel__name" ref={panelHeadingRef} tabIndex={-1} id="detail-panel-heading">
            {model.display_name || name}
          </h2>
          <CopyModelNameButton key={name} modelName={name} />
        </div>
      )}
      metadata={detailMetadata}
      actions={detailActions}
      headerExtras={detailHeaderExtras}
      onBack={onBack}
      backLabel={t('Back to models')}
      backClassName="model-detail-panel__back-btn"
      onClose={onClose ? handleDetailClose : undefined}
      closeClassName="model-detail-panel__close-btn"
    >

      {/* Tablist */}
      <div
        className="detail-tabs__tablist"
        role="tablist"
        aria-label={t('Model details sections')}
        aria-labelledby="detail-panel-heading"
      >
        {detailTabs.map((tab, i) => (
          <button
            key={tab.id}
            ref={el => { tabRefs.current[i] = el; }}
            role="tab"
            id={`detail-tab-${tab.id}`}
            aria-selected={activeTab === tab.id}
            aria-controls={`detail-panel-${tab.id}`}
            tabIndex={activeTab === tab.id ? 0 : -1}
            className={`detail-tabs__tab${activeTab === tab.id ? ' detail-tabs__tab--active' : ''}`}
            onClick={() => setActiveTab(tab.id)}
            onKeyDown={e => handleTabKeyDown(e, i)}
          >
            {t(tab.label)}
          </button>
        ))}
      </div>

      {/* Tab panels */}
      {detailTabs.map(tab => (
        <div
          key={tab.id}
          id={`detail-panel-${tab.id}`}
          role="tabpanel"
          aria-labelledby={`detail-tab-${tab.id}`}
          className={`detail-tabs__panel${activeTab === tab.id ? ' detail-tabs__panel--active' : ''}`}
          hidden={activeTab !== tab.id}
        >
          {tab.id === 'settings' && model && (
            <CustomCollectionSettingsTab model={model} models={models} onEdit={onEditCustomCollection} />
          )}
          {tab.id === 'readme' && (
            <ModelReadmeTab model={model} isActive={activeTab === 'readme'} />
          )}
          {          tab.id === 'config' && (
                      <ModelConfigurationTab
                        model={model}
                        loadedModel={loadedModel}
                        isActive={activeTab === 'config'}
                        serverDefaultCtxSize={serverDefaultCtxSize}
                        isLoadingThis={isLoadingThis}
                        onAddEngineVariant={onAddEngineVariant ? () => {
                          if (confirmDiscardLoadSettings()) onAddEngineVariant(model);
                        } : undefined}
                        onReloadModel={onReloadModel}
                        onDirtyChange={setConfigHasUnsavedChanges}
                        loadOptionsRef={configLoadOptionsRef}
                      />
                    )}
                    {tab.id === 'files' && (
                      <ModelFilesTab model={model} isActive={activeTab === 'files'} />
          )}
        </div>
      ))}
    </WorkspaceDetailPanel>
  );
};

export default ModelDetailPanel;
