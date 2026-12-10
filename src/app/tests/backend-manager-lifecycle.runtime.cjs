const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const ts = require('typescript');

const filename = path.resolve(__dirname, '../src/components/BackendManager.tsx');
const source = fs.readFileSync(filename, 'utf8');
const compiled = ts.transpileModule(source, {
  compilerOptions: {
    target: ts.ScriptTarget.ES2022,
    module: ts.ModuleKind.ESNext,
    jsx: ts.JsxEmit.ReactJSX,
  },
  fileName: filename,
  reportDiagnostics: true,
});
const errors = (compiled.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error);
assert.equal(errors.length, 0, errors.map(d => ts.flattenDiagnosticMessageText(d.messageText, '\n')).join('\n'));

const installBlock = source.match(
  /const handleInstall = useCallback[\s\S]*?\n  const handleUninstall = useCallback/,
)?.[0];
assert.ok(installBlock, 'BackendManager handleInstall block not found');

// Job acceptance is not completion. Completion must come from the download store.
assert.match(
  installBlock,
  /const terminalDownloadPromise = waitForBackendDownloadTerminal[\s\S]*?await api\.installBackend\([\s\S]*?const terminalDownload = await terminalDownloadPromise/,
);
assert.match(installBlock, /void terminalDownloadPromise\.catch\(\(\) => undefined\)/);
assert.match(installBlock, /onComplete: \(\) => \{[\s\S]*?downloadStore\.wake\(downloadName, 'backend'\)/);
const onCompleteBlock = installBlock.match(
  /onComplete: \(\) => \{[\s\S]*?\n\s*\},\n\s*onError:/,
)?.[0] || '';
assert.doesNotMatch(onCompleteBlock, /status: 'completed'|still needs update/);

// installBackend reports errors through its callback; capture and rethrow them so
// a failure before the server registers a backend row cannot hang the UI.
assert.match(installBlock, /let installError: Error \| null = null/);
assert.match(installBlock, /onError: \(err\) => \{[\s\S]*?installError = err;[\s\S]*?downloadStore\.wake/);
assert.match(installBlock, /await api\.installBackend[\s\S]*?if \(installError\) throw installError/);
assert.match(installBlock, /terminalDownload\.status === 'error'[\s\S]*?throw new Error/);
assert.match(source, /BACKEND_DOWNLOAD_REGISTRATION_TIMEOUT_MS/);

// Both install and update use the same post-terminal status synchronization.
assert.match(installBlock, /const synced = await syncBackendStatus\(recipe, backend\)/);
assert.match(source, /BACKEND_STATUS_RETRY_DELAYS_MS/);
assert.match(source, /backendActionIsReflected/);

const flmBuildSelector = source.match(
  /recipe === 'flm' && backend === 'npu' && \([\s\S]*?<select[\s\S]*?<\/select>/,
)?.[0];
assert.ok(flmBuildSelector, 'FastFlowLM runtime selector not found');
assert.match(flmBuildSelector, /disabled=\{isInstalling \|\| showBackendProgress \|\| !runtimeConfig\.flm\}/);
assert.doesNotMatch(flmBuildSelector, /info\.state|Uninstall FastFlowLM before changing its build/);
assert.match(flmBuildSelector, /Changing the runtime requires an update before FastFlowLM can run/);
const strataRuntimeSelector = source.match(
  /recipe === 'strata' && variantIndex === 0 && \([\s\S]*?<select[\s\S]*?<\/select>/,
)?.[0];
assert.ok(strataRuntimeSelector, 'Strata runtime selector not found');
assert.match(strataRuntimeSelector, /setStrataRuntimeDraft/);
assert.doesNotMatch(strataRuntimeSelector, /handleRuntimeChange/);
assert.match(strataRuntimeSelector, /disabled=\{isInstalling \|\| showBackendProgress \|\| !runtimeConfig\.strata\}/);
assert.doesNotMatch(strataRuntimeSelector, /runtimeConfig\.flm|handleRuntimeChange\('flm'/);
assert.match(source, /info\.state === 'installable' && !hasStrataRuntimeDraft/);
assert.match(source, /hasStrataRuntimeDraft && info\.state !== 'unsupported'/);
assert.match(
  installBlock,
  /strataRuntime: runtimeSwitch/,
);
assert.match(
  installBlock,
  /if \(runtimeSwitch[\s\S]*?current === runtimeSwitch[\s\S]*?serverGenerationRef\.current === serverGeneration[\s\S]*?api\.baseUrl === serverUrl/,
  'failed Strata updates restore the saved selection only when the server and draft still match',
);
assert.doesNotMatch(installBlock, /handleRuntimeChange\('strata'/);
assert.match(source, /fetchInfo\(false, \{ afterPending: true \}\)/);

// Concurrent refreshes may not overwrite the newest system-info snapshot.
assert.match(source, /const requestId = \+\+systemInfoRequestRef\.current/);
assert.match(source, /requestId === systemInfoRequestRef\.current/);

// Regression: never tell the user to remove a binary based on a stale snapshot.
assert.doesNotMatch(source, /existing binary may need to be removed manually/);

function declarationText(name, kind) {
  const sourceFile = ts.createSourceFile(filename, source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
  let match;
  const visit = node => {
    const kindMatches = kind === 'function' ? ts.isFunctionDeclaration(node) : ts.isClassDeclaration(node);
    if (kindMatches && node.name?.text === name) match = node.getText(sourceFile);
    if (!match) ts.forEachChild(node, visit);
  };
  visit(sourceFile);
  assert.ok(match, `${kind} ${name} not found`);
  return match;
}

function buildRuntimeHelpers(downloadStore) {
  const helperSource = [
    'const BACKEND_DOWNLOAD_REGISTRATION_TIMEOUT_MS = 20;',
    declarationText('BackendDownloadMissingError', 'class'),
    declarationText('BackendDownloadRegistrationTimeoutError', 'class'),
    declarationText('backendActionIsReflected', 'function'),
    declarationText('waitForBackendDownloadTerminal', 'function'),
    'module.exports = { backendActionIsReflected, waitForBackendDownloadTerminal };',
  ].join('\n\n');
  const output = ts.transpileModule(helperSource, {
    compilerOptions: {
      target: ts.ScriptTarget.ES2022,
      module: ts.ModuleKind.CommonJS,
    },
    reportDiagnostics: true,
  });
  const helperErrors = (output.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error);
  assert.equal(helperErrors.length, 0, helperErrors.map(d => ts.flattenDiagnosticMessageText(d.messageText, '\n')).join('\n'));

  const module = { exports: {} };
  const context = {
    module,
    exports: module.exports,
    AbortController,
    Error,
    setTimeout,
    clearTimeout,
    downloadStore,
    cleanString: value => {
      const text = String(value || '').trim();
      return text && text.toLowerCase() !== 'unknown' ? text : '';
    },
    backendDownloadMatches: (download, recipe, backend) => (
      download.downloadType === 'backend'
      && (download.id === `backend:${recipe}:${backend}` || download.modelName === `${recipe}:${backend}`)
    ),
    isDownloadActive: download => download.running === true || download.status === 'downloading',
  };
  vm.runInNewContext(output.outputText, context, { filename: 'backend-manager-lifecycle-helpers.cjs' });
  return module.exports;
}

function createDownloadStore(initialItems) {
  let items = initialItems;
  const listeners = new Set();
  return {
    subscribe(listener) {
      listeners.add(listener);
      listener(items);
      return () => listeners.delete(listener);
    },
    set(nextItems) {
      items = nextItems;
      for (const listener of listeners) listener(items);
    },
  };
}

function backendItem(status, running) {
  return {
    id: 'backend:llamacpp:cpu',
    downloadType: 'backend',
    modelName: 'llamacpp:cpu',
    status,
    running,
  };
}

function deferred() {
  let resolve;
  let reject;
  const promise = new Promise((ok, fail) => { resolve = ok; reject = fail; });
  return { promise, resolve, reject };
}

function configFlow(api, loadSystemInfo = async () => ({})) {
  const parsed = ts.createSourceFile(filename, source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
  const callbacks = [];
  function visit(node) {
    if (ts.isVariableDeclaration(node) &&
        ['fetchInfo', 'handleRuntimeChange'].includes(node.name.getText(parsed))) {
      callbacks.push(`const ${node.getText(parsed)};`);
    }
    ts.forEachChild(node, visit);
  }
  visit(parsed);
  const module = { exports: {} };
  let config = { flm: { runtime: 'xrt', args: '--pmode 1' }, strata: { runtime: 'qwen', args: '--chunk 512' } };
  const errors = [];
  vm.runInNewContext(ts.transpileModule(callbacks.join('\n') +
    '\nmodule.exports = { fetchInfo, handleRuntimeChange };', {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS },
  }).outputText, {
    module,
    api: { healthData: {}, ...api },
    loadSystemInfo,
    useCallback: fn => fn,
    runtimeConfigRequestRef: { current: 0 },
    setRuntimeConfig: value => { config = typeof value === 'function' ? value(config) : value; },
    backendRuntimeRecord: value => value && typeof value === 'object' ? value : null,
    setLoading: () => {},
    setError: error => { if (error) errors.push(error); },
    setSavingRuntime: () => {},
    friendlyErrorMessage: error => error.message,
    toast: error => errors.push(error),
  });
  return { ...module.exports, config: () => config, errors };
}

async function runConfigFlowChecks() {
  {
    const postSave = deferred();
    let changes;
    const systemInfoOptions = [];
    const flow = configFlow({
      setRuntimeConfig: async value => { changes = value; return {}; },
      getRuntimeConfig: () => postSave.promise,
    }, async options => {
      systemInfoOptions.push(options);
      return {};
    });
    const saving = flow.handleRuntimeChange('strata', 'inkling');
    await new Promise(resolve => setImmediate(resolve));
    assert.deepEqual(JSON.parse(JSON.stringify(changes)), { strata_runtime: 'inkling' });
    assert.equal(flow.config().strata.runtime, 'inkling');
    assert.equal(flow.config().strata.args, '--chunk 512');
    assert.equal(flow.config().flm.runtime, 'xrt', 'Strata does not alter FLM runtime selection');
    postSave.resolve(flow.config());
    await saving;
    assert.deepEqual(
      JSON.parse(JSON.stringify(systemInfoOptions)),
      [{ afterPending: true }],
      'runtime confirmation refreshes system-info after earlier requests settle',
    );
  }
  {
    const flow = configFlow({
      setRuntimeConfig: async () => { throw new Error('runtime save rejected'); },
    });
    await flow.handleRuntimeChange('strata', 'inkling');
    assert.equal(flow.config().strata.runtime, 'qwen', 'a failed save preserves the selected runtime');
    assert.deepEqual(flow.errors, ['runtime save rejected']);
  }
  {
    const older = deferred();
    const newer = deferred();
    const responses = [older, newer];
    const flow = configFlow({ getRuntimeConfig: () => responses.shift().promise });
    const first = flow.fetchInfo(false);
    const second = flow.fetchInfo(false);
    newer.resolve({ flm: { runtime: 'hrx' } });
    await second;
    older.resolve({ flm: { runtime: 'xrt' } });
    await first;
    assert.equal(flow.config().flm.runtime, 'hrx', 'older config responses cannot replace newer ones');
  }
  {
    const oldRefresh = deferred();
    const duringSaveRefresh = deferred();
    const postSaveRefresh = deferred();
    const save = deferred();
    const responses = [oldRefresh, duringSaveRefresh, postSaveRefresh];
    const flow = configFlow({
      getRuntimeConfig: () => responses.shift().promise,
      setRuntimeConfig: () => save.promise,
    });
    const beforeSave = flow.fetchInfo(false);
    const saving = flow.handleRuntimeChange('flm', 'hrx');
    const duringSave = flow.fetchInfo(false);
    save.resolve({ updated: { flm: { runtime: 'hrx' } } });
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(flow.config().flm.runtime, 'hrx', 'the accepted runtime is applied before refresh completes');
    assert.equal(flow.config().flm.args, '--pmode 1', 'saving the runtime preserves other settings');
    oldRefresh.resolve({ flm: { runtime: 'xrt' } });
    duringSaveRefresh.resolve({ flm: { runtime: 'xrt' } });
    await Promise.all([beforeSave, duringSave]);
    assert.equal(flow.config().flm.runtime, 'hrx', 'responses from before save completion are invalidated');
    postSaveRefresh.resolve({ flm: { runtime: 'hrx', args: 'refreshed' } });
    await saving;
    assert.equal(flow.config().flm.args, 'refreshed', 'the post-save refresh can update configuration');
  }
  {
    const flow = configFlow({
      setRuntimeConfig: async () => ({}),
      getRuntimeConfig: async () => ({ flm: { runtime: 'hrx' } }),
    }, async () => { throw new Error('system-info unavailable'); });
    await flow.handleRuntimeChange('flm', 'hrx');
    assert.equal(flow.config().flm.runtime, 'hrx', 'refresh failure preserves the accepted selection');
    assert.deepEqual(flow.errors, ['system-info unavailable']);
  }
}

async function runBehaviorChecks() {
  await runConfigFlowChecks();
  {
    const parsed = ts.createSourceFile(filename, source, ts.ScriptTarget.Latest, true, ts.ScriptKind.TSX);
    let initializer;
    function find(node) {
      if (ts.isVariableDeclaration(node) && node.name.getText(parsed) === 'handleInstall') {
        initializer = node.initializer.getText(parsed);
      }
      ts.forEachChild(node, find);
    }
    find(parsed);
    const output = ts.transpileModule(`module.exports = ${initializer};`, {
      compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS },
    }).outputText;
    for (const scenario of ['success', 'failure', 'server-change', 'other-runtime', 'newer-selection']) {
      const install = deferred();
      const terminal = deferred();
      const serverGenerationRef = { current: 0 };
      const messages = [];
      let callbacks;
      let configReads = 0;
      let draft = 'inkling';
      const api = {
        baseUrl: 'server-a',
        installBackend: async (_recipe, _backend, value) => { callbacks = value; await install.promise; },
        getRuntimeConfig: async () => {
          configReads++;
          return { strata: { runtime: scenario === 'other-runtime' ? 'hy4' : 'inkling' } };
        },
      };
      const module = { exports: {} };
      vm.runInNewContext(output, {
        module, api, serverGenerationRef, AbortController,
        useCallback: fn => fn,
        backendKey: (recipe, backend) => `${recipe}:${backend}`,
        backendDownloadName: (recipe, backend) => `${recipe}:${backend}`,
        RECIPE_LABELS: {}, sysInfoRef: { current: null },
        setInstalling: () => {}, strataRuntimeDraft: 'inkling',
        setSavingRuntime: () => {},
        handleRuntimeChange: () => { throw new Error('must not save before install'); },
        setStrataRuntimeDraft: update => {
          draft = typeof update === 'function' ? update(draft) : update;
        },
        runtimeConfigRequestRef: { current: 0 },
        setRuntimeConfig: () => {},
        backendRuntimeRecord: value => value,
        cleanString: value => value || '',
        pendingBackendActionsRef: { current: new Map() },
        downloadStore: { wake: () => {}, refresh: async () => {} },
        waitForBackendDownloadTerminal: () => terminal.promise,
        BackendDownloadMissingError: class BackendDownloadMissingError extends Error {},
        friendlyErrorMessage: error => error.message,
        fetchInfo: async () => {},
        syncBackendStatus: async () => ({ settled: true }),
        toast: message => messages.push(message),
      });
      const pending = module.exports('strata', 'rocm', true);
      assert.equal(callbacks.strataRuntime, 'inkling');
      assert.equal(configReads, 0, 'runtime is not committed by the client before installation');
      if (scenario === 'failure') callbacks.onError(new Error('download failed'));
      if (scenario === 'server-change') {
        serverGenerationRef.current++;
        api.baseUrl = 'server-b';
        draft = 'hy4';
      }
      if (scenario === 'newer-selection') draft = 'hy4';
      install.resolve();
      terminal.resolve({ status: 'completed' });
      await pending;
      assert.equal(
        draft,
        scenario === 'server-change' || scenario === 'newer-selection' ? 'hy4' : null,
        `cleanup restores the saved selection only if the server and draft still match the request (${scenario})`,
      );
      if (scenario === 'failure') assert.match(messages.at(-1), /download failed/);
      if (scenario === 'server-change') {
        assert.equal(configReads, 0);
        assert.match(messages.at(-1), /Server changed/);
      }
      if (scenario === 'other-runtime') assert.match(messages.at(-1), /not activated/);
    }
  }
  {
    const store = createDownloadStore([backendItem('downloading', true)]);
    const { waitForBackendDownloadTerminal } = buildRuntimeHelpers(store);
    const controller = new AbortController();
    const terminal = waitForBackendDownloadTerminal('llamacpp', 'cpu', controller.signal);
    store.set([backendItem('completed', false)]);
    assert.equal((await terminal).status, 'completed');
  }

  {
    const store = createDownloadStore([backendItem('downloading', true)]);
    const { waitForBackendDownloadTerminal } = buildRuntimeHelpers(store);
    const controller = new AbortController();
    const terminal = waitForBackendDownloadTerminal('llamacpp', 'cpu', controller.signal);
    store.set([backendItem('error', false)]);
    assert.equal((await terminal).status, 'error');
  }

  {
    const store = createDownloadStore([backendItem('downloading', true)]);
    const { waitForBackendDownloadTerminal } = buildRuntimeHelpers(store);
    const controller = new AbortController();
    const terminal = waitForBackendDownloadTerminal('llamacpp', 'cpu', controller.signal);
    store.set([]);
    await assert.rejects(terminal, error => error?.name === 'BackendDownloadMissingError');
  }

  {
    const store = createDownloadStore([]);
    const { waitForBackendDownloadTerminal } = buildRuntimeHelpers(store);
    const controller = new AbortController();
    await assert.rejects(
      waitForBackendDownloadTerminal('llamacpp', 'cpu', controller.signal),
      error => error?.name === 'BackendDownloadRegistrationTimeoutError',
    );
  }

  {
    const store = createDownloadStore([backendItem('downloading', true)]);
    const { waitForBackendDownloadTerminal } = buildRuntimeHelpers(store);
    const controller = new AbortController();
    controller.abort(new Error('cancelled by test'));
    await assert.rejects(
      waitForBackendDownloadTerminal('llamacpp', 'cpu', controller.signal),
      /cancelled by test/,
    );
  }

  {
    const store = createDownloadStore([]);
    const { backendActionIsReflected } = buildRuntimeHelpers(store);
    assert.equal(backendActionIsReflected({ state: 'installed', version: '1.0' }, undefined), true);
    assert.equal(
      backendActionIsReflected(
        { state: 'update_available', version: '1.0' },
        { isUpdate: false, initialVersion: '' },
      ),
      true,
    );
    assert.equal(
      backendActionIsReflected(
        { state: 'update_available', version: '1.0' },
        { isUpdate: true, initialVersion: '1.0' },
      ),
      false,
    );
    assert.equal(
      backendActionIsReflected(
        { state: 'update_available', version: '1.1' },
        { isUpdate: true, initialVersion: '1.0' },
      ),
      true,
    );
  }
}

runBehaviorChecks()
  .then(() => console.log('Backend manager lifecycle regression checks passed.'))
  .catch(error => {
    console.error(error);
    process.exitCode = 1;
  });
