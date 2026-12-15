import type { HFModelResult, ModelRegistryProvider, RegistrySearchResponse } from '../../api';

const PROVIDER_LABELS: Record<ModelRegistryProvider, string> = {
  huggingface: 'Hugging Face',
  modelscope: 'ModelScope',
};

const PROVIDER_ALIASES: Record<string, ModelRegistryProvider> = {
  huggingface: 'huggingface',
  hf: 'huggingface',
  modelscope: 'modelscope',
  ms: 'modelscope',
};

function isRecord(value: unknown): value is Record<string, unknown> {
  return !!value && typeof value === 'object' && !Array.isArray(value);
}

function stringList(value: unknown): string[] | undefined {
  return Array.isArray(value) ? value.filter((item): item is string => typeof item === 'string') : undefined;
}

function optionalString(value: unknown): string | undefined {
  return typeof value === 'string' ? value : undefined;
}

/**
 * The Model Manager's rows for one `/registry/search` answer: one row per
 * repository, and only repositories of the provider that was searched.
 */
export function registrySearchRows(
  payload: RegistrySearchResponse,
  provider: ModelRegistryProvider,
): HFModelResult[] {
  if (payload.error) {
    const message = typeof payload.error === 'string' ? payload.error : payload.error.message;
    throw new Error(message || `${PROVIDER_LABELS[provider]} registry search failed`);
  }
  const rows = new Map<string, HFModelResult>();
  for (const result of Array.isArray(payload.results) ? payload.results : []) {
    const id = typeof result.repository_id === 'string' ? result.repository_id.trim() : '';
    const source = typeof result.source === 'string'
      ? PROVIDER_ALIASES[result.source.trim().toLowerCase()]
      : provider;
    if (!id || source !== provider || rows.has(id)) continue;
    rows.set(id, {
      id,
      modelId: id,
      likes: typeof result.likes === 'number' ? result.likes : 0,
      downloads: typeof result.downloads === 'number' ? result.downloads : 0,
      tags: stringList(result.tags) || [],
      pipeline_tag: optionalString(result.task),
      capabilities: stringList(result.capabilities),
      input_modalities: stringList(result.input_modalities),
      output_modalities: stringList(result.output_modalities),
      model_type: optionalString(result.model_type),
      architecture: optionalString(result.architecture),
      library_name: optionalString(result.library_name),
      metadata: isRecord(result.metadata) ? result.metadata : undefined,
      source: provider,
    });
  }
  return [...rows.values()];
}

const INSTALLED_STATES = new Set(['installed', 'update_available', 'update_required']);

/**
 * Whether models of `recipe` can run on the connected lemond, by the rule lemond
 * itself uses to show catalog models: a core backend this machine supports, or
 * an experimental or guest backend that is installed. Without system info yet
 * the answer is yes, so nothing is hidden by a race.
 */
export function recipeMayRunHere(systemInfo: Record<string, unknown> | null | undefined, recipe: string): boolean {
  if (!systemInfo || !isRecord(systemInfo.recipes)) return true;
  const info = systemInfo.recipes[recipe];
  if (!isRecord(info) || !isRecord(info.backends)) return false;
  return Object.values(info.backends).some(backend => {
    if (!isRecord(backend)) return false;
    const state = String(backend.state || '').trim().toLowerCase();
    if (state === 'unsupported') return false;
    return String(backend.tier || 'core').trim().toLowerCase() === 'core' || INSTALLED_STATES.has(state);
  });
}

export interface PlannedRegistrySearch {
  format?: 'gguf' | 'loom';
  kind?: 'llm' | 'image' | 'transcription';
  limit: number;
}

const EXTRA_SEARCH_LIMIT = 6;

/**
 * The upstream searches one query costs. GGUF repositories are always searched;
 * on Hugging Face each other backend that can run here adds one search for the
 * repositories only it installs, capped smaller because every row is then
 * checked through /pull/variants. ModelScope has no pipeline filter, so a
 * narrow search there would spend a request on mostly discarded rows.
 */
export function plannedRegistrySearches(
  provider: ModelRegistryProvider,
  systemInfo: Record<string, unknown> | null | undefined,
  limit: number,
): PlannedRegistrySearch[] {
  const searches: PlannedRegistrySearch[] = [{ format: 'gguf', limit }];
  if (provider !== 'huggingface') return searches;
  const extra = Math.min(limit, EXTRA_SEARCH_LIMIT);
  if (recipeMayRunHere(systemInfo, 'loom')) searches.push({ format: 'loom', limit: extra });
  if (recipeMayRunHere(systemInfo, 'vllm')) searches.push({ kind: 'llm', limit: extra });
  if (recipeMayRunHere(systemInfo, 'sd-cpp')) searches.push({ kind: 'image', limit: extra });
  if (recipeMayRunHere(systemInfo, 'whispercpp')) searches.push({ kind: 'transcription', limit: extra });
  return searches;
}

/** One answer from several searches: the first one's rows, then each repository the others add. */
export function mergeRegistrySearches(
  primary: RegistrySearchResponse,
  extras: ReadonlyArray<RegistrySearchResponse | null>,
): RegistrySearchResponse {
  const results = [...(primary.results || [])];
  const seen = new Set(results.map(result => result.repository_id));
  for (const extra of extras) {
    for (const result of extra?.results || []) {
      if (seen.has(result.repository_id)) continue;
      seen.add(result.repository_id);
      results.push(result);
    }
  }
  return { ...primary, results };
}

const MISSING_COMPANIONS_MARKER = 'missing companion checkpoints: ';

/**
 * The companion checkpoints lemond reported missing when an image model failed
 * to load because its file holds only the diffusion model.
 */
export function missingCompanionRoles(message: string | null | undefined): string[] {
  const text = String(message || '');
  const at = text.indexOf(MISSING_COMPANIONS_MARKER);
  if (at < 0) return [];
  return text.slice(at + MISSING_COMPANIONS_MARKER.length)
    .split(/[\s,.]+/)
    .filter(role => role === 'text_encoder' || role === 'vae');
}
