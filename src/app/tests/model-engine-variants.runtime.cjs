const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..', 'src');
function load(relative, deps = {}) {
  const file = path.join(root, relative);
  const compiled = ts.transpileModule(fs.readFileSync(file, 'utf8'), {
    compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
    fileName: file, reportDiagnostics: true,
  });
  assert.equal(compiled.diagnostics.length, 0);
  const module = { exports: {} };
  Function('exports', 'require', 'module', compiled.outputText)(module.exports, name => {
    assert.ok(Object.hasOwn(deps, name), `unexpected dependency: ${name}`);
    return deps[name];
  }, module);
  return module.exports;
}
const capabilities = load('modelCapabilities.ts');
const {
  engineVariantKey, engineVariantGroups, groupEngineVariantRows,
  canAddEngineVariant, companionCheckpointFields, collectCompanionCheckpoints, modelCompanionCheckpoints, variantNameTaken,
} = load('features/models/engineVariants.ts', { '../../modelCapabilities': capabilities });

const a = { id: 'Qwen-Q4', recipe: 'llamacpp', checkpoint: 'org/Qwen-GGUF:Q4_K_M.gguf',
  source: 'huggingface', registry_source: 'huggingface', labels: ['chat'], downloaded: true };
const b = { ...a, id: 'user.Qwen-Q4-vllm', recipe: 'vllm', labels: ['chat', 'custom'] };
const sameEngine = { ...a, id: 'user.tuned' };
const q8 = { ...b, id: 'Qwen-Q8', checkpoint: 'org/Qwen-GGUF:Q8_0.gguf' };
const otherRegistry = { ...b, id: 'MS', source: 'modelscope', registry_source: 'modelscope' };
const otherMode = { ...b, id: 'embedding', labels: ['embeddings'] };
const onDemand = { ...b, id: 'ondemand', labels: ['chat', 'on-demand'] };
const collection = { ...b, id: 'router', recipe: 'collection.router' };
const unknownSource = { ...b, id: 'cloud', source: 'cloud' };
const extra = { ...b, id: 'extra', source: 'extra_models_dir' };
const upload = { ...b, id: 'upload', source: 'local_upload' };
const differentCompanion = { ...b, id: 'projector', checkpoints: { main: a.checkpoint, mmproj: 'repo:proj.gguf' } };
const unfamiliarRole = { ...b, checkpoints: { main: a.checkpoint, adapter: 'repo:adapter.gguf' } };
const all = [a, b, sameEngine, q8, otherRegistry, otherMode, onDemand, collection, unknownSource, extra, upload, differentCompanion];
const groups = engineVariantGroups(all);
assert.deepEqual(groups.get(a.id), [a, b, sameEngine]);
assert.equal(groups.get(b.id), groups.get(a.id));
for (const model of all.slice(3)) assert.equal(groups.has(model.id), false, model.id);
assert.equal(engineVariantGroups([a, sameEngine]).size, 0);
assert.equal(engineVariantKey(a), engineVariantKey({ ...b, checkpoints: { main: a.checkpoint } }));
assert.equal(engineVariantKey({ ...a, mmproj: 'repo:proj.gguf' }), engineVariantKey(differentCompanion));
assert.notEqual(engineVariantKey(a), engineVariantKey(differentCompanion));
assert.equal(engineVariantKey({ ...a, checkpoints: { main: 'different' } }), null);
assert.equal(engineVariantKey({ ...a, source: 'modelscope' }), null);
assert.equal(engineVariantKey({ ...a, source: '', registry_source: '' }), null);
assert.equal(canAddEngineVariant(a), true);
const visionLlama = { ...a, labels: ['chat', 'vision'], checkpoints: differentCompanion.checkpoints };
const visionGufo = { ...visionLlama, id: 'user.Qwen-Q4-Gufo', recipe: 'gufo' };
assert.equal(canAddEngineVariant(visionLlama), true);
assert.equal(canAddEngineVariant(visionGufo), true);
assert.equal(canAddEngineVariant({ ...visionGufo, recipe: 'vllm' }), false);
assert.equal(engineVariantKey(visionGufo), engineVariantKey(visionLlama));
assert.deepEqual(engineVariantGroups([visionLlama, visionGufo]).get(a.id), [visionLlama, visionGufo]);
assert.equal(canAddEngineVariant(unfamiliarRole), false);
// New servers are authoritative, including explicitly empty role lists. Older
// servers continue to support the original form's companion roles.
const schema = (optional, required = ['main']) => ({ required_checkpoints: required, optional_checkpoints: optional });
const systemInfo = { recipes: {
  llamacpp: schema(['mmproj', 'draft', 'lora', 'rulehead']), gufo: schema(['mmproj', 'draft']),
  rocmfpx: schema(['mmproj', 'draft']), vllm: schema([]),
  'sd-cpp': schema(['text_encoder', 'vae', 't5xxl']),
  thenoise: schema(['text_encoder', 'vae', 'audio_vae']),
  future: schema(['new_role'], ['main', 'required_role']),
} };
const fields = (recipe, inherited = {}, capability = 'chat', upscaler = false) =>
  companionCheckpointFields(recipe, capability, systemInfo, upscaler, inherited);
const multi = { ...visionLlama, checkpoints: { ...visionLlama.checkpoints, draft: 'repo:draft.gguf' } };
const companions = modelCompanionCheckpoints(multi);
assert.deepEqual(companions, { mmproj: 'repo:proj.gguf', draft: 'repo:draft.gguf' });
assert.equal(canAddEngineVariant(multi), false, 'legacy server cannot represent draft');
assert.equal(canAddEngineVariant(multi, systemInfo), true);
for (const recipe of ['gufo', 'rocmfpx']) {
  assert.equal(canAddEngineVariant({ ...multi, recipe }, systemInfo), true);
  assert.deepEqual(collectCompanionCheckpoints(fields(recipe, companions), companions), companions);
}
assert.throws(() => collectCompanionCheckpoints(fields('vllm', companions), companions), /mmproj, draft/);
assert.deepEqual(collectCompanionCheckpoints(fields('vllm', { mmproj: '', draft: '' }), { mmproj: '', draft: '' }), {});
const lora = { ...companions, lora: 'repo:adapter.gguf' };
assert.throws(() => collectCompanionCheckpoints(fields('gufo', lora), lora), /lora/);
assert.deepEqual(collectCompanionCheckpoints(fields('llamacpp', lora), lora), lora);
const imageCompanions = { text_encoder: 'repo:encoder', vae: 'repo:vae', t5xxl: 'repo:t5' };
assert.deepEqual(collectCompanionCheckpoints(fields('sd-cpp', imageCompanions, 'image'), imageCompanions), imageCompanions);
assert.throws(() => collectCompanionCheckpoints(fields('thenoise', imageCompanions, 'image'), imageCompanions), /t5xxl/);
assert.throws(() => collectCompanionCheckpoints(fields('sd-cpp', imageCompanions, 'image', true), imageCompanions), /text_encoder/);
assert.throws(() => collectCompanionCheckpoints(fields('sd-cpp', {}, 'image', true), imageCompanions), /text_encoder/);
assert.deepEqual(collectCompanionCheckpoints(fields('sd-cpp', {}, 'image', true), {}), {});
assert.throws(() => collectCompanionCheckpoints(fields('vllm'), companions), /mmproj, draft/,
  'populated draft roles must not disappear even if the form forgets them');
assert.deepEqual(collectCompanionCheckpoints(fields('vllm'), { mmproj: '  ', draft: '' }), {});
assert.deepEqual(fields('future').map(({ role }) => role), ['required_role', 'new_role']);
assert.throws(() => collectCompanionCheckpoints(fields('future'), { new_role: 'repo:file' }), /required_role/);
assert.deepEqual(collectCompanionCheckpoints(fields('future'), { required_role: ' repo:req ', new_role: ' repo:file ' }),
  { required_role: 'repo:req', new_role: 'repo:file' });
assert.equal(canAddEngineVariant({ ...a, recipe: 'future', checkpoints: { main: a.checkpoint, required_role: 'repo:req', new_role: 'repo:file' } }, systemInfo), true);
assert.deepEqual(companionCheckpointFields('gufo', 'chat', { recipes: { gufo: schema([]) } }), []);
assert.deepEqual(companionCheckpointFields('gufo', 'chat', null).map(field => field.role), ['mmproj']);
assert.deepEqual(companionCheckpointFields('gufo', 'chat', { recipes: { gufo: { optional_checkpoints: 'invalid' } } }), []);
assert.equal(fields('llamacpp').some(field => field.role === 'rulehead'), false);
assert.equal(fields('llamacpp', {}, 'classification').some(field => field.role === 'rulehead'), true);
assert.throws(() => collectCompanionCheckpoints(fields('vllm'), companions, (kind, roles) => `localized: ${roles}`), /localized: mmproj, draft/);
assert.equal(canAddEngineVariant(onDemand), false);
assert.equal(variantNameTaken('user.QWEN-Q4', all), true);
assert.equal(variantNameTaken('user.Qwen-new', all), false);

// Two built-ins never acquire a preferred engine, even with exact artifact
// identity. Do not assign a custom to an arbitrary built-in parent.
const otherBuiltin = { ...a, id: 'Qwen-Q4-vllm', recipe: 'vllm' };
assert.equal(engineVariantGroups([a, otherBuiltin]).size, 0);
assert.equal(engineVariantGroups([a, otherBuiltin, b]).size, 0);
const ambiguous = engineVariantGroups([a, otherBuiltin, b, sameEngine]);
assert.equal(ambiguous.has(a.id), false);
assert.equal(ambiguous.has(otherBuiltin.id), false);
assert.deepEqual(ambiguous.get(b.id), [b, sameEngine]);
assert.equal(ambiguous.get(sameEngine.id), ambiguous.get(b.id));
assert.equal(engineVariantGroups([sameEngine, b]).get(b.id).length, 2);
assert.equal(engineVariantGroups([otherBuiltin, a, b]).size, 0);
assert.equal(engineVariantGroups([a, { ...otherBuiltin, labels: ['chat', 'custom'] }]).size, 0);
const bareCustom = { ...b, id: 'Qwen-Q4-variant', user_registered: true };
const labelledBuiltin = { ...otherBuiltin, labels: ['chat', 'custom'], user_registered: false };
const bareSameEngine = { ...sameEngine, id: 'Qwen-Q4-tuned', user_registered: true };
assert.deepEqual(engineVariantGroups([a, bareCustom]).get(a.id), [a, bareCustom]);
assert.equal(engineVariantGroups([a, labelledBuiltin]).size, 0);
assert.equal(engineVariantGroups([a, labelledBuiltin, bareCustom]).size, 0);
const bareAmbiguous = engineVariantGroups([a, labelledBuiltin, bareCustom, bareSameEngine]);
assert.deepEqual(bareAmbiguous.get(bareCustom.id), [bareCustom, bareSameEngine]);
assert.equal(bareAmbiguous.has(labelledBuiltin.id), false);
assert.equal(engineVariantGroups([a, { ...b, user_registered: false }]).size, 0);
assert.equal(engineVariantGroups([a, { ...bareCustom, user_registered: undefined }]).size, 0);

const row = (model, status = 'downloaded', pinned = false) => ({ model, status, pinned });
const ids = clusters => clusters.map(cluster => cluster.map(r => r.model.id));
const input = [row(a, 'running', true), row(q8), row(b, 'downloading'), row(sameEngine)];
const grouped = groupEngineVariantRows(input, groups);
assert.deepEqual(ids(grouped), [[a.id, b.id, sameEngine.id], [q8.id]]);
assert.deepEqual(grouped.flat().map(r => r.model.id).sort(), input.map(r => r.model.id).sort());
assert.equal(grouped[0][0], input[0], 'status, pin and row identity must be preserved');
assert.equal(grouped[0][1], input[2]);
assert.deepEqual(ids(groupEngineVariantRows([row(b), row(a)], groups)), [[b.id, a.id]], 'no engine order preference');
assert.deepEqual(ids(groupEngineVariantRows([row(b)], groups)), [[b.id]], 'do not resurrect filtered entries');
assert.deepEqual(ids(groupEngineVariantRows([row(a), row(otherBuiltin), row(b), row(sameEngine)], ambiguous)),
  [[a.id], [otherBuiltin.id], [b.id, sameEngine.id]]);

// Exhaust the subsets of competing built-ins and customs in both orders.
// A grouping must never drop an option or change membership with list order.
const candidates = [a, otherBuiltin, b, sameEngine, { ...b, id: 'user.third', recipe: 'flm' }];
for (let mask = 0; mask < (1 << candidates.length); mask++) {
  const subset = candidates.filter((_, i) => mask & (1 << i));
  const forward = engineVariantGroups(subset);
  const reverse = engineVariantGroups([...subset].reverse());
  for (const model of subset) {
    const group = forward.get(model.id);
    assert.deepEqual(group?.map(m => m.id).sort(), reverse.get(model.id)?.map(m => m.id).sort());
    if (group) assert.ok(group.filter(m => !m.id.startsWith('user.')).length <= 1);
  }
  assert.deepEqual(groupEngineVariantRows(subset.map(m => row(m)), forward).flat().map(r => r.model.id).sort(),
    subset.map(m => m.id).sort());
}

// Exercise the actual published catalog IDs, not fabricated checkpoint names.
const catalog = JSON.parse(fs.readFileSync(path.resolve(root, '../../cpp/resources/server_models.json'), 'utf8'));
const imageIds = [
  'Z-Image-Turbo', 'Z-Image-Turbo-TheNoise',
  'Flux-2-Klein-4B', 'Flux-2-Klein-4B-TheNoise',
  'Flux-2-Klein-9B-GGUF', 'Flux-2-Klein-9B-TheNoise',
];
const images = imageIds.map(id => ({
  ...catalog[id], id, source: 'huggingface', registry_source: 'huggingface',
}));
const imageGroups = engineVariantGroups(images);
const presentation = load('modelPresentation.ts', {
  './features/backends/catalogState': { serverRecipeDisplayName: () => undefined },
});
assert.equal(imageGroups.size, 0);
assert.deepEqual(ids(groupEngineVariantRows(images.map(m => row(m)), imageGroups)), imageIds.map(id => [id]));
for (const id of ['Z-Image-Turbo', 'Flux-2-Klein-4B']) {
  const sd = images.find(m => m.id === id);
  const noise = images.find(m => m.id === id + '-TheNoise');
  assert.equal(engineVariantKey(sd), engineVariantKey(noise));
  assert.equal(presentation.backendCompactLabel(sd.recipe), 'SD.cpp');
  assert.equal(presentation.backendCompactLabel(noise.recipe), 'TheNoise');
  const customSd = { ...sd, id: 'user.' + sd.id };
  const customNoise = { ...noise, id: 'user.' + noise.id };
  const withCustom = engineVariantGroups([...images, customSd, customNoise]);
  assert.equal(withCustom.has(sd.id), false);
  assert.equal(withCustom.has(noise.id), false);
  assert.deepEqual(withCustom.get(customSd.id), [customSd, customNoise]);
}
assert.notEqual(engineVariantKey(images[4]), engineVariantKey(images[5]), 'GGUF and safetensors must stay distinct');

const krea = { ...catalog['Krea-2-Turbo'], id: 'Krea-2-Turbo',
  source: 'huggingface', registry_source: 'huggingface', user_registered: false };
const kreaVariant = { ...krea, id: 'Krea-2-Turbo-variant', recipe: 'sd-cpp',
  labels: ['custom', 'edit', 'image'], user_registered: true };
const kreaGroups = engineVariantGroups([krea, kreaVariant]);
assert.ok(engineVariantKey(krea));
assert.equal(engineVariantKey(krea), engineVariantKey(kreaVariant));
assert.deepEqual(kreaGroups.get(krea.id), [krea, kreaVariant]);
assert.equal(kreaGroups.get(kreaVariant.id), kreaGroups.get(krea.id));
assert.deepEqual(ids(groupEngineVariantRows([row(krea), row(kreaVariant)], kreaGroups)),
  [[krea.id, kreaVariant.id]]);
console.log('Engine variant identity, independent catalog entries, groups, filters and row preservation passed.');
