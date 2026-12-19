const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const apiPath = path.join(root, 'src/api.ts');
const appPath = path.join(root, 'src/App.tsx');
const managerPath = path.join(root, 'src/components/ModelManager.tsx');
const hookPath = path.join(root, 'src/features/models/modelState.ts');

for (const file of [apiPath, appPath, managerPath, hookPath]) {
  const source = fs.readFileSync(file, 'utf8');
  const compiled = ts.transpileModule(source, {
    compilerOptions: {
      target: ts.ScriptTarget.ES2020,
      module: ts.ModuleKind.ESNext,
      jsx: ts.JsxEmit.ReactJSX,
    },
    fileName: file,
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
}

const apiSource = fs.readFileSync(apiPath, 'utf8');
const appSource = fs.readFileSync(appPath, 'utf8');
const managerSource = fs.readFileSync(managerPath, 'utf8');
const hookSource = fs.readFileSync(hookPath, 'utf8');

assert.match(apiSource, /private _modelsRequestInFlight = new Map<[\s\S]*mutationRevision: number; request: Promise<ModelsData>[\s\S]*>\(\)/);
assert.match(apiSource, /private _modelsMutationRevision = 0/);
assert.match(apiSource, /existing\.mutationRevision === mutationRevision/);
assert.match(apiSource, /mutationRevision !== this\._modelsMutationRevision/);
assert.match(apiSource, /private _modelsFetchRevision = 0/);
assert.match(apiSource, /private _healthDataSignature = ''/);
assert.match(apiSource, /private _modelsDataSignature = ''/);
assert.match(apiSource, /private _refreshInFlight: Promise<\{ health: HealthData; models: ModelsData \} \| null> \| null/);
assert.match(apiSource, /if \(this\._connectInFlight\) return this\._connectInFlight/);
assert.match(apiSource, /const existing = this\._modelsRequestInFlight\.get\(showAll\)/);
assert.match(apiSource, /get modelStateSnapshot\(\): ModelStateSnapshot/);
assert.match(apiSource, /onModelStateChange\(fn: ModelStateListener\)/);
assert.match(apiSource, /if \(this\.isConnected\) void this\.refresh\(\)/);
assert.match(apiSource, /async ensureModelState\(\)/);

assert.match(hookSource, /useSyncExternalStore\(subscribe, getSnapshot, getSnapshot\)/);
assert.match(appSource, /const serverModelState = useServerModelState\(\)/);
assert.match(appSource, /void api\.connect\(\)/);
assert.equal((appSource.match(/api\.startPolling\(15000\);/g) || []).length, 2,
  'both bootstrap paths must start global status polling, including Monitor');
assert.doesNotMatch(appSource, /api\.stopPolling\(\)/,
  'entering Monitor must not stop the only global disconnection detector');
assert.match(appSource, /apiClientRef\.current\?\.stopPolling\(\)/,
  'unmount must still clean up the global poll timer');
assert.match(appSource, /const rawLoadedModels = serverModelState\.health\?\.all_models_loaded/);
assert.doesNotMatch(appSource, /useState<LoadedModel\[]>/);
assert.doesNotMatch(appSource, /api\.connect\(\)\.then\([\s\S]*api\.refresh\(/);
assert.doesNotMatch(appSource, /api\.onModelsChanged\(/);

assert.match(managerSource, /const serverModelState = useServerModelState\(\)/);
assert.match(managerSource, /const models = serverModelState\.models\?\.data/);
assert.match(managerSource, /const loadedModels = serverModelState\.health\?\.all_models_loaded/);
assert.doesNotMatch(managerSource, /useState<ModelInfo\[]>\(\[\]\)/);
assert.doesNotMatch(managerSource, /useState<LoadedModel\[]>\(\[\]\)/);
assert.doesNotMatch(managerSource, /api\.onStatusChange\(/);
assert.doesNotMatch(managerSource, /api\.onModelsChanged\(/);
assert.match(managerSource, /api\.onSystemInfoChange\(applySystemInfo\)/);

const originalTsLoader = require.extensions['.ts'];
require.extensions['.ts'] = function transpileTs(module, filename) {
  const source = fs.readFileSync(filename, 'utf8');
  const output = ts.transpileModule(source, {
    compilerOptions: {
      target: ts.ScriptTarget.ES2020,
      module: ts.ModuleKind.CommonJS,
      esModuleInterop: true,
    },
    fileName: filename,
  }).outputText;
  module._compile(output, filename);
};

const originalFetch = global.fetch;
let healthRequests = 0;
let healthAvailable = true;
let modelRequests = 0;
let deleteRequests = 0;
let registerRequests = 0;
let backendState = 'update_required';
let systemInfoRequests = 0;
let loadFails = false;
const loadBodies = [];
const loadHeaders = [];
let unloadRequests = 0;
let modelRows = [
  { id: 'test-model', model_name: 'test-model', downloaded: true },
];
let nextModelReadGate = null;
let nextSystemInfoGate = null;

function holdNextModelsRead() {
  assert.equal(nextModelReadGate, null, 'Only one delayed model read is supported.');
  let markStarted;
  let release;
  const gate = {
    started: new Promise(resolve => { markStarted = resolve; }),
    released: new Promise(resolve => { release = resolve; }),
    markStarted: () => markStarted(),
    release: () => release(),
  };
  nextModelReadGate = gate;
  return gate;
}

global.fetch = async (url, init = {}) => {
  const target = String(url);
  const method = String(init.method || 'GET').toUpperCase();

  if (target.endsWith('/internal/config') && method === 'HEAD') {
    const credential = new Headers(init.headers).get('Authorization');
    return new Response(null, { status: credential === 'Bearer synthetic-regular-key' ? 401 : 200 });
  }

  if (target.includes('/api/v1/health')) {
    if (!healthAvailable) throw new TypeError('Server unavailable');
    await new Promise(resolve => setTimeout(resolve, 15));
    healthRequests += 1;
    return new Response(JSON.stringify({
      status: 'ok',
      version: 'test',
      all_models_loaded: [],
      max_models: {},
    }), { status: 200, headers: { 'content-type': 'application/json' } });
  }

  if (target.includes('/api/v1/models') && method === 'GET') {
    modelRequests += 1;
    const snapshot = modelRows.map(model => ({ ...model }));
    const gate = nextModelReadGate;
    if (gate) {
      nextModelReadGate = null;
      gate.markStarted();
      await gate.released;
    } else {
      await new Promise(resolve => setTimeout(resolve, 15));
    }
    return new Response(JSON.stringify({ data: snapshot }), {
      status: 200,
      headers: { 'content-type': 'application/json' },
    });
  }

  if (target.endsWith('/api/v1/models/register') && method === 'POST') {
    await new Promise(resolve => setTimeout(resolve, 15));
    registerRequests += 1;
    const body = typeof init.body === 'string'
      ? JSON.parse(init.body)
      : (init.body || {});
    const name = String(body.model_name || '').trim();
    if (name && !modelRows.some(model => model.model_name === name)) {
      modelRows = [
        ...modelRows,
        { id: name, model_name: name, custom: true },
      ];
    }
    const publicName = name.startsWith('user.') ? name.slice('user.'.length) : name;
    return new Response(JSON.stringify({
      status: 'success',
      model_name: publicName,
      canonical_model_name: name,
    }), {
      status: 200,
      headers: { 'content-type': 'application/json' },
    });
  }

  if (target.endsWith('/api/v1/delete') && method === 'POST') {
    await new Promise(resolve => setTimeout(resolve, 15));
    deleteRequests += 1;
    return new Response(JSON.stringify({ ok: true }), {
      status: 200,
      headers: { 'content-type': 'application/json' },
    });
  }

  if (target.endsWith('/api/v1/downloads') && method === 'GET') {
    return new Response('[]', { status: 200, headers: { 'content-type': 'application/json' } });
  }

  if (target.endsWith('/api/v1/unload') && method === 'POST') {
    unloadRequests += 1;
    return new Response(JSON.stringify({ status: 'success' }), {
      status: 200, headers: { 'content-type': 'application/json' },
    });
  }

  if (target.endsWith('/api/v1/load') && method === 'POST') {
    loadBodies.push(JSON.parse(init.body));
    loadHeaders.push(new Headers(init.headers));
    await new Promise(resolve => setTimeout(resolve, 15));
    if (loadFails) {
      return new Response(JSON.stringify({ error: { message: 'load failed' } }), {
        status: 500,
        headers: { 'content-type': 'application/json' },
      });
    }
    return new Response(JSON.stringify({ status: 'success' }), {
      status: 200,
      headers: { 'content-type': 'application/json' },
    });
  }

  if (target.endsWith('/api/v1/system-info') && method === 'GET') {
    systemInfoRequests += 1;
    const stateAtStart = backendState;
    const gate = nextSystemInfoGate;
    if (gate) {
      nextSystemInfoGate = null;
      gate.markStarted();
      await gate.released;
    }
    return new Response(JSON.stringify({
      recipes: {
        thenoise: { default_backend: 'cuda', backends: { cuda: { state: stateAtStart }, cpu: { state: 'installable' } } },
        llamacpp: { options: [{ name: 'llamacpp_args', type_name: 'ARGS' }] },
      },
    }), { status: 200, headers: { 'content-type': 'application/json' } });
  }

  throw new Error(`Unexpected request: ${method} ${target}`);
};

async function waitFor(predicate, timeoutMs = 1500) {
  const started = Date.now();
  while (!predicate()) {
    if (Date.now() - started > timeoutMs) throw new Error('Timed out waiting for model state refresh.');
    await new Promise(resolve => setTimeout(resolve, 10));
  }
}

(async () => {
  try {
    const { api } = require(apiPath);
    let notifications = 0;
    const unsubscribe = api.onModelStateChange(() => { notifications += 1; });

    const startupResults = await Promise.all([
      api.connect(),
      api.connect(),
      api.refresh(),
      api.refresh(),
      api.models(true),
    ]);

    assert.deepEqual(startupResults.map(Boolean), [true, true, true, true, true]);
    assert.equal(healthRequests, 1, 'concurrent startup callers must share one health request');
    assert.equal(modelRequests, 1, 'concurrent startup callers must share one /models request');
    assert.equal(api.modelStateSnapshot.status, 'connected');
    assert.equal(api.modelStateSnapshot.refreshing, false);
    assert.equal(api.modelStateSnapshot.models.data.length, 1);

    // An updated backend snapshot must reach an already-mounted Models view.
    const backendStates = [];
    const unsubscribeSystemInfo = api.onSystemInfoChange(info => {
      backendStates.push(info.recipes.thenoise.backends.cuda.state);
    });
    await api.systemInfo();
    backendState = 'installed';
    await api.systemInfo();
    assert.deepEqual(backendStates, ['update_required', 'installed']);

    // A terminal backend download must not reuse a pre-completion snapshot.
    let markStarted;
    let release;
    const infoGate = {
      started: new Promise(resolve => { markStarted = resolve; }),
      released: new Promise(resolve => { release = resolve; }),
      markStarted: () => markStarted(),
    };
    nextSystemInfoGate = infoGate;
    backendState = 'update_required';
    const pending = api.systemInfo();
    await infoGate.started;
    backendState = 'installed';
    const fresh = api.systemInfo({ afterPending: true });
    release();
    await Promise.all([pending, fresh]);
    assert.deepEqual(backendStates.slice(-2), ['update_required', 'installed']);

    unsubscribeSystemInfo();
    await api.systemInfo();
    assert.equal(backendStates.length, 4, 'system-info observers must unsubscribe cleanly');
    assert.equal(modelRequests, 1, 'backend updates must not force a models registry refresh');

    // Window-focus refreshes are bounded by the age of the cached snapshot.
    const requestsBeforeFreshRead = systemInfoRequests;
    await api.systemInfo({ maxAgeMs: 60_000 });
    assert.equal(systemInfoRequests, requestsBeforeFreshRead, 'a fresh snapshot must satisfy a maxAgeMs read');
    await api.systemInfo({ maxAgeMs: 0 });
    assert.equal(systemInfoRequests, requestsBeforeFreshRead + 1, 'an older snapshot must be fetched again');

    const stableNotificationCount = notifications;
    await api.health();
    assert.equal(healthRequests, 2, 'an explicit stable health read still performs one request');
    assert.equal(notifications, stableNotificationCount, 'unchanged health data must retain snapshot identity');

    await Promise.all([api.models(true), api.models(true), api.models(true)]);
    assert.equal(modelRequests, 2, 'direct concurrent model reads must be coalesced');
    assert.equal(notifications, stableNotificationCount, 'unchanged model data must not republish global state');

    await api.deleteModel('test-model');
    assert.equal(deleteRequests, 1);
    await waitFor(() => modelRequests === 3 && api.modelStateSnapshot.refreshing === false);
    assert.equal(healthRequests, 3, 'a mutation must trigger one global state refresh');
    assert.equal(modelRequests, 3, 'a mutation must trigger one registry refresh');

    const backgroundRefresh = api.refresh();
    await new Promise(resolve => setTimeout(resolve, 5));
    await api.deleteModel('test-model');
    const joinedMutationRefresh = api.refresh();
    await Promise.all([backgroundRefresh, joinedMutationRefresh]);
    await waitFor(() => modelRequests === 5 && api.modelStateSnapshot.refreshing === false);
    assert.equal(deleteRequests, 2);
    assert.equal(healthRequests, 5, 'a mutation during refresh must queue exactly one follow-up health request');
    assert.equal(modelRequests, 5, 'a mutation during refresh must queue exactly one follow-up registry request');
    assert.ok(notifications > 0, 'subscribers must receive canonical model-state updates');

    const staleReadGate = holdNextModelsRead();
    const staleModelsPromise = api.models(true);
    await staleReadGate.started;

    await api.registerModelDefinition('user.collection', { recipe: 'omni' });
    assert.equal(registerRequests, 1, 'the collection registration must complete before verification');

    const verifiedModels = await Promise.race([
      api.models(true),
      new Promise((_, reject) => setTimeout(
        () => reject(new Error('Post-write model verification joined the stale request.')),
        1000,
      )),
    ]);
    assert.ok(
      verifiedModels.data.some(model => model.model_name === 'user.collection'),
      'post-registration verification must observe the persisted collection',
    );

    staleReadGate.release();
    const staleModels = await staleModelsPromise;
    assert.ok(
      !staleModels.data.some(model => model.model_name === 'user.collection'),
      'the controlled pre-write response must remain stale for the test',
    );
    await waitFor(() => api.modelStateSnapshot.refreshing === false);
    assert.ok(
      api.modelStateSnapshot.models.data.some(model => model.model_name === 'user.collection'),
      'a late stale response must not overwrite post-write model state',
    );

    const transitions = [];
    const unsubscribeStatus = api.onStatusChange(status => transitions.push(status));
    healthAvailable = false;
    api.startPolling(20);
    try {
      await waitFor(() => api.modelStateSnapshot.status === 'disconnected');
      assert.equal(api.modelStateSnapshot.health, null);
      healthAvailable = true;
      await waitFor(() => api.modelStateSnapshot.status === 'connected');
      assert.deepEqual(transitions, ['disconnected', 'connected']);
    } finally {
      api.stopPolling();
      healthAvailable = true;
      unsubscribeStatus();
    }

    const requestsAfterReconnect = systemInfoRequests;
    await api.systemInfo({ maxAgeMs: 60_000 });
    assert.equal(systemInfoRequests, requestsAfterReconnect + 1,
      'a snapshot from before a disconnect must not count as fresh');

    // lemond can install or upgrade a backend inside /load without a /downloads job.
    const noiseModel = { id: 'noise-model', model_name: 'noise-model', recipe: 'thenoise', downloaded: true };
    const loadStates = [];
    const unsubscribeLoad = api.onSystemInfoChange(info => {
      loadStates.push(info.recipes.thenoise.backends.cuda.state);
    });
    backendState = 'update_required';
    await api.systemInfo();
    backendState = 'installed';
    await api.loadModel('noise-model', undefined, noiseModel);
    await waitFor(() => loadStates.at(-1) === 'installed');

    const requestsBeforeReadyLoad = systemInfoRequests;
    await api.loadModel('noise-model', undefined, noiseModel);
    await new Promise(resolve => setTimeout(resolve, 50));
    assert.equal(systemInfoRequests, requestsBeforeReadyLoad,
      'an unused installable backend must not trigger a refresh when the selected backend is installed');

    const requestsBeforeExplicitLoad = systemInfoRequests;
    await api.loadModel('noise-model', { backend: 'cpu' }, noiseModel);
    await waitFor(() => systemInfoRequests === requestsBeforeExplicitLoad + 1);

    backendState = 'update_required';
    await api.systemInfo();
    backendState = 'installed';
    loadFails = true;
    await assert.rejects(api.loadModel('noise-model', undefined, noiseModel));
    loadFails = false;
    await waitFor(() => loadStates.at(-1) === 'installed');
    unsubscribeLoad();

    const { setSessionArgsOverride, clearSessionArgsOverride } = require(path.join(root, 'src/modelConfiguration.ts'));
    const stagedModel = { id: 'staged-model', model_name: 'staged-model', recipe: 'llamacpp', downloaded: true };
    const serverConfigured = { ...stagedModel, recipe_options: { llamacpp_args: '--threads 6', merge_args: false } };
    await api.loadModel('staged-model', undefined, serverConfigured);
    assert.deepEqual(loadBodies.at(-1), { model_name: 'staged-model', save_options: false },
      'ordinary loads let the server apply its saved arguments');

    setSessionArgsOverride('staged-model', 'llamacpp', '--threads 2');
    const previousApiKey = api.apiKey;
    try {
      for (const key of ['', 'synthetic-regular-key', 'synthetic-admin-key']) {
        api.apiKey = key;
        for (const partial of [{ ctx_size: 2048 }, { llamacpp_backend: 'metal' }, {}]) {
          await api.loadModel('staged-model', partial, stagedModel);
          assert.deepEqual(loadBodies.at(-1), {
            model_name: 'staged-model', llamacpp_args: '--threads 2', merge_args: false,
            ...partial, save_options: false,
          }, 'ordinary partial-option callers must retain intentional session arguments');
          assert.equal(loadHeaders.at(-1).get('Authorization'), key ? `Bearer ${key}` : null);
        }

        for (const args of ['--threads 4', '', null]) {
          await api.loadModel('staged-model', { llamacpp_args: args }, stagedModel);
          assert.deepEqual(loadBodies.at(-1), {
            model_name: 'staged-model', llamacpp_args: args, merge_args: false, save_options: false,
          }, 'ordinary explicit argument callers must retain the existing session merge policy');
        }

        for (const panel of [{ ctx_size: 2048 }, {}, undefined]) {
          await api.loadModel('staged-model', panel, stagedModel, 'server-config');
          assert.deepEqual(loadBodies.at(-1), {
            model_name: 'staged-model', ...panel, save_options: false,
          }, 'only the explicit panel policy may suppress hidden session arguments');
        }

        for (const args of ['--threads 4', '', null]) {
          await api.loadModel('staged-model', { llamacpp_args: args, merge_args: false }, stagedModel, 'server-config');
          assert.deepEqual(loadBodies.at(-1), {
            model_name: 'staged-model', llamacpp_args: args, merge_args: false, save_options: false,
          }, 'panel argument changes and tombstones must reach server authorization unchanged');
        }

        await api.loadModel('staged-model', { llamacpp_args: '--threads 4' }, stagedModel, 'server-config');
        assert.deepEqual(loadBodies.at(-1), {
          model_name: 'staged-model', llamacpp_args: '--threads 4', save_options: false,
        }, 'a panel argument override must not inherit a hidden merge policy');

        await api.loadModel('staged-model', undefined, stagedModel);
        assert.deepEqual(loadBodies.at(-1), {
          model_name: 'staged-model', llamacpp_args: '--threads 2', merge_args: false, save_options: false,
        }, 'ordinary loads without options must retain intentional session overrides');

        const beforeReload = unloadRequests;
        await api.reloadModel('staged-model', { ctx_size: 4096 }, stagedModel, 'server-config');
        assert.equal(unloadRequests, beforeReload + 1, 'panel reload must use the real unload/load path');
        assert.deepEqual(loadBodies.at(-1), {
          model_name: 'staged-model', ctx_size: 4096, save_options: false,
        }, 'panel reload must forward its authoritative argument policy');

        const beforePrivilegedReload = unloadRequests;
        if (key === 'synthetic-regular-key') {
          const beforeLoads = loadBodies.length;
          await assert.rejects(api.reloadModel('staged-model', { ctx_size: 4096 }, stagedModel),
            error => error.status === 401);
          assert.equal(unloadRequests, beforePrivilegedReload, 'a denied reload must leave the model running');
          assert.equal(loadBodies.length, beforeLoads);
          continue;
        }
        await api.reloadModel('staged-model', { ctx_size: 4096 }, stagedModel);
        assert.equal(unloadRequests, beforePrivilegedReload + 1, 'an authorized reload still restarts the model');
        assert.deepEqual(loadBodies.at(-1), {
          model_name: 'staged-model', ctx_size: 4096, llamacpp_args: '--threads 2',
          merge_args: false, save_options: false,
        }, 'ordinary partial-option reloads must preserve session arguments');
      }
    } finally {
      api.apiKey = previousApiKey;
      clearSessionArgsOverride('staged-model');
    }

    const { downloadStore } = require('../src/features/downloadManager/downloadStore.ts');
    const beforeSwitch = api.baseUrl;
    const other = 'http://localhost:55443';
    const originalJson = api._json.bind(api);
    const heldCatalog = holdNextModelsRead();
    const oldRefresh = api.refresh();
    await heldCatalog.started;
    api.baseUrl = other;
    assert.equal(api.modelsData, null, 'switching servers drops the old catalog immediately');
    assert.equal(api.healthData, null);
    modelRows = [{ id: 'B', model_name: 'B' }];
    await api.connect();
    heldCatalog.release();
    await oldRefresh;
    assert.deepEqual(api.allModels.map(m => m.id), ['B'], 'late catalog cannot replace B');

    const active = [{ id: 'model:X', model_name: 'X', status: 'downloading', running: true, percent: 41 }];
    api.downloads = async () => active;
    await downloadStore.refresh();
    assert.equal(downloadStore.snapshot().length, 1);
    let releaseDownloads;
    api.downloads = () => new Promise(resolve => { releaseDownloads = resolve; });
    const oldDownloads = downloadStore.refresh();
    api.downloads = async () => [];
    api.baseUrl = beforeSwitch;
    assert.deepEqual(downloadStore.snapshot(), []);
    releaseDownloads(active);
    await oldDownloads;
    assert.deepEqual(downloadStore.snapshot(), [], 'late download cannot reappear on another server');

    const posts = [];
    api._json = async (endpoint, opts) => {
      if (opts?.method === 'POST') posts.push(endpoint);
      if (endpoint === '/api/v1/load') {
        api.downloads = async () => active;
        try {
          await waitFor(() => downloadStore.snapshot().some(item => item.percent === 41), 2500);
        } finally {
          api.downloads = async () => [];
        }
      }
      return originalJson(endpoint, opts);
    };
    for (const action of ['loadModel', 'reloadModel']) {
      const delayed = api[action]('X');
      api.baseUrl = other;
      api.baseUrl = beforeSwitch;
      await assert.rejects(delayed, /Connection changed/);
      assert.deepEqual(posts, [], 'an old load must stop even after returning to the same URL');
    }
    const originalKey = api.apiKey;
    api.unloadModel = async () => {
      api.baseUrl = other;
      api.baseUrl = beforeSwitch;
      await downloadStore.refresh();
    };
    await api.reloadModel('X');
    assert.equal(downloadStore.modelLoadsInFlight, 0, 'release the resumed load watch');
    assert.deepEqual(posts.splice(0), ['/api/v1/load'],
      'finish an accepted reload when the original connection is active again');

    api.unloadModel = async () => { api.apiKey = 'different-key'; };
    await assert.rejects(api.reloadModel('X'), /Connection changed/);
    assert.deepEqual(posts, [], 'never finish a reload under a different credential');
    api.apiKey = originalKey;
    api.unloadModel = async () => { api.baseUrl = other; };
    await assert.rejects(api.reloadModel('X'), /Connection changed/);
    assert.deepEqual(posts, [], 'reload must stop if the server changes during unload');

    unsubscribe();
    console.log('Model state deduplication checks passed.');
  } finally {
    global.fetch = originalFetch;
    if (originalTsLoader) require.extensions['.ts'] = originalTsLoader;
    else delete require.extensions['.ts'];
  }
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
