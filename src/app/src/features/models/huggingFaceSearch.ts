export const HUGGING_FACE_SEARCH_LIMIT = 12;

const EXCLUDED_RECIPES = new Set(['sd-cpp', 'whispercpp', 'moonshine']);

interface HuggingFaceVariantResult {
  recipe?: string;
  variants?: unknown[];
}

interface HuggingFaceRepositoryMetadata {
  tags?: string[];
  siblings?: Array<{ rfilename?: string }>;
}

/**
 * Whether lemond reported installable variants for a backend that can run on
 * the connected server. /pull/variants recognizes the repository's files, so
 * image and transcription repositories it classifies are installable too.
 */
export function isCompatibleHuggingFaceVariantResult(
  result: HuggingFaceVariantResult | null | undefined,
  canRun: (recipe: string) => boolean = () => true,
): boolean {
  if (!result?.variants?.length || !result.recipe) return false;
  return canRun(String(result.recipe).trim().toLowerCase());
}

/**
 * Whether repository metadata can still identify a row /pull/variants could
 * not: only FastFlowLM and ONNX repositories are recognized that way, so any
 * other row would spend a huggingface.co request to learn nothing.
 */
export function wantsHuggingFaceBackendDetection(result: { id: string; tags?: string[] }): boolean {
  const tags = (result.tags || []).map(tag => tag.toLowerCase());
  return result.id.toLowerCase().startsWith('fastflowlm/') || tags.includes('flm') || tags.includes('onnx');
}

export function isCompatibleHuggingFaceRecipe(recipe: string | null | undefined): boolean {
  return Boolean(recipe) && !EXCLUDED_RECIPES.has(String(recipe).trim().toLowerCase());
}

export function detectHuggingFaceBackendFromMetadata(
  modelId: string,
  metadata: HuggingFaceRepositoryMetadata,
): string | null {
  const id = modelId.toLowerCase();
  const tags = (metadata.tags || []).map(tag => tag.toLowerCase());
  const files = (metadata.siblings || [])
    .map(sibling => String(sibling.rfilename || '').toLowerCase())
    .filter(Boolean);

  if (id.startsWith('fastflowlm/') || tags.includes('flm') || files.some(file => file.endsWith('.flm'))) {
    return 'flm';
  }
  if (id.includes('moonshine') && files.some(file => file.endsWith('.onnx'))) {
    return 'moonshine';
  }
  if (files.some(file => file.endsWith('.onnx') || file.endsWith('.onnx_data'))) {
    return 'ryzenai-llm';
  }
  if ((tags.includes('whisper') || id.includes('whisper')) && files.some(file => file.endsWith('.bin'))) {
    return 'whispercpp';
  }
  if (tags.includes('stable-diffusion')
    || tags.includes('text-to-image')
    || id.includes('stable-diffusion')
    || id.includes('flux')) {
    return 'sd-cpp';
  }
  return null;
}

export async function detectHuggingFaceBackend(
  modelId: string,
  signal?: AbortSignal,
): Promise<string | null> {
  const response = await fetch(`https://huggingface.co/api/models/${modelId}`, { signal });
  if (!response.ok) throw new Error(`Failed to inspect Hugging Face repository (${response.status})`);
  return detectHuggingFaceBackendFromMetadata(modelId, await response.json());
}

export function isStrataGguf(file: string, models: ModelInfo[], backends: string[]): boolean {
  const basename = file.split(/[\\/:]/).pop();
  return /\.gguf$/i.test(file) && models.some(model => model.recipe === 'strata'
    && String(model.checkpoint || '').split(/[\\/:]/).pop() === basename
    && model.supported_backends?.some(backend => backends.includes(backend)));
}
import type { ModelInfo } from '../../api';
