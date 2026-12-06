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

// Concurrent refreshes may not overwrite the newest system-info snapshot.
assert.match(source, /const requestId = \+\+systemInfoRequestRef\.current/);
assert.match(source, /requestId === systemInfoRequestRef\.current/);

// Regression: never tell the user to remove a binary based on a stale snapshot.
assert.doesNotMatch(source, /existing binary may need to be removed manually/);

// vLLM is one card with two selectable, mutually exclusive installs.
assert.match(source, /installedVllmVariant\(sysInfo\)/);
assert.match(source, /setRequestedVllmVariant\(selectedBackend === 'rocm' \? 'omni-rocm' : 'rocm'\)/);
assert.match(source, /handleInstall\(recipe, selectedBackend\)/);
assert.match(source, /handleUninstall\(recipe, isVllmRocm \? 'rocm' : backend\)/);
assert.match(source, /Switch to Omni version/);
assert.match(source, /Switch to normal version/);
assert.match(source, /function compactVllmVersion/);
assert.match(source, /compactVllmVersion\(version\)/);
assert.doesNotMatch(source, /t\('Omni enabled'\)/);

const cppBackend = fs.readFileSync(path.resolve(__dirname, '../../cpp/server/backends/vllm/vllm_server.cpp'), 'utf8');
const cppInstaller = fs.readFileSync(path.resolve(__dirname, '../../cpp/server/backend_manager.cpp'), 'utf8');
const cppUninstall = fs.readFileSync(path.resolve(__dirname, '../../cpp/server/routes/lemonade/backends/uninstall.cpp'), 'utf8');
const pinInfo = JSON.parse(fs.readFileSync(path.resolve(__dirname, '../../cpp/resources/backend_versions.json'), 'utf8'));
const catalog = JSON.parse(fs.readFileSync(path.resolve(__dirname, '../../cpp/resources/server_models.json'), 'utf8'));
assert.match(cppBackend, /vllm_backend == "rocm" && omni_installed/);
assert.doesNotMatch(cppBackend, /install_backend\(vllm::spec\(\)->recipe, "rocm"\)/);
assert.match(cppInstaller, /vllm:rocm-variant/);
assert.match(cppInstaller, /sibling_guard = std::unique_lock<std::mutex>\(vllm_startup_mutex\([\s\S]*?std::try_to_lock\);[\s\S]*?!sibling_guard.owns_lock\(\)/);
assert.match(cppInstaller, /if \(managed_vllm_switch\) \{\s*const std::string replaced[\s\S]*?fs::remove_all\(previous_dir, cleanup_ec\)/);
assert.match(cppInstaller, /std::try_lock\(rocm_guard, omni_guard\) != -1/);
assert.match(cppInstaller, /backend_committed = true;[\s\S]*?fs::remove_all\(previous_dir, cleanup_ec\)/);
assert.match(cppUninstall, /Uninstalling vllm:rocm removes either physical variant/);
assert.match(pinInfo.vllm.rocm, /^vllm-portable-rocm-device-all-/);
assert.match(pinInfo.vllm['omni-rocm'], /^vllm-omni\d+\.\d+\.\d+-rocm-device-all-/);
const omniTag = pinInfo.vllm['omni-rocm'];
const omniHashes = pinInfo.checksums.github['lemonade-sdk/vllm-omni'][omniTag];
for (const [asset, digest] of Object.entries(omniHashes)) {
  assert.ok(asset.startsWith(`${omniTag}-x64.`));
  assert.match(digest, /^sha256:[0-9a-f]{64}$/);
}
assert.ok(omniHashes[`${omniTag}-x64.partcount`]);
assert.equal(Object.keys(omniHashes).length, 7);
assert.match(cppBackend, /params\.repo = "lemonade-sdk\/vllm-omni"/);
assert.match(cppBackend, /params\.filename = version \+ "-x64\.tar\.gz"/);
assert.match(cppBackend, /true, vllm_build_matches/);
assert.match(cppBackend, /UnavailableState\{"update_required", install_error, install_command, true\}/);
for (const name of ['Qwen2.5-Omni-7B-vLLM', 'Qwen2.5-Omni-3B-vLLM',
  'Qwen3-TTS-1.7B-VoiceDesign-vLLM',
  'Fish-Speech-S2-Pro-vLLM']) {
  assert.equal(catalog[name].suggested, true, `${name} must be shown in Models`);
}
assert.equal(catalog['Voxtral-4B-TTS-2603-vLLM'], undefined,
  'Unqualified Voxtral TTS must not be advertised on gfx1151');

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

function runVllmVariantSelectionChecks() {
  const functions = [
    declarationText('backendIsInstalled', 'function'),
    declarationText('installedVllmVariant', 'function'),
    declarationText('vllmVariantInfo', 'function'),
    'module.exports = { installedVllmVariant, vllmVariantInfo };',
  ].join('\n\n');
  const compiled = ts.transpileModule(functions, {
    compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS },
  });
  const module = { exports: {} };
  vm.runInNewContext(compiled.outputText, { module, exports: module.exports });
  const choose = module.exports.installedVllmVariant;
  const info = backends => ({ recipes: { vllm: { backends } } });
  assert.equal(choose(null), null);
  assert.equal(choose(info({ rocm: { state: 'installable' } })), null);
  assert.equal(choose(info({ rocm: { state: 'installed' } })), 'rocm');
  assert.equal(choose(info({ 'omni-rocm': { state: 'installed' } })), 'omni-rocm');
  assert.equal(choose(info({ rocm: { state: 'installed' },
    'omni-rocm': { state: 'update_available' } })), 'omni-rocm');
  const effective = module.exports.vllmVariantInfo;
  const installed = { state: 'installed' };
  const installable = { state: 'installable' };
  const unsupported = { state: 'unsupported' };
  assert.equal(effective({ rocm: installed, 'omni-rocm': installable }, 'omni-rocm', installed).state, 'update_required');
  assert.equal(effective({ rocm: installable, 'omni-rocm': installed }, 'rocm', installable).state, 'update_required');
  assert.equal(effective({ rocm: installable, 'omni-rocm': installable }, 'omni-rocm', installable).state, 'installable');
  assert.equal(effective({ rocm: installed, 'omni-rocm': unsupported }, 'omni-rocm', installed).state, 'unsupported');
  assert.equal(installable.state, 'installable', 'displaying an update must not mutate the actual installation state');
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
        ['fetchInfo', 'handleFlmBuildChange'].includes(node.name.getText(parsed))) {
      callbacks.push(`const ${node.getText(parsed)};`);
    }
    ts.forEachChild(node, visit);
  }
  visit(parsed);
  const module = { exports: {} };
  let config = { flm: { runtime: 'xrt', args: '--pmode 1' } };
  const errors = [];
  vm.runInNewContext(ts.transpileModule(callbacks.join('\n') +
    '\nmodule.exports = { fetchInfo, handleFlmBuildChange };', {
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
    setSavingFlmBuild: () => {},
    friendlyErrorMessage: error => error.message,
    toast: error => errors.push(error),
  });
  return { ...module.exports, config: () => config, errors };
}

async function runConfigFlowChecks() {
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
    const saving = flow.handleFlmBuildChange('hrx');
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
    await flow.handleFlmBuildChange('hrx');
    assert.equal(flow.config().flm.runtime, 'hrx', 'refresh failure preserves the accepted selection');
    assert.deepEqual(flow.errors, ['system-info unavailable']);
  }
}

async function runBehaviorChecks() {
  await runConfigFlowChecks();
  runVllmVariantSelectionChecks();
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
