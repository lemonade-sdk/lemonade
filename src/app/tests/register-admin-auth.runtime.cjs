const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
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

console.log('Model registration admin authorization checks passed.');
