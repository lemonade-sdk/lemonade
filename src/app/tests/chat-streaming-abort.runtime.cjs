/**
 * Stop -> resend -> the stopped request's tool settles.
 *
 * Tool execution takes no abort signal, so a stopped request keeps running and
 * its callbacks resume long after Stop. By then the user may have sent a new
 * request in the same conversation. Stream state is keyed by conversation, not
 * by request, so the late callbacks must not touch the newer request's state.
 */
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const hookPath = path.join(root, 'src/hooks/useChatStreaming.ts');
const apiPath = path.join(root, 'src/api.ts');

const source = fs.readFileSync(hookPath, 'utf8');

const compiled = ts.transpileModule(source, {
  compilerOptions: {
    target: ts.ScriptTarget.ES2020,
    module: ts.ModuleKind.CommonJS,
    esModuleInterop: true,
  },
  fileName: hookPath,
  reportDiagnostics: true,
});
const errors = (compiled.diagnostics || []).filter(
  diagnostic => diagnostic.category === ts.DiagnosticCategory.Error,
);
assert.equal(
  errors.length,
  0,
  errors.map(diagnostic => ts.flattenDiagnosticMessageText(diagnostic.messageText, '\n')).join('\n'),
);

assert.match(
  source,
  /controllersRef\.current\.get\(convoId\) === controller/,
  'late callbacks must compare ownership against their own controller',
);

/* ── Minimal hook runtime ────────────────────────────────────────────────── */

let slots = [];
let hookIndex = 0;

function useState(initial) {
  const i = hookIndex++;
  if (!(i in slots)) slots[i] = typeof initial === 'function' ? initial() : initial;
  const set = value => { slots[i] = typeof value === 'function' ? value(slots[i]) : value; };
  return [slots[i], set];
}

function useRef(initial) {
  const i = hookIndex++;
  if (!(i in slots)) slots[i] = { current: initial };
  return slots[i];
}

const reactStub = {
  useState,
  useRef,
  useCallback: fn => fn,
  useEffect: () => {},
};
reactStub.default = reactStub;
reactStub.__esModule = true;

/* ── Controllable timers so the token flush is deterministic ─────────────── */

let timers = [];
const windowStub = {
  setTimeout(fn) { timers.push(fn); return timers.length; },
  clearTimeout() {},
};
function runTimers() {
  const pending = timers;
  timers = [];
  for (const fn of pending) fn();
}

/* ── Fake chat completion: the test drives the callbacks ─────────────────── */

const calls = [];
const apiStub = {
  chatCompletion(model, messages, callbacks) {
    calls.push(callbacks);
    return new Promise(() => {});
  },
};

// Load the real implementation: this test checks cancellation while a tool
// settles, so mocking out loop detection would hide integration regressions.
const detectorPath = path.join(root, 'src/hooks/toolLoopDetector.ts');
const detectorCompiled = ts.transpileModule(fs.readFileSync(detectorPath, 'utf8'), {
  compilerOptions: {
    target: ts.ScriptTarget.ES2020,
    module: ts.ModuleKind.CommonJS,
  },
  fileName: detectorPath,
  reportDiagnostics: true,
});
const detectorErrors = (detectorCompiled.diagnostics || []).filter(
  diagnostic => diagnostic.category === ts.DiagnosticCategory.Error,
);
assert.equal(detectorErrors.length, 0);
const detectorModule = { exports: {} };
new Function('exports', 'module', detectorCompiled.outputText)(
  detectorModule.exports, detectorModule,
);

// Exercise the real direct image follow-up helper in this streaming harness.
const directAnalysisPath = path.join(root, 'src/features/images/directImageAnalysis.ts');
const directAnalysisCompiled = ts.transpileModule(fs.readFileSync(directAnalysisPath, 'utf8'), {
  fileName: directAnalysisPath,
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
});
const directAnalysisModule = { exports: {} };
new Function('module', 'exports', directAnalysisCompiled.outputText)(
  directAnalysisModule, directAnalysisModule.exports,
);

/* ── Module wiring ───────────────────────────────────────────────────────── */

const originalWindow = global.window;
const originalReact = require.cache[require.resolve('react')];

global.window = windowStub;
require.cache[apiPath] = { id: apiPath, filename: apiPath, loaded: true, exports: apiStub };
require.cache[require.resolve('react')] = {
  id: require.resolve('react'),
  filename: require.resolve('react'),
  loaded: true,
  exports: reactStub,
};

const hookModule = { exports: {} };
new Function('exports', 'require', 'module', '__filename', '__dirname', compiled.outputText)(
  hookModule.exports,
  request => {
    if (request === 'react') return reactStub;
    if (request === '../api') return apiStub;
    if (request === './toolLoopDetector') return detectorModule.exports;
    if (request === '../features/images/directImageAnalysis') return directAnalysisModule.exports;
    throw new Error(`Unexpected dependency while loading useChatStreaming: ${request}`);
  },
  hookModule,
  hookPath,
  path.dirname(hookPath),
);

const { useChatStreaming } = hookModule.exports;

/* ── Harness ─────────────────────────────────────────────────────────────── */

const tick = () => new Promise(resolve => setImmediate(resolve));

function reset() {
  slots = [];
  hookIndex = 0;
  timers = [];
  calls.length = 0;
}

function render(onDone = () => {}, onError = () => {}) {
  hookIndex = 0;
  return useChatStreaming(onDone, onError);
}

function toolRuntime(execute) {
  return { tools: [{ type: 'function' }], execute };
}

const TOOL_CALL = { id: 'call_1', function: { name: 'pull_model', arguments: '{}' } };

async function startRequestWithPendingTool() {
  const hook = render();
  let settleTool;
  const pending = new Promise((resolve, reject) => { settleTool = { resolve, reject }; });

  hook.send('c1', 'm', [{ role: 'user', content: 'download it' }], toolRuntime(() => pending));
  await tick();

  assert.equal(calls.length, 1, 'the first request must reach chatCompletion');
  calls[0].onToolCalls([TOOL_CALL]);
  await tick();

  return { settleTool };
}

async function main() {

/* ── Case 1: stop, no resend, tool resolves ──────────────────────────────── */
/* The stopped conversation must not come back when the orphaned tool lands.  */
{
  reset();
  const { settleTool } = await startRequestWithPendingTool();

  render().stop('c1');
  assert.equal(render().streamingConvoIds.has('c1'), false, 'Stop must clear the streaming state');

  settleTool.resolve({ content: '{}', tool_call_id: 'call_1' });
  await tick();
  await tick();

  assert.equal(
    render().streamingConvoIds.has('c1'),
    false,
    'a stopped conversation must stay stopped when its orphaned tool finishes',
  );
  assert.equal(calls.length, 1, 'a stopped request must not start a follow-up completion');
}

/* ── Case 2: stop, resend, old tool REJECTS ──────────────────────────────── */
/* The old error path must not tear down the new request.                     */
{
  reset();
  const { settleTool } = await startRequestWithPendingTool();

  render().stop('c1');

  render().send('c1', 'm', [{ role: 'user', content: 'write a story' }], null);
  await tick();
  assert.equal(calls.length, 2, 'the resend must reach chatCompletion');
  const newSignal = calls[1].signal;
  assert.equal(render().streamingConvoIds.has('c1'), true, 'the resend must stream');

  settleTool.reject(new Error('tool blew up'));
  await tick();
  await tick();

  assert.equal(
    render().streamingConvoIds.has('c1'),
    true,
    'a rejected orphaned tool must not clear the new request stream',
  );
  assert.equal(
    newSignal.aborted,
    false,
    'a rejected orphaned tool must not abort the new request controller',
  );
}

/* ── Case 3: stop, resend, old tool RESOLVES ─────────────────────────────── */
/* The old success path must not discard the new request's buffered tokens.   */
{
  reset();
  const { settleTool } = await startRequestWithPendingTool();

  render().stop('c1');

  render().send('c1', 'm', [{ role: 'user', content: 'write a story' }], null);
  await tick();
  const newSignal = calls[1].signal;

  calls[1].onToken('Hello', 'Hello');

  settleTool.resolve({ content: '{}', tool_call_id: 'call_1' });
  await tick();
  await tick();

  runTimers();

  assert.equal(
    render().getStream('c1')?.content,
    'Hello',
    'a resolved orphaned tool must not discard the new request token buffer',
  );
  assert.equal(
    newSignal.aborted,
    false,
    'a resolved orphaned tool must not abort the new request controller',
  );
}

/* A finished tool result must survive a failed follow-up, including apps and media. */
for (const failure of ['network', 'length', 'attachment', 'parallel']) {
  reset();
  const errors = [];
  const app = { id: 'app1', providerId: 'provider1', tool: { name: 'chart' }, args: {}, result: {} };
  const artifacts = [{ type: 'image', url: 'data:image/png;base64,AAAA' }];
  const runtime = toolRuntime(async tc => {
    if (tc.id === 'sibling') {
      await tick();
      throw new Error('Sibling tool failed');
    }
    return {
      role: 'tool', tool_call_id: tc.id, content: '{}', displayResult: 'App ready',
      app, artifacts,
      ...(failure === 'attachment' ? { attachImageIds: ['missing-image'] } : {}),
    };
  });
  const dones = [];
  const hook = render((...args) => dones.push(args), (...args) => errors.push(args));
  const sent = hook.send('c1', 'm', [{ role: 'user', content: 'show chart' }], runtime);
  await tick();
  const toolCalls = [TOOL_CALL];
  if (failure === 'parallel') toolCalls.push({ id: 'sibling', function: { name: 'other', arguments: '{}' } });
  const completed = calls[0].onToolCalls(toolCalls);
  await tick();
  if (failure === 'network' || failure === 'length') {
    assert.equal(calls.length, 2, 'The completed tool must reach the follow-up');
    if (failure === 'network') calls[1].onError(new Error('Network failed'));
    else calls[1].onDone({ content: '', finishReason: 'length' });
  }
  await completed;
  await sent;
  if (failure === 'length') {
    // Since #4415 a length finish with usable output is delivered as a warning via onDone.
    assert.equal(dones.length, 1, `${failure}: completion delivered with warning`);
    assert.equal(dones[0][0], 'c1');
    assert.ok(typeof dones[0][3] === 'string' && dones[0][3].length > 0, `${failure}: warning attached`);
    const entry = dones[0][2]?.find(call => call.name === TOOL_CALL.function.name);
    assert.equal(entry?.status, 'done', `${failure}: successful call retained`);
    assert.equal(entry?.app, app, `${failure}: app retained`);
    assert.deepEqual(entry?.artifacts, artifacts, `${failure}: media retained`);
  } else {
    assert.equal(errors.length, 1, `${failure}: one error callback`);
    assert.equal(errors[0][0], 'c1');
    const entry = errors[0][2]?.find(call => call.name === TOOL_CALL.function.name);
    assert.equal(entry?.status, 'done', `${failure}: successful call retained`);
    assert.equal(entry?.app, app, `${failure}: app retained`);
    assert.deepEqual(entry?.artifacts, artifacts, `${failure}: media retained`);
  }
  assert.equal(render().streamingConvoIds.has('c1'), false);
}

}

main().then(() => {
  if (originalReact) require.cache[require.resolve('react')] = originalReact;
  else delete require.cache[require.resolve('react')];
  delete require.cache[apiPath];
  if (originalWindow === undefined) delete global.window;
  else global.window = originalWindow;

  console.log('chat-streaming-abort: all assertions passed');
}, err => {
  console.error(err);
  process.exit(1);
});
