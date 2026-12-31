import type { ModelInfo } from './api';
import { recipeUsesContextSize } from './features/backends/recipeMetadata';
import { capabilityFromModelInfo, type ModelCapability } from './modelCapabilities';
import { resolveBackendOptionName } from './features/backends/catalogState';
import { storageKey } from './storage';

export type RecipeName = string;

export type ThinkingMode = 'none' | 'normal' | 'smart' | 'smart_extra';
export type TuningValueSource = 'custom' | 'built_in' | 'generic' | 'optimized';

export interface RecipeOptions {
  ctx_size?: number;
  parallel_requests?: number;
  strata_backend?: string;
  strata_parallel?: number;
  strata_args?: string;
  llamacpp_backend?: string;
  llamacpp_device?: string;
  llamacpp_args?: string;
  thenoise_backend?: string;
  thenoise_device?: string;
  steps?: number;
  cfg_scale?: number;
  width?: number;
  height?: number;
  sampling_method?: string;
  flow_shift?: number;
  octree_resolution?: number;
  triangles?: number;
  'sd-cpp_backend'?: string;
  'sd-cpp_device'?: string;
  sdcpp_args?: string;
  whispercpp_backend?: string;
  whispercpp_args?: string;
  moonshine_backend?: string;
  moonshine_args?: string;
  acestep_backend?: string;
  acestep_device?: string;
  thinksound_backend?: string;
  thinksound_device?: string;
  openmoss_backend?: string;
  openmoss_device?: string;
  trellis_backend?: string;
  trellis_device?: string;
  vllm_backend?: string;
  vllm_args?: string;
  flm_args?: string;
  voice?: string;
  speed?: number;
  merge_args?: boolean;
  mmproj_enabled?: boolean;
}

export interface SamplingParams {
  temperature?: number;
  top_p?: number;
  top_k?: number;
  min_p?: number;
  repeat_penalty?: number;
}

export interface TuningValues {
  temperature?: Partial<Record<'precise' | 'balanced' | 'exploratory' | 'creative', number>>;
  context?: Partial<Record<'small' | 'medium' | 'large', number>>;
}

export interface ModelTuning {
  intent_values?: TuningValues;
  recipe_options: RecipeOptions;
  sampling: SamplingParams;
  engine_hint?: RecipeName;
  source?: 'model' | 'user' | 'optimized';
  updated_at?: string;
}

export interface BackendTuning {
  args: string;
  source: 'user' | 'optimized';
  updated_at?: string;
}

export interface ResolvedModelTuning {
  tuning: ModelTuning;
  max_context: number;
  thinking_mode: ThinkingMode;
  sources: {
    recipe_options: Partial<Record<keyof RecipeOptions, TuningValueSource>>;
    sampling: Partial<Record<keyof SamplingParams, TuningValueSource>>;
    thinking_mode: TuningValueSource;
  };
}

export const DEFAULT_CONTEXT_SIZE = 4096;
export const MODEL_CONFIGURATION_EVENT = 'lemonade:model-configuration-changed';

const LS_MODEL_TUNINGS = 'model_tunings';

export const THINKING_MODE_LABELS: Record<ThinkingMode, string> = {
  none: 'None',
  normal: 'Normal',
  smart: 'Smart',
  'smart_extra': 'Smart Extra',
};

function scopedStorageKey(key: string): string {
  return storageKey(key);
}

function emitModelConfigurationEvent(): void {
  try {
    window.dispatchEvent(new CustomEvent(MODEL_CONFIGURATION_EVENT));
  } catch {}
}

function recipeOptionFieldFromSystemInfo(
  systemInfo: Record<string, unknown> | null | undefined,
  recipe: string,
  predicate: (option: Record<string, unknown>) => boolean,
): keyof RecipeOptions | undefined {
  const recipes = (systemInfo?.recipes ?? null) as Record<string, { options?: unknown }> | null;
  const key = String(recipe || '').trim().toLowerCase();
  const options = recipes && Object.prototype.hasOwnProperty.call(recipes, key) ? recipes[key]?.options : undefined;
  if (!Array.isArray(options)) return undefined;
  for (const entry of options) {
    if (!entry || typeof entry !== 'object' || Array.isArray(entry)) continue;
    const option = entry as Record<string, unknown>;
    if (!predicate(option)) continue;
    if (typeof option.name === 'string' && option.name.trim()) {
      return option.name.trim() as keyof RecipeOptions;
    }
  }
  return undefined;
}

export function backendArgsFieldForRecipe(
  recipe: string,
  systemInfo?: Record<string, unknown> | null,
): keyof RecipeOptions | null {
  return recipeOptionFieldFromSystemInfo(
    systemInfo,
    recipe,
    option => option.type_name === 'ARGS'
      && typeof option.name === 'string'
      && option.name.endsWith('_args'),
  ) ?? null;
}

export function backendSupportsArgs(
  recipe: string,
  systemInfo?: Record<string, unknown> | null,
): boolean {
  return backendArgsFieldForRecipe(recipe, systemInfo) !== null;
}

export interface SessionArgsOverride {
  recipe: string;
  args: string;
}

const sessionArgsOverrides = new Map<string, SessionArgsOverride>();

function sessionArgsKey(modelName: string): string {
  return String(modelName || '').trim().toLowerCase();
}

export function getSessionArgsOverride(modelName: string): SessionArgsOverride | null {
  return sessionArgsOverrides.get(sessionArgsKey(modelName)) || null;
}

export function setSessionArgsOverride(modelName: string, recipe: string, args: string): void {
  sessionArgsOverrides.set(sessionArgsKey(modelName), { recipe, args });
  emitModelConfigurationEvent();
}

export function clearSessionArgsOverride(modelName: string): void {
  if (sessionArgsOverrides.delete(sessionArgsKey(modelName))) emitModelConfigurationEvent();
}

function isBlankValue(value: unknown): boolean {
  return value === undefined || value === null || value === '';
}

function positiveNumberValue(value: unknown): number | undefined {
  const n = Number(value);
  return Number.isFinite(n) && n > 0 ? n : undefined;
}

function optionalNumberValue(value: unknown): number | undefined {
  if (isBlankValue(value)) return undefined;
  const n = Number(value);
  return Number.isFinite(n) ? n : undefined;
}

function optionalStringValue(value: unknown): string | undefined {
  if (typeof value !== 'string') return undefined;
  const trimmed = value.trim();
  return trimmed ? trimmed : undefined;
}

const RECIPE_OPTION_NUMBER_KEYS = new Set<keyof RecipeOptions>([
  'ctx_size', 'parallel_requests', 'strata_parallel', 'steps', 'cfg_scale', 'width', 'height', 'flow_shift', 'speed', 'octree_resolution', 'triangles',
]);

export function sanitizeRecipeOptions(options: Partial<RecipeOptions> | null | undefined): RecipeOptions {
  const out: RecipeOptions = {};
  if (!options || typeof options !== 'object') return out;
  for (const [rawKey, value] of Object.entries(options)) {
    const key = rawKey === 'sd_cpp_backend' ? 'sd-cpp_backend' : rawKey as keyof RecipeOptions;
    if (isBlankValue(value)) continue;
    if (key === 'merge_args' || key === 'mmproj_enabled') {
      if (typeof value === 'boolean') (out as Record<string, unknown>)[key] = value;
      continue;
    }
    if (RECIPE_OPTION_NUMBER_KEYS.has(key)) {
      const n = optionalNumberValue(value);
      if (n !== undefined) (out as Record<string, unknown>)[key] = n;
      continue;
    }
    if (typeof value === 'string') {
      const str = optionalStringValue(value);
      if (str !== undefined) (out as Record<string, unknown>)[key] = str;
      continue;
    }
    (out as Record<string, unknown>)[key] = value;
  }
  return out;
}

export function sanitizeSamplingParams(params: Partial<SamplingParams> | null | undefined): SamplingParams {
  const out: SamplingParams = {};
  if (!params || typeof params !== 'object') return out;
  for (const key of ['temperature', 'top_p', 'top_k', 'min_p', 'repeat_penalty'] as Array<keyof SamplingParams>) {
    const n = optionalNumberValue(params[key]);
    if (n !== undefined) out[key] = n;
  }
  return out;
}

function sanitizeTuningValues(raw: TuningValues | null | undefined): TuningValues {
  const temperature: NonNullable<TuningValues['temperature']> = {};
  const context: NonNullable<TuningValues['context']> = {};
  const rawTemperature = raw?.temperature && typeof raw.temperature === 'object' ? raw.temperature : {};
  const rawContext = raw?.context && typeof raw.context === 'object' ? raw.context : {};
  for (const hint of ['precise', 'balanced', 'exploratory', 'creative'] as const) {
    const value = optionalNumberValue(rawTemperature[hint]);
    if (value !== undefined && value >= 0) temperature[hint] = value;
  }
  for (const hint of ['small', 'medium', 'large'] as const) {
    const value = positiveNumberValue(rawContext[hint]);
    if (value !== undefined) context[hint] = Math.round(value);
  }
  return {
    ...(Object.keys(temperature).length ? { temperature } : {}),
    ...(Object.keys(context).length ? { context } : {}),
  };
}

function normalizeRecipeName(value: unknown): RecipeName | undefined {
  const rawName = String(value || '').trim().toLowerCase();
  const name = rawName === 'sd_cpp' ? 'sd-cpp' : rawName === 'ryzenai_llm' ? 'ryzenai-llm' : rawName;
  return name || undefined;
}

export function sanitizeModelTuning(raw: Partial<ModelTuning> | null | undefined): ModelTuning {
  const intent_values = sanitizeTuningValues(raw?.intent_values);
  const recipe_options = sanitizeRecipeOptions(raw?.recipe_options || {});
  const sampling = sanitizeSamplingParams(raw?.sampling || {});
  const engine_hint = normalizeRecipeName(raw?.engine_hint);
  return {
    ...(Object.keys(intent_values).length ? { intent_values } : {}),
    recipe_options,
    sampling,
    ...(engine_hint ? { engine_hint } : {}),
    source: raw?.source === 'user' || raw?.source === 'model' || raw?.source === 'optimized' ? raw.source : undefined,
    updated_at: typeof raw?.updated_at === 'string' ? raw.updated_at : undefined,
  };
}

function sanitizeBackendTuning(raw: Partial<BackendTuning> | null | undefined): BackendTuning | null {
  if (!raw || typeof raw !== 'object') return null;
  const args = typeof raw.args === 'string' ? raw.args.trim() : '';
  if (!args) return null;
  return {
    args,
    source: raw.source === 'optimized' ? 'optimized' : 'user',
    ...(typeof raw.updated_at === 'string' && raw.updated_at ? { updated_at: raw.updated_at } : {}),
  };
}

// Backend args are server-owned. These compatibility exports intentionally do
// not persist anything; BackendManager reads/writes /internal/config instead.
export function loadBackendTunings(): Record<string, BackendTuning> {
  return {};
}

export function saveBackendTunings(_tunings: Record<string, BackendTuning>): void {
  emitModelConfigurationEvent();
}

export function backendTuningForKey(_key: string): BackendTuning | null {
  return null;
}

export function saveBackendTuning(
  _key: string,
  _args: string,
  _source: BackendTuning['source'] = 'user',
): void {
  emitModelConfigurationEvent();
}

export function resetBackendTuning(_key: string): void {
  emitModelConfigurationEvent();
}

function isStorageRecord(value: unknown): value is Record<string, unknown> {
  return !!value && typeof value === 'object' && !Array.isArray(value);
}

function hasConcreteTuning(tuning: ModelTuning | null | undefined): boolean {
  return !!tuning && (
    Object.keys(tuning.intent_values?.temperature || {}).length > 0
    || Object.keys(tuning.intent_values?.context || {}).length > 0
    || Object.keys(tuning.sampling || {}).length > 0
    || !!tuning.engine_hint
  );
}

export function loadModelTunings(): Record<string, ModelTuning> {
  try {
    const raw = localStorage.getItem(scopedStorageKey(LS_MODEL_TUNINGS));
    const parsed = raw ? JSON.parse(raw) : {};
    if (!isStorageRecord(parsed)) return {};
    const normalized: Record<string, ModelTuning> = {};
    for (const [storedKey, tuning] of Object.entries(parsed)) {
      if (isStorageRecord(tuning)) {
        const sanitized = sanitizeModelTuning(tuning as Partial<ModelTuning>);
        normalized[storedKey] = { ...sanitized, recipe_options: {} };
      }
    }
    return normalized;
  } catch {
    return {};
  }
}

export function saveModelTunings(tunings: Record<string, ModelTuning>): void {
  // recipe_options is server-owned. Persist only genuinely client-owned model
  // tuning fields; stale recipe_options bytes from older Lemonade App builds are never
  // read, copied forward, migrated, or rewritten.
  const clientOwned: Record<string, Record<string, unknown>> = {};
  for (const [modelName, tuning] of Object.entries(tunings)) {
    const sanitized = sanitizeModelTuning(tuning);
    const localOnly: ModelTuning = { ...sanitized, recipe_options: {} };
    if (!hasConcreteTuning(localOnly)) continue;
    const { recipe_options: _serverOwned, ...persisted } = sanitized;
    clientOwned[modelName] = persisted as Record<string, unknown>;
  }

  localStorage.setItem(scopedStorageKey(LS_MODEL_TUNINGS), JSON.stringify(clientOwned));
  emitModelConfigurationEvent();
}

export function loadModelTuning(modelName: string): ModelTuning | null {
  if (!modelName) return null;
  return loadModelTunings()[modelName] || null;
}

export function saveModelTuning(modelName: string, tuning: Partial<ModelTuning>): void {
  if (!modelName) return;
  const sanitized = sanitizeModelTuning({ ...tuning, source: 'user', updated_at: new Date().toISOString() });
  const localOnly: ModelTuning = { ...sanitized, recipe_options: {} };
  const next = { ...loadModelTunings() };
  if (hasConcreteTuning(localOnly)) next[modelName] = localOnly;
  else delete next[modelName];
  saveModelTunings(next);
}

export function resetModelTuning(modelName: string): void {
  if (!modelName) return;
  const next = { ...loadModelTunings() };
  delete next[modelName];
  saveModelTunings(next);
}

export function hasModelTuning(modelName: string): boolean {
  return hasConcreteTuning(loadModelTuning(modelName));
}

function readNumberFrom(value: unknown, paths: string[][]): number | undefined {
  for (const path of paths) {
    let current: unknown = value;
    for (const key of path) {
      if (!current || typeof current !== 'object') {
        current = undefined;
        break;
      }
      current = (current as Record<string, unknown>)[key];
    }
    const n = Number(current);
    if (Number.isFinite(n) && n > 0) return n;
  }
  return undefined;
}

function readStringFrom(value: unknown, paths: string[][]): string | undefined {
  for (const path of paths) {
    let current: unknown = value;
    for (const key of path) {
      if (!current || typeof current !== 'object') {
        current = undefined;
        break;
      }
      current = (current as Record<string, unknown>)[key];
    }
    const str = optionalStringValue(current);
    if (str !== undefined) return str;
  }
  return undefined;
}

function recipesForModel(model: ModelInfo | null | undefined): unknown[] {
  return Array.isArray(model?.recipes) ? model.recipes : [];
}

function recipeName(recipe: unknown): string {
  if (!recipe || typeof recipe !== 'object') return '';
  const record = recipe as Record<string, unknown>;
  const name = String(record.recipe || record.name || record.id || '').trim().toLowerCase();
  return name === 'sd_cpp' ? 'sd-cpp' : name === 'ryzenai_llm' ? 'ryzenai-llm' : name;
}

function activeRecipeName(model: ModelInfo | null | undefined): string {
  const rawDirect = String((model as Record<string, unknown> | null | undefined)?.recipe || '').trim().toLowerCase();
  const direct = rawDirect === 'sd_cpp' ? 'sd-cpp' : rawDirect === 'ryzenai_llm' ? 'ryzenai-llm' : rawDirect;
  if (direct) return direct;
  return recipeName(recipesForModel(model)[0]);
}

export function modelSupportsContextSize(model: ModelInfo | null | undefined, systemInfo?: unknown): boolean {
  if (!model || capabilityFromModelInfo(model) !== 'chat') return false;
  return recipeUsesContextSize(systemInfo, activeRecipeName(model)) ?? true;
}

function readNumberFromActiveRecipe(model: ModelInfo | null | undefined, paths: string[][]): number | undefined {
  const recipes = recipesForModel(model);
  const active = activeRecipeName(model);
  if (active) {
    for (const recipe of recipes) {
      if (recipeName(recipe) === active) {
        const value = readNumberFrom(recipe, paths);
        if (value) return value;
      }
    }
  }
  for (const recipe of recipes) {
    const value = readNumberFrom(recipe, paths);
    if (value) return value;
  }
  return undefined;
}

function readStringFromActiveRecipe(model: ModelInfo | null | undefined, paths: string[][]): string | undefined {
  const recipes = recipesForModel(model);
  const active = activeRecipeName(model);
  if (active) {
    for (const recipe of recipes) {
      if (recipeName(recipe) === active) {
        const value = readStringFrom(recipe, paths);
        if (value !== undefined) return value;
      }
    }
  }
  for (const recipe of recipes) {
    const value = readStringFrom(recipe, paths);
    if (value !== undefined) return value;
  }
  return undefined;
}

function readNumberFromModelOrRecipe(model: ModelInfo | null | undefined, paths: string[][]): number | undefined {
  return readNumberFrom(model, paths) ?? readNumberFromActiveRecipe(model, paths);
}

function readStringFromModelOrRecipe(model: ModelInfo | null | undefined, paths: string[][]): string | undefined {
  return readStringFrom(model, paths) ?? readStringFromActiveRecipe(model, paths);
}

const MAX_CONTEXT_PATHS = [
  ['max_context_window'], ['max_ctx_size'], ['max_ctx'], ['context_window'], ['context_length'], ['max_sequence_length'],
  ['metadata', 'max_context_window'], ['metadata', 'context_length'],
  ['recipe_options', 'max_context_window'], ['recipe_options', 'max_ctx_size'], ['recipe_options', 'max_ctx'],
  ['options', 'max_context_window'], ['options', 'max_ctx_size'], ['options', 'max_ctx'],
];

const DEFAULT_CONTEXT_PATHS = [
  ['recipe_options', 'ctx_size'], ['options', 'ctx_size'], ['ctx_size'], ['n_ctx'],
];

export function modelContextSize(model: ModelInfo | null | undefined, fallbackCtxSize?: unknown): number {
  const maximum = readNumberFromModelOrRecipe(model, MAX_CONTEXT_PATHS);
  if (maximum) return Math.round(maximum);
  const configured = readNumberFromModelOrRecipe(model, DEFAULT_CONTEXT_PATHS);
  if (configured) return Math.round(configured);
  const fallback = Number(fallbackCtxSize);
  return Number.isFinite(fallback) && fallback > 0 ? Math.round(fallback) : DEFAULT_CONTEXT_SIZE;
}

export function modelDefaultContextSize(model: ModelInfo | null | undefined, fallbackCtxSize?: unknown): number {
  const configured = readNumberFromModelOrRecipe(model, DEFAULT_CONTEXT_PATHS);
  return Math.min(Math.round(configured || Number(fallbackCtxSize) || DEFAULT_CONTEXT_SIZE), modelContextSize(model, fallbackCtxSize));
}

export function modelDefaultRecipeOptions(model: ModelInfo | null | undefined, fallbackCtxSize?: unknown): RecipeOptions {
  if (!model) return {};
  const recipe = activeRecipeName(model);
  const capability = capabilityFromModelInfo(model);
  const out: RecipeOptions = {};
  const ctx = modelDefaultContextSize(model, fallbackCtxSize);

  if (capability === 'chat') out.ctx_size = ctx;

  const backend = readStringFromModelOrRecipe(model, [
    ['recipe_options', 'backend'], ['options', 'backend'], ['backend'], ['default_backend'], ['recommended_backend'],
  ]);

  if (recipe === 'llamacpp' || recipe === '') {
    out.ctx_size = ctx;
    out.llamacpp_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'llamacpp_backend'], ['options', 'llamacpp_backend'], ['llamacpp_backend'],
    ]) ?? backend;
    out.llamacpp_device = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'llamacpp_device'], ['options', 'llamacpp_device'], ['llamacpp_device'], ['device'],
    ]);
    out.llamacpp_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'llamacpp_args'], ['options', 'llamacpp_args'], ['llamacpp_args'], ['args'],
    ]);
  }
  if (recipe === 'llamacpp' || recipe === '' || recipe === 'gufo' || recipe === 'loom') {
    out.parallel_requests = readNumberFromModelOrRecipe(model, [
      ['recipe_options', 'parallel_requests'], ['options', 'parallel_requests'], ['parallel_requests'],
    ]);
  }
  if (recipe === 'flm') {
    out.ctx_size = ctx;
    out.flm_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'flm_args'], ['options', 'flm_args'], ['flm_args'], ['args'],
    ]);
  }
  if (recipe === 'strata') {
    out.strata_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'strata_backend'], ['options', 'strata_backend'], ['strata_backend'],
    ]) ?? backend;
    out.strata_parallel = readNumberFromModelOrRecipe(model, [
      ['recipe_options', 'strata_parallel'], ['options', 'strata_parallel'], ['strata_parallel'],
    ]);
    out.strata_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'strata_args'], ['options', 'strata_args'], ['strata_args'], ['args'],
    ]);
  }
  if (recipe === 'vllm') {
    out.ctx_size = ctx;
    out.vllm_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'vllm_backend'], ['options', 'vllm_backend'], ['vllm_backend'],
    ]) ?? backend;
    out.vllm_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'vllm_args'], ['options', 'vllm_args'], ['vllm_args'], ['args'],
    ]);
  }
  if (recipe === 'ryzenai-llm') out.ctx_size = ctx;

  if (capability === 'image') {
    out.steps = readNumberFromModelOrRecipe(model, [['recipe_options', 'steps'], ['sample_params', 'steps'], ['sample_steps'], ['steps']]);
    out.cfg_scale = readNumberFromModelOrRecipe(model, [['recipe_options', 'cfg_scale'], ['sample_params', 'cfg_scale'], ['sample_params', 'guidance', 'txt_cfg'], ['txt_cfg'], ['cfg_scale']]);
    out.width = readNumberFromModelOrRecipe(model, [['recipe_options', 'width'], ['sample_params', 'width'], ['width']]);
    out.height = readNumberFromModelOrRecipe(model, [['recipe_options', 'height'], ['sample_params', 'height'], ['height']]);
  }
  if (recipe === 'sd-cpp') {
    out['sd-cpp_backend'] = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'sd-cpp_backend'], ['options', 'sd-cpp_backend'], ['sd-cpp_backend'],
    ]) ?? backend;
    out['sd-cpp_device'] = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'sd-cpp_device'], ['options', 'sd-cpp_device'], ['sd-cpp_device'],
    ]);
    out.sampling_method = readStringFromModelOrRecipe(model, [['recipe_options', 'sampling_method'], ['sample_params', 'sampling_method'], ['sampling_method']]);
    out.flow_shift = readNumberFromModelOrRecipe(model, [['recipe_options', 'flow_shift'], ['sample_params', 'flow_shift'], ['flow_shift']]);
    out.sdcpp_args = readStringFromModelOrRecipe(model, [['recipe_options', 'sdcpp_args'], ['options', 'sdcpp_args'], ['sdcpp_args'], ['args']]);
  }

  if (recipe === 'thenoise') {
    out.thenoise_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'thenoise_backend'], ['options', 'thenoise_backend'], ['thenoise_backend'],
    ]) ?? backend;
    out.thenoise_device = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'thenoise_device'], ['options', 'thenoise_device'], ['thenoise_device'],
    ]);
  }
  if (recipe === 'moonshine') {
    out.moonshine_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'moonshine_backend'], ['options', 'moonshine_backend'], ['moonshine_backend'],
    ]) ?? backend;
    out.moonshine_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'moonshine_args'], ['options', 'moonshine_args'], ['moonshine_args'], ['args'],
    ]);
  }
  if (recipe === 'whispercpp') {
    out.whispercpp_backend = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'whispercpp_backend'], ['options', 'whispercpp_backend'], ['whispercpp_backend'],
    ]) ?? backend;
    out.whispercpp_args = readStringFromModelOrRecipe(model, [
      ['recipe_options', 'whispercpp_args'], ['options', 'whispercpp_args'], ['whispercpp_args'], ['args'],
    ]);
  }

  if (recipe === 'acestep' || recipe === 'thinksound') {
    if (recipe === 'acestep') out.acestep_backend = readStringFromModelOrRecipe(model, [['recipe_options', 'acestep_backend'], ['options', 'acestep_backend'], ['acestep_backend']]) ?? backend;
    if (recipe === 'acestep') out.acestep_device = readStringFromModelOrRecipe(model, [['recipe_options', 'acestep_device'], ['options', 'acestep_device'], ['acestep_device']]);
    if (recipe === 'thinksound') out.thinksound_backend = readStringFromModelOrRecipe(model, [['recipe_options', 'thinksound_backend'], ['options', 'thinksound_backend'], ['thinksound_backend']]) ?? backend;
    if (recipe === 'thinksound') out.thinksound_device = readStringFromModelOrRecipe(model, [['recipe_options', 'thinksound_device'], ['options', 'thinksound_device'], ['thinksound_device']]);
  }

  if (recipe === 'trellis') {
    out.trellis_backend = readStringFromModelOrRecipe(model, [['recipe_options', 'trellis_backend'], ['options', 'trellis_backend'], ['trellis_backend']]) ?? backend;
    out.trellis_device = readStringFromModelOrRecipe(model, [['recipe_options', 'trellis_device'], ['options', 'trellis_device'], ['trellis_device']]);
  }

  if (capability === 'tts' || recipe === 'kokoro' || recipe === 'openmoss') {
    if (recipe === 'openmoss') out.openmoss_backend = readStringFromModelOrRecipe(model, [['recipe_options', 'openmoss_backend'], ['options', 'openmoss_backend'], ['openmoss_backend']]) ?? backend;
    if (recipe === 'openmoss') out.openmoss_device = readStringFromModelOrRecipe(model, [['recipe_options', 'openmoss_device'], ['options', 'openmoss_device'], ['openmoss_device']]);
    out.voice = readStringFromModelOrRecipe(model, [['recipe_options', 'voice'], ['sample_params', 'voice'], ['default_voice'], ['voice']]);
    out.speed = readNumberFromModelOrRecipe(model, [['recipe_options', 'speed'], ['sample_params', 'speed'], ['default_speed'], ['speed']]);
  }

  return sanitizeRecipeOptions(out);
}

export function modelDefaultSampling(model: ModelInfo | null | undefined): SamplingParams {
  if (!model) return {};
  return sanitizeSamplingParams({
    temperature: readNumberFrom(model, [['sampling', 'temperature'], ['sample_params', 'temperature'], ['recipe_options', 'temperature'], ['temperature']]),
    top_p: readNumberFrom(model, [['sampling', 'top_p'], ['sample_params', 'top_p'], ['recipe_options', 'top_p'], ['top_p']]),
    top_k: readNumberFrom(model, [['sampling', 'top_k'], ['sample_params', 'top_k'], ['recipe_options', 'top_k'], ['top_k']]),
    repeat_penalty: readNumberFrom(model, [['sampling', 'repeat_penalty'], ['sample_params', 'repeat_penalty'], ['recipe_options', 'repeat_penalty'], ['repeat_penalty']]),
  });
}

function sourceMapForRecipe(options: RecipeOptions, source: TuningValueSource): Partial<Record<keyof RecipeOptions, TuningValueSource>> {
  return Object.fromEntries(Object.keys(options).map(key => [key, source])) as Partial<Record<keyof RecipeOptions, TuningValueSource>>;
}

function sourceMapForSampling(params: SamplingParams, source: TuningValueSource): Partial<Record<keyof SamplingParams, TuningValueSource>> {
  return Object.fromEntries(Object.keys(params).map(key => [key, source])) as Partial<Record<keyof SamplingParams, TuningValueSource>>;
}

function tuningContextCeiling(tuning: Partial<ModelTuning> | null | undefined): number {
  if (!tuning) return 0;
  const values = [
    tuning.recipe_options?.ctx_size,
    ...Object.values(tuning.intent_values?.context || {}),
  ].map(Number).filter(value => Number.isFinite(value) && value > 0);
  return values.length ? Math.max(...values) : 0;
}

function resolvedMaximumContext(
  model: ModelInfo | null | undefined,
  fallbackCtxSize: unknown,
  ...tunings: Array<Partial<ModelTuning> | null | undefined>
): number {
  return Math.max(modelContextSize(model, fallbackCtxSize), ...tunings.map(tuningContextCeiling));
}

export function modelBaseTuningForModel(model: ModelInfo | null | undefined, fallbackCtxSize?: unknown): ModelTuning {
  return {
    recipe_options: modelDefaultRecipeOptions(model, fallbackCtxSize),
    sampling: modelDefaultSampling(model),
    source: 'model',
  };
}

export function effectiveModelTuningForModel(
  modelName: string,
  model: ModelInfo | null | undefined,
  fallbackCtxSize?: unknown,
): ResolvedModelTuning {
  const user = loadModelTuning(modelName);
  const maxContext = resolvedMaximumContext(model, fallbackCtxSize, user);
  const recipe_options = modelDefaultRecipeOptions(model, fallbackCtxSize);
  const sampling = modelDefaultSampling(model);
  const recipeSources = sourceMapForRecipe(recipe_options, 'built_in');
  const samplingSources = sourceMapForSampling(sampling, 'built_in');

  if (user) {
    Object.assign(recipe_options, user.recipe_options || {});
    Object.assign(sampling, user.sampling || {});
    Object.assign(recipeSources, sourceMapForRecipe(user.recipe_options || {}, user.source === 'optimized' ? 'optimized' : 'custom'));
    Object.assign(samplingSources, sourceMapForSampling(user.sampling || {}, user.source === 'optimized' ? 'optimized' : 'custom'));
  }

  return {
    tuning: {
      recipe_options: sanitizeRecipeOptions(recipe_options),
      sampling: sanitizeSamplingParams(sampling),
      engine_hint: user?.engine_hint || (activeRecipeName(model) as RecipeName) || 'auto',
      source: user ? (user.source === 'optimized' ? 'optimized' : 'user') : 'model',
      updated_at: user?.updated_at,
    },
    max_context: maxContext,
    thinking_mode: 'normal',
    sources: {
      recipe_options: recipeSources,
      sampling: samplingSources,
      thinking_mode: 'generic',
    },
  };
}

function pickRecipeOptions(options: RecipeOptions, keys: Array<keyof RecipeOptions>): RecipeOptions {
  const picked: RecipeOptions = {};
  for (const key of keys) {
    const value = options[key];
    if (value !== undefined && value !== '') (picked as Record<string, unknown>)[key] = value;
  }
  return picked;
}

export function recipeOptionsForCapability(
  options: RecipeOptions,
  capability: ModelCapability | 'all' | 'vision' | 'code' | 'transcription',
): RecipeOptions {
  if (!options || Object.keys(options).length === 0) return {};
  switch (capability) {
    case 'image':
      return pickRecipeOptions(options, ['sd-cpp_backend', 'sd-cpp_device', 'thenoise_backend', 'thenoise_device', 'steps', 'cfg_scale', 'width', 'height', 'sampling_method', 'flow_shift', 'sdcpp_args', 'merge_args']);
    case 'audio':
    case 'transcription':
      return pickRecipeOptions(options, ['whispercpp_backend', 'whispercpp_args', 'moonshine_backend', 'moonshine_args', 'merge_args']);
    case 'audio-generation':
      return pickRecipeOptions(options, ['acestep_backend', 'acestep_device', 'thinksound_backend', 'thinksound_device', 'merge_args']);
    case 'tts':
      return pickRecipeOptions(options, ['openmoss_backend', 'openmoss_device', 'voice', 'speed', 'merge_args']);
    case 'model3d':
      return pickRecipeOptions(options, ['trellis_backend', 'trellis_device', 'merge_args']);
    case 'embedding':
    case 'reranking':
    case 'chat':
    case 'vision':
    case 'code':
      return pickRecipeOptions(options, ['ctx_size', 'parallel_requests', 'llamacpp_backend', 'llamacpp_device', 'llamacpp_args', 'mmproj_enabled', 'flm_args', 'vllm_backend', 'vllm_args', 'strata_backend', 'strata_parallel', 'strata_args', 'merge_args']);
    case 'all':
    default:
      return { ...options };
  }
}

export interface BackendResolutionContext {
  explicitOptions?: RecipeOptions | null;
  modelOptions?: RecipeOptions | null;
  systemInfo?: Record<string, unknown> | null;
}

export interface ActiveBackendTuning {
  key: string;
  recipe: string;
  backend: string;
  tuning: BackendTuning;
}

function normalizeBackendValue(value: unknown): string | undefined {
  if (typeof value !== 'string') return undefined;
  const trimmed = value.trim().toLowerCase();
  return trimmed ? trimmed : undefined;
}

function recipeDefaultBackend(systemInfo: Record<string, unknown> | null | undefined, recipe: string): string | undefined {
  const recipes = (systemInfo?.recipes ?? null) as Record<string, { default_backend?: unknown }> | null;
  return normalizeBackendValue(
    recipes && Object.prototype.hasOwnProperty.call(recipes, recipe) ? recipes[recipe]?.default_backend : undefined);
}

function backendFieldFromSystemInfo(
  systemInfo: Record<string, unknown> | null | undefined,
  recipe: string,
): keyof RecipeOptions | undefined {
  const explicit = recipeOptionFieldFromSystemInfo(
    systemInfo,
    recipe,
    option => option.type_name === 'BACKEND',
  );
  const recipes = (systemInfo?.recipes ?? null) as Record<string, { selectable_backend?: unknown }> | null;
  const normalizedRecipe = String(recipe || '').trim().toLowerCase();
  const selectable = Boolean(recipes && Object.prototype.hasOwnProperty.call(recipes, normalizedRecipe)
    && recipes[normalizedRecipe]?.selectable_backend === true);
  const name = resolveBackendOptionName(normalizedRecipe, explicit, selectable);
  return name ? name as keyof RecipeOptions : undefined;
}

function concreteBackendForRecipe(
  recipe: string,
  explicitOptions: RecipeOptions | null | undefined,
  modelOptions: RecipeOptions | null | undefined,
  systemInfo: Record<string, unknown> | null | undefined,
): string | undefined {
  const field = backendFieldFromSystemInfo(systemInfo, recipe);
  return (field ? normalizeBackendValue(explicitOptions?.[field]) : undefined)
    ?? (field ? normalizeBackendValue(modelOptions?.[field]) : undefined)
    ?? recipeDefaultBackend(systemInfo, recipe);
}

export function activeBackendTuningForModel(
  model?: ModelInfo | null,
  ctx?: BackendResolutionContext,
): ActiveBackendTuning | null {
  if (!model) return null;
  const tunings = loadBackendTunings();
  if (Object.keys(tunings).length === 0) return null;

  const recipes: string[] = [];
  const active = String((model as Record<string, unknown>).recipe || '').trim().toLowerCase();
  if (active) recipes.push(active);
  for (const recipe of recipesForModel(model)) {
    const name = recipeName(recipe);
    if (name && !recipes.includes(name)) recipes.push(name);
  }

  for (const recipe of recipes) {
    if (!backendSupportsArgs(recipe, ctx?.systemInfo)) continue;
    const backend = concreteBackendForRecipe(recipe, ctx?.explicitOptions, ctx?.modelOptions, ctx?.systemInfo);
    if (!backend) continue;
    const key = `${recipe}:${backend}`;
    const tuning = tunings[key];
    if (tuning) return { key, recipe, backend, tuning };
  }
  return null;
}

export function recipeOptionsForModel(
  modelName: string,
  model?: ModelInfo | null,
  explicitOptions?: RecipeOptions | null,
  systemInfo?: Record<string, unknown> | null,
): RecipeOptions | undefined {
  const capability = model ? capabilityFromModelInfo(model) : undefined;
  const directTuning = loadModelTuning(modelName);
  const modelOptions = model
    ? recipeOptionsForCapability(directTuning?.recipe_options || {}, capability!)
    : (directTuning?.recipe_options || {});
  const backendTuning = activeBackendTuningForModel(model, {
    explicitOptions,
    modelOptions,
    systemInfo,
  });
  const backendOptions: RecipeOptions = {};
  if (backendTuning) {
    const field = backendArgsFieldForRecipe(backendTuning.recipe, systemInfo);
    if (field) (backendOptions as Record<string, unknown>)[field] = backendTuning.tuning.args;
  }

  const merged: RecipeOptions = { ...backendOptions, ...modelOptions };
  const sessionOverride = getSessionArgsOverride(modelName);
  if (sessionOverride) {
    const field = backendArgsFieldForRecipe(sessionOverride.recipe, systemInfo);
    if (field) {
      (merged as Record<string, unknown>)[field] = sessionOverride.args;
      merged.merge_args = false;
    }
  }
  Object.assign(merged, explicitOptions || {});
  return Object.keys(merged).length > 0 ? merged : undefined;
}

export type ChatRequestOptions = SamplingParams;

export function samplingForModel(modelName: string, _model?: ModelInfo | null): ChatRequestOptions {
  return { ...(loadModelTuning(modelName)?.sampling || {}) };
}
