const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

const app = path.resolve(__dirname, '..');
const ts = require('typescript');
require.extensions['.ts'] = (mod, filename) => {
  const { outputText } = ts.transpileModule(fs.readFileSync(filename, 'utf8'), {
    compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
    fileName: filename,
  });
  mod._compile(outputText, filename);
};
const config = path.join(app, 'src/modelConfiguration.ts');
require.cache[config] = { exports: { samplingForModel: () => ({}) }, loaded: true };
const { api } = require(path.join(app, 'src/api.ts'));

async function run(events) {
  let now = 100;
  let tick;
  const originalNow = global.performance;
  const originalInterval = global.setInterval;
  const originalClear = global.clearInterval;
  const originalFetch = api._fetch;
  const samples = [];
  global.performance = { now: () => now };
  global.setInterval = fn => { tick = fn; };
  global.clearInterval = () => {};
  const packets = events.slice();
  api._fetch = async (_url, { body }) => {
    assert.equal(body.stream, true);
    assert.equal(body.stream_options.include_usage, true);
    return { body: { getReader: () => ({
      async read() {
        if (!packets.length) return { done: true };
        const [at, payload] = packets.shift();
        now = at;
        tick();
        const events = Array.isArray(payload) ? payload : [payload];
        const data = events.map(event =>
          `data:${typeof event === 'string' ? event : JSON.stringify(event)}\r\n\r\n`,
        ).join('');
        return { done: false, value: new TextEncoder().encode(data) };
      },
    }) } };
  };
  try {
    let stats;
    let error;
    await api.chatCompletion('test', [{ role: 'user', content: 'hello' }], {
      includeUsage: true,
      onStats: value => samples.push(value),
      onDone: value => { stats = value; },
      onError: value => { error = value; },
    });
    if (error) throw error;
    return { stats, samples };
  } finally {
    global.performance = originalNow;
    global.setInterval = originalInterval;
    global.clearInterval = originalClear;
    api._fetch = originalFetch;
  }
}

const delta = (value) => ({ choices: [{ delta: value }] });
const text = [
  [150, delta({ role: 'assistant' })],
  [200, delta({ reasoning_content: 'I should think.' })],
  [400, delta({ content: 'Several tokens are here.' })],
  [700, delta({ content: 'And here.' })],
];

(async () => {
  const { stats, samples } = await run([
    ...text,
    [1200, { choices: [], usage: { prompt_tokens: 41, completion_tokens: 21, completion_tokens_details: { reasoning_tokens: 5 } } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(stats.context.completionTokens, 21);
  assert.equal(stats.tps, '28.9');
  assert.equal(stats.tpsEstimated, true);
  assert.equal(stats.ttft, '100');
  assert.equal(stats.tokens, 16);
  assert.equal(stats.reasoningTokens, 5);
  assert.equal(samples.at(-1).tps.toFixed(1), '28.9');
  assert.ok(samples.some(sample => sample.tps.toFixed(1) === '17.9' && sample.context.completionEstimated));
  assert.equal(samples.at(-1).context.completionEstimated, false);

  const explicit = await run([
    ...text,
    [1200, { timings: { predicted_per_second: 73, predicted_n: 22 } }],
    [1300, { choices: [], usage: { completion_tokens: 21 } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(explicit.stats.tps, '73.0');
  assert.equal(explicit.stats.tpsEstimated, false);
  assert.equal(explicit.stats.tokens + explicit.stats.reasoningTokens, 21);

  const duration = await run([
    ...text,
    [1200, { timings: { predicted_ms: 250, predicted_n: 22 } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(duration.stats.tps, '88.0');
  assert.equal(duration.stats.tpsEstimated, false);

  const usageRate = await run([
    ...text,
    [1200, [{ choices: [], usage: { completion_tokens: 21, decoding_speed_tps: 55 } }, '[DONE]']],
  ]);
  assert.equal(usageRate.stats.tps, '55.0');
  assert.equal(usageRate.samples.at(-1).tps, 55);
  assert.equal(usageRate.samples.at(-1).tpsEstimated, false);

  const noUsage = await run([...text, [2200, '[DONE]']]);
  assert.equal(noUsage.stats.tps, '17.9');
  assert.equal(noUsage.stats.context.completionEstimated, true);

  const oneRead = await run([
    [200, [delta({ content: 'Several tokens' }), delta({ content: ' in one read' })]],
    [700, [{ choices: [], usage: { completion_tokens: 21 } }, '[DONE]']],
  ]);
  assert.equal(oneRead.stats.tps, '0');
  assert.equal(oneRead.stats.tokens, 21);

  const firstBatch = await run([
    [200, [delta({ content: '12345678' }), delta({ content: '9012' })]],
    [700, delta({ content: '3456' })],
    [1000, { choices: [], usage: { completion_tokens: 4 } }],
    [1200, '[DONE]'],
  ]);
  assert.equal(firstBatch.stats.tps, '2.0');

  const zeroUsage = await run([
    ...text,
    [1200, { timings: { predicted_ms: 100, predicted_n: 21 } }],
    [1400, { choices: [], usage: { completion_tokens: 0 } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(zeroUsage.stats.tps, '210.0');
  assert.equal(zeroUsage.stats.context.completionTokens, 21);

  const lateZeroUsage = await run([
    ...text,
    [1200, { usage: { prompt_tokens: 41, completion_tokens: 21, prompt_tokens_details: { cached_tokens: 33 }, completion_tokens_details: { reasoning_tokens: 5 } } }],
    [1400, { usage: { prompt_tokens: 0, completion_tokens: 0, prompt_tokens_details: { cached_tokens: 0 }, completion_tokens_details: { reasoning_tokens: 0 } } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(lateZeroUsage.stats.context.promptTokens, 41);
  assert.equal(lateZeroUsage.stats.context.cachedTokens, 33);
  assert.equal(lateZeroUsage.stats.context.completionTokens, 21);
  assert.equal(lateZeroUsage.stats.reasoningTokens, 5);
  assert.equal(lateZeroUsage.stats.tps, '28.9');
  assert.equal(lateZeroUsage.samples.at(-1).context.completionEstimated, false);

  const lateZeroTiming = await run([
    ...text,
    [1000, { timings: { prompt_n: 8, cache_n: 33, predicted_ms: 100, predicted_n: 21 } }],
    [1200, { timings: { prompt_n: 9 } }],
    [1400, { timings: { prompt_n: 0, cache_n: 0, predicted_n: 0 } }],
    [2200, '[DONE]'],
  ]);
  assert.equal(lateZeroTiming.stats.context.promptTokens, 42);
  assert.equal(lateZeroTiming.stats.context.cachedTokens, 33);
  assert.equal(lateZeroTiming.stats.context.completionTokens, 21);
  assert.equal(lateZeroTiming.stats.tps, '210.0');

  const toolOutput = await run([
    [200, delta({ tool_calls: [{ index: 0, id: 'tool', function: { name: 'lookup' } }] })],
    [400, delta({ tool_calls: [{ index: 0, function: { arguments: '{"key":"value"}' } }] })],
    [450, { choices: [{ delta: {}, finish_reason: 'length' }] }],
    [500, { usage: { completion_tokens: 0 } }],
    [700, '[DONE]'],
  ]);
  assert.ok(Number(toolOutput.stats.tps) > 0);
  assert.equal(toolOutput.stats.context.completionEstimated, true);
  console.log(`Usage-only stream: ${stats.tps} tok/s, ${stats.context.completionTokens} completion tokens`);
  console.log('chat-throughput: all assertions passed');
})().catch(err => { console.error(err); process.exitCode = 1; });
