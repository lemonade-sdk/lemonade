const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const ts = require('typescript');

const file = path.resolve(__dirname, '../src/api.ts');
const source = ts.createSourceFile(file, fs.readFileSync(file, 'utf8'), ts.ScriptTarget.Latest, true);
const functions = ['isObject', 'serverErrorCode', 'namesLocalCheckpoint'].map(name => {
  const found = source.statements.find(statement =>
    ts.isFunctionDeclaration(statement) && statement.name?.text === name);
  assert.ok(found, `${name} missing from api.ts`);
  return found.getText(source);
});
const compiled = ts.transpileModule(`${functions.join('\n')}
module.exports = { serverErrorCode, namesLocalCheckpoint };`, {
  compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS },
  reportDiagnostics: true,
});
assert.deepEqual((compiled.diagnostics || []).filter(e => e.category === ts.DiagnosticCategory.Error), []);
const loaded = { exports: {} };
Function('module', 'exports', compiled.outputText)(loaded, loaded.exports);
const { serverErrorCode, namesLocalCheckpoint } = loaded.exports;

for (const definition of [
  { checkpoint: 'org/repo:Q4_0', source: 'local_path' },
  { checkpoint: 'model.gguf', source: 'local_upload' },
  { checkpoint: 'org/repo:Q4_0', registry_source: 'extra_models_dir' },
  { checkpoint: '/models/model.gguf' },
  { checkpoint: 'file:///models/model.gguf' },
  { checkpoint: 'C:\\models\\model.gguf' },
  { checkpoint: 'C:/models/model.gguf' },
  { checkpoint: '\\\\server\\share\\model.gguf' },
  { checkpoints: { main: 'org/repo:Q4_0', mmproj: 'file:///models/mmproj.gguf' } },
]) {
  assert.equal(namesLocalCheckpoint(definition), true,
    `${JSON.stringify(definition)} names a checkpoint on lemond's machine and needs the admin key`);
}
for (const definition of [
  {},
  { checkpoint: 'org/repo:Q4_0' },
  { checkpoint: 'org/repo:Q4_0', source: 'huggingface' },
  { checkpoint: 'hf://org/repo:Q4_0' },
  { checkpoint: 'https://huggingface.co/org/repo' },
  { checkpoint: 'models/model.gguf' },
  { checkpoints: { main: 'org/repo:Q4_0', mmproj: 'org/repo:mmproj.gguf' } },
  { recipe: 'collection.omni', components: ['Qwen3-0.6B-GGUF'] },
]) {
  assert.equal(namesLocalCheckpoint(definition), false,
    `${JSON.stringify(definition)} names a registry checkpoint and keeps the regular key`);
}

assert.equal(serverErrorCode('{"code":"admin_required","error":"Admin authorization is required"}'), 'admin_required');
assert.equal(serverErrorCode('{"error":{"message":"Admin authorization is required","code":"admin_required"}}'),
  'admin_required');
assert.equal(serverErrorCode('{"error":"Origin not allowed"}'), '');
assert.equal(serverErrorCode('Forbidden'), '');

const apiClass = source.statements.find(statement =>
  ts.isClassDeclaration(statement) && statement.name?.text === 'LemonadeAPI');
assert.ok(apiClass);
const members = ['baseUrl', 'apiKey', 'adminApiKey', 'explicitAdminApiKey', 'setSessionAdminApiKey', 'setSessionApiKey',
  '_noteServerChange', '_headers', '_fetch', '_json', '_modelOptionsPath', 'saveModelOptions'].flatMap(name => {
  const found = apiClass.members.filter(member => member.name?.getText(source) === name);
  assert.ok(found.length, `${name} missing from LemonadeAPI`);
  return found.map(member => member.getText(source));
});
const normalizeBaseUrl = source.statements.find(statement =>
  ts.isFunctionDeclaration(statement) && statement.name?.text === 'normalizeBaseUrl');
assert.ok(normalizeBaseUrl, 'normalizeBaseUrl missing from api.ts');
const clientProgram = ts.transpileModule(`${normalizeBaseUrl.getText(source).replace(/^export /, '')}
class Client {
  _hostBaseUrl = null;
  _sessionApiKey = '';
  _sessionAdminApiKey = '';
  _connectionId = 0;
  _systemInfoGeneration = 0;
  _systemInfoInFlight = null;
  _systemInfoFetchedAt = 0;
  _serverChangeListeners = new Set();
  sessionHeadersEnabled = false;
  _notifyModelsChanged() {}
  ${members.join('\n')}
}
module.exports = Client;`, {
  compilerOptions: { target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.CommonJS },
  reportDiagnostics: true,
});
assert.deepEqual((clientProgram.diagnostics || []).filter(e => e.category === ts.DiagnosticCategory.Error), []);

function makeClient() {
  const requests = [];
  const storage = new Map();
  const scope = {
    module: { exports: {} },
    process: { env: {} },
    DEFAULT_BASE_URL: 'http://localhost:13305',
    LS_BASE_URL: 'lemonade_base_url',
    safeGetLocalStorage: key => storage.get(key) ?? null,
    safeSetLocalStorage: (key, value) => { storage.set(key, value); return true; },
    Headers, FormData, ReadableStream, Blob, URL,
    serverErrorMessage: text => text,
    serverErrorCode,
    originNotAllowedMessage: () => 'Origin not allowed',
    fetch: async (url, init) => {
      requests.push({ url, authorization: init.headers.Authorization });
      return new Response('{}', { status: 200 });
    },
  };
  vm.runInNewContext(clientProgram.outputText, scope);
  return { client: new scope.module.exports(), requests };
}

(async () => {
  const { client, requests } = makeClient();
  client.baseUrl = 'http://server-a:13305';
  client.setSessionApiKey('regular');
  client.setSessionAdminApiKey('admin-for-server-a');
  client.setSessionApiKey('regular-rotated');
  assert.equal(client.adminApiKey, 'admin-for-server-a', 'a new regular key on the same server keeps the admin key');

  client.baseUrl = 'http://server-b:13305';
  assert.equal(client.explicitAdminApiKey, '', 'switching servers drops the previous server\'s admin key');
  await client._json('/internal/config', { auth: 'admin' });
  assert.deepEqual(requests.at(-1), { url: 'http://server-b:13305/internal/config', authorization: 'Bearer regular-rotated' });

  client.setSessionAdminApiKey('admin-for-server-b');
  for (const [changes, authorization] of [
    [{ ctx_size: 8192 }, 'Bearer regular-rotated'],
    [{ llamacpp_args: '--no-mmap' }, 'Bearer admin-for-server-b'],
    [{ merge_args: true }, 'Bearer admin-for-server-b'],
  ]) {
    await client.saveModelOptions('Qwen3-4B-GGUF', changes);
    assert.equal(requests.at(-1).authorization, authorization,
      `saving ${JSON.stringify(changes)} sends the key lemond requires for it`);
  }

  console.log('Model registration admin authorization checks passed.');
})().catch(err => { console.error(err); process.exitCode = 1; });
