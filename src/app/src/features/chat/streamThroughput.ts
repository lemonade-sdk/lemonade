// Tokens-per-second for streamed chat replies.
//
// A stream chunk is not always one token: speculative decoders (MTP, draft
// models) can send every token accepted in one step as a single chunk. Counting
// chunks then under-reports the decode rate by the accepted tokens per step.
//
// The final usage/timings count is exact, so a finished reply uses it, and the
// measured tokens-per-chunk ratio is remembered per model. Live stats of later
// replies scale their chunk count by that ratio. Until a model has a ratio, one
// chunk counts as one token, as before.

export interface RatioStore {
  getItem(key: string): string | null;
  setItem(key: string, value: string): void;
}

const STORAGE_KEY = 'lemonade.chat.tokensPerChunk';
// Short replies give a noisy ratio; a handful of chunks is not a measurement.
const MIN_CHUNKS = 16;
const MIN_RATIO = 0.1;
const MAX_RATIO = 16;

function defaultStore(): RatioStore | null {
  try {
    return typeof localStorage !== 'undefined' ? localStorage : null;
  } catch {
    return null;
  }
}

function readRatios(store: RatioStore | null): Record<string, number> {
  if (!store) return {};
  try {
    const parsed = JSON.parse(store.getItem(STORAGE_KEY) || '{}');
    return parsed && typeof parsed === 'object' ? parsed as Record<string, number> : {};
  } catch {
    return {};
  }
}

export function tokensPerChunk(model: string, store: RatioStore | null = defaultStore()): number {
  const ratio = Number(readRatios(store)[model]);
  return Number.isFinite(ratio) && ratio >= MIN_RATIO && ratio <= MAX_RATIO ? ratio : 1;
}

export function rememberTokensPerChunk(
  model: string,
  chunks: number,
  tokens: number | null,
  store: RatioStore | null = defaultStore(),
): void {
  if (!store || tokens == null || chunks < MIN_CHUNKS || tokens <= 0) return;
  const ratio = tokens / chunks;
  if (!(ratio >= MIN_RATIO && ratio <= MAX_RATIO)) return;
  try {
    const ratios = readRatios(store);
    ratios[model] = Math.round(ratio * 1000) / 1000;
    store.setItem(STORAGE_KEY, JSON.stringify(ratios));
  } catch {
    // Storage full or unavailable: live stats fall back to one token per chunk.
  }
}

export interface ReplyTokens {
  tokens: number;
  reasoningTokens: number;
}

// Content and reasoning token counts for a reply. `exact` is the server's
// completion count (usage or timings) once it has arrived; it covers both
// parts, so it is split in proportion to their chunks.
export function replyTokens(
  contentChunks: number,
  reasoningChunks: number,
  exact: number | null,
  ratio = 1,
): ReplyTokens {
  const chunks = contentChunks + reasoningChunks;
  if (exact != null && exact > 0 && chunks > 0) {
    const reasoningTokens = Math.round(exact * reasoningChunks / chunks);
    return { tokens: exact - reasoningTokens, reasoningTokens };
  }
  return {
    tokens: Math.round(contentChunks * ratio),
    reasoningTokens: Math.round(reasoningChunks * ratio),
  };
}

export function decodeTokensPerSecond(tokens: number, decodeSeconds: number): number {
  return tokens > 0 && decodeSeconds > 0 ? tokens / decodeSeconds : 0;
}
