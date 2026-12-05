/**
 * Streamed tok/s must count tokens, not chunks.
 *
 * Speculative decoders (MTP, draft models) can send several accepted tokens in
 * one SSE chunk. The final stats use the server's exact completion count, and
 * live stats of later replies scale chunks by the ratio measured per model.
 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const helperPath = path.join(root, 'src/features/chat/streamThroughput.ts');
const apiPath = path.join(root, 'src/api.ts');

const output = ts.transpileModule(fs.readFileSync(helperPath, 'utf8'), {
  fileName: helperPath,
  reportDiagnostics: true,
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS, esModuleInterop: true },
});
const errors = (output.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error);
assert.deepEqual(errors.map(d => ts.flattenDiagnosticMessageText(d.messageText, '\n')), [], helperPath);

const moduleRef = { exports: {} };
new Function('module', 'exports', output.outputText)(moduleRef, moduleRef.exports);
const { tokensPerChunk, rememberTokensPerChunk, replyTokens, decodeTokensPerSecond } = moduleRef.exports;

function memoryStore() {
  const items = new Map();
  return { getItem: key => (items.has(key) ? items.get(key) : null), setItem: (key, value) => items.set(key, String(value)) };
}

// No ratio yet: one chunk is one token, as before.
const store = memoryStore();
assert.equal(tokensPerChunk('mtp-model', store), 1);
assert.deepEqual(replyTokens(30, 10, null, 1), { tokens: 30, reasoningTokens: 10 });

// A finished 2-tokens-per-chunk reply: the exact count wins over the chunk count.
const done = replyTokens(60, 20, 160, 1);
assert.deepEqual(done, { tokens: 120, reasoningTokens: 40 });
assert.equal(decodeTokensPerSecond(done.tokens + done.reasoningTokens, 2), 80);

// The finished reply teaches the model's ratio; the next live estimate uses it.
rememberTokensPerChunk('mtp-model', 80, 160, store);
assert.equal(tokensPerChunk('mtp-model', store), 2);
assert.equal(tokensPerChunk('other-model', store), 1, 'ratios are per model');
const live = replyTokens(38, 0, null, tokensPerChunk('mtp-model', store));
assert.equal(decodeTokensPerSecond(live.tokens + live.reasoningTokens, 1), 76);

// One token per chunk (no drafting) stays at 1.
rememberTokensPerChunk('plain-model', 50, 50, store);
assert.equal(tokensPerChunk('plain-model', store), 1);

// Too few chunks, missing counts and absurd ratios do not change the stored ratio.
rememberTokensPerChunk('mtp-model', 4, 40, store);
rememberTokensPerChunk('mtp-model', 80, null, store);
rememberTokensPerChunk('mtp-model', 20, 2000, store);
assert.equal(tokensPerChunk('mtp-model', store), 2);

// Broken storage never throws.
const broken = { getItem: () => '{not json', setItem: () => { throw new Error('quota'); } };
assert.equal(tokensPerChunk('mtp-model', broken), 1);
rememberTokensPerChunk('mtp-model', 80, 160, broken);
assert.equal(tokensPerChunk('mtp-model', null), 1);

// The chat stream must use the helper for both live and final stats.
const api = fs.readFileSync(apiPath, 'utf8');
assert.match(api, /rememberTokensPerChunk\(model, tokenCount \+ reasoningTokenCount, exact\)/);
assert.equal((api.match(/replyTokens\(tokenCount, reasoningTokenCount,/g) || []).length, 2,
  'live and final stats both count tokens through replyTokens');

console.log('stream throughput: ok');
