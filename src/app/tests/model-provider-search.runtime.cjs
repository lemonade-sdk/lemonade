const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const manager = fs.readFileSync(path.join(root, 'src/components/ModelManager.tsx'), 'utf8');
const nav = fs.readFileSync(path.join(root, 'src/components/ModelNavRail.tsx'), 'utf8');
const api = fs.readFileSync(path.join(root, 'src/api.ts'), 'utf8');
const capabilitiesSource = fs.readFileSync(path.join(root, 'src/modelCapabilities.ts'), 'utf8');
const remoteCapabilitiesSource = fs.readFileSync(path.join(root, 'src/remoteModelCapabilities.ts'), 'utf8');
const listPanelSource = fs.readFileSync(path.join(root, 'src/components/ModelListPanel.tsx'), 'utf8');
const detailPanelSource = fs.readFileSync(path.join(root, 'src/components/ModelDetailPanel.tsx'), 'utf8');
const styles = fs.readFileSync(path.join(root, 'src/styles/styles.css'), 'utf8');
const customModelStoreSource = fs.readFileSync(path.join(root, 'src/features/customModels/customModelStore.ts'), 'utf8');
const huggingFaceSearchPath = path.join(root, 'src/features/models/huggingFaceSearch.ts');

function loadTypeScriptModule(filename) {
  const source = fs.readFileSync(filename, 'utf8');
  const compiled = ts.transpileModule(source, {
    compilerOptions: {
      target: ts.ScriptTarget.ES2020,
      module: ts.ModuleKind.CommonJS,
      esModuleInterop: true,
    },
    fileName: filename,
    reportDiagnostics: true,
  });
  const diagnostics = compiled.diagnostics || [];
  assert.equal(diagnostics.length, 0, diagnostics.map(d => ts.flattenDiagnosticMessageText(d.messageText, '\n')).join('\n'));
  const module = { exports: {} };
  Function('exports', 'require', 'module', '__filename', '__dirname', compiled.outputText)(
    module.exports,
    require,
    module,
    filename,
    path.dirname(filename),
  );
  return module.exports;
}

assert.match(api, /registrySearch\(\s*source: ModelRegistryProvider/);
assert.match(api, /plannedRegistrySearches\(source, this\.systemInfoData, limit\)/,
  'registry searches must follow the backends the connected lemond can run');
assert.match(api, /searchModelScope/);
assert.match(api, /registrySearchRows\(payload, 'modelscope'\)/);
assert.match(api, /api\.registrySearch\('huggingface', query, HUGGING_FACE_SEARCH_LIMIT, signal, \{ ggufOnly \}\)/,
  'Hugging Face search must go through lemond with the GUI2 result cap');
assert.doesNotMatch(api, /huggingface\.co\/api\/models\?/,
  'the GUI must not bypass lemond with a direct Hugging Face search');
assert.match(api, /search\(request\)\.catch\(\(\) => null\)/,
  'a failed search for another backend must not take the GGUF rows down');
assert.match(manager, /const REMOTE_SEARCH_MIN_QUERY_LENGTH = 3;/,
  'remote search must not send queries lemond refuses as too short');
assert.equal((manager.match(/q\.length < REMOTE_SEARCH_MIN_QUERY_LENGTH/g) || []).length, 2,
  'both remote providers must wait for a query lemond accepts');

// User models and Omni collections must be server-backed, not only browser
// localStorage entries. This keeps them visible through /models after restart.
assert.match(api, /async registerModelDefinition\(modelName: string/,
  'API client must expose synchronous model-definition registration');
assert.match(api, /\/api\/v1\/models\/register/,
  'definition registration must use the dedicated lemond registration endpoint');
assert.doesNotMatch(api, /register_only: true/,
  'definition registration must not tunnel through /pull');
assert.match(api, /name\.startsWith\('user\.'\)[\s\S]*labels\.includes\('custom'\)/,
  'server-returned user models must be normalized as custom models');
assert.match(manager, /await api\.registerModelDefinition\(saved\.name/,
  'saved Omni collections must be registered with lemond');
assert.match(manager, /const registration = await api\.registerModelDefinition\(saved\.name/,
  'custom-model save must use the registration response directly');
assert.match(manager, /registration\.model_name/,
  'custom-model save must use lemond\'s public model name from the registration response');
assert.match(manager, /setCustomJsonNotice\(`Saved \${persistedName} to lemond\.`\)/,
  'successful custom-model saves must surface a confirmation notice');
assert.match(listPanelSource, /name\.startsWith\('user\.'\)[\s\S]*labels\.includes\('custom'\)/,
  'the Custom tag must include custom definitions restored from lemond');
assert.match(customModelStoreSource, /if \(!normalizedCheckpoints\.main && checkpoint\) normalizedCheckpoints\.main = checkpoint/,
  'legacy secondary checkpoint maps must promote the primary checkpoint to checkpoints.main');
assert.match(customModelStoreSource, /if \(normalizedCheckpoints\.main\) opts\.checkpoints = normalizedCheckpoints/,
  'the GUI must only send a checkpoints object when main is present');
assert.doesNotMatch(customModelStoreSource, /Object\.values\(checkpoints \|\| \{\}\)\[0\]/,
  'import must not reinterpret an arbitrary secondary checkpoint as the main checkpoint');
assert.doesNotMatch(manager, /loadLegacyCustomModels|clearLegacyCustomModels|legacyCustomMigrationStartedRef/,
  'Lemonade App must not migrate custom-model definitions from browser storage');
assert.doesNotMatch(customModelStoreSource, /localStorage|CUSTOM_MODELS_KEY|loadLegacyCustomModels|clearLegacyCustomModels/,
  'customModelStore must contain no browser persistence compatibility layer');

// Registered custom models are pulled by name only. Their persisted definition
// must not be resent through /pull, because the server then treats a public
// bare name as a new model definition and rejects it.
assert.doesNotMatch(manager, /api\.pullModel\(name,\s*callbacks,\s*customRegistrationOptions\(model\)\)/,
  'registered custom model downloads must not resend their definition through /pull');
assert.ok((manager.match(/await api\.pullModel\(name, callbacks\);/g) || []).length >= 2,
  'download and download+load must pull registered models by name only');
assert.doesNotMatch(manager, /ensureCustomRegistration|ensureCustomCollectionComponentsRegistered/,
  'server-owned models must not be re-registered during load or download');
assert.match(manager, /api\.pullModel\(targetModelName, callbacks, \{[\s\S]*?checkpoint,[\s\S]*?recipe,[\s\S]*?source: provider/,
  'remote registry downloads must retain their explicit register+download payload');

// Server selection remains the prototype's existing contract; ModelScope uses
// Lemonade's registry endpoint without a browser-side fallback.
assert.doesNotMatch(api, /modelscope\.cn\/openapi/,
  'the GUI must not bypass lemond with a direct ModelScope search');


assert.match(manager, /\}, \[searchQuery, providerEnabled\.huggingface\]\);/,
  'Hugging Face search must only depend on query/provider state');
assert.match(manager, /\}, \[searchQuery, providerEnabled\.modelscope\]\);/,
  'ModelScope search must only depend on query/provider state');
assert.ok(manager.includes('REMOTE_SEARCH_CACHE'), 'search results must be cached');
assert.ok(manager.includes('REMOTE_VARIANT_CACHE'), 'variant/capability metadata must be cached');
assert.match(manager, /remoteVariantCheckpoint\(modelId, variantName, recipe, vdata\)/,
  'remote pulls must keep the selected GGUF variant in the registration checkpoint');
assert.match(manager, /const perFile = String\(recipe \|\| ''\)\.toLowerCase\(\) === 'llamacpp' \|\| FILE_VARIANT_RECIPES\.has\(recipe\);\s*if \(!perFile \|\| !variantName\) return providerScoped;/,
  'existing llama.cpp registrations must retain their variant suffix');
assert.match(manager, /const FILE_VARIANT_RECIPES = new Set\(\['strata', 'whispercpp', 'sd-cpp'\]\);/,
  'whisper.cpp and sd.cpp pulls must name the selected file in their checkpoint');
assert.match(manager, /const fallbackBase = safeOwner \? `\$\{defaultName\}-\$\{safeOwner\}` : defaultName/,
  'colliding remote model names must fall back to the repository owner');
assert.match(manager, /existingCandidate && !matchesCheckpoint\(existingCandidate\)/,
  'collision suffixes must remain idempotent for the same checkpoint');
assert.match(manager, /findRegisteredRemoteModel\(allModels, provider, modelId, variantName, recipe, vdata\)/,
  'online downloads must check server-owned registrations before generating user.* names');
assert.match(manager, /if \(registeredModel\) \{[^}]*await handlePull\(registeredModel\);\s*return;/,
  'known models must use the existing name-only download flow without re-registration');

const { findRegisteredRemoteModel } = loadTypeScriptModule(
  path.join(root, 'src/features/models/registeredRemoteModel.ts'),
);
const repo = 'Qwen/Qwen3-Embedding-0.6B-GGUF';
const builtin = {
  id: 'Qwen3-Embedding-0.6B-GGUF',
  recipe: 'llamacpp',
  checkpoint: `${repo}:Qwen3-Embedding-0.6B-Q8_0.gguf`,
};
const variants = {
  variants: [{ name: 'Q8_0', primary_file: 'Qwen3-Embedding-0.6B-Q8_0.gguf' }],
  mmproj_files: [],
};
const find = (models, provider = 'huggingface', variant = 'Q8_0', metadata = variants, recipe = 'llamacpp') =>
  findRegisteredRemoteModel(models, provider, repo, variant, recipe, metadata);
assert.equal(find([builtin]), builtin, 'existing catalog GGUF must preserve its server ID');
assert.equal(find([{ ...builtin, checkpoint: `${repo}:Q8_0` }])?.id, builtin.id,
  'a registered quantization checkpoint must also match the selected GGUF');
assert.equal(find([{ ...builtin, checkpoint: undefined, checkpoints: { main: builtin.checkpoint } }])?.id, builtin.id,
  'server records carrying only checkpoints.main are supported');
assert.equal(find([builtin], 'modelscope'), undefined,
  'identical repo/file names from another provider are not interchangeable');
assert.equal(find([{ ...builtin, source: 'modelscope', registry_source: 'modelscope' }], 'modelscope')?.id, builtin.id,
  'explicit ModelScope catalog registrations can be reused');
assert.equal(find([builtin], 'huggingface', 'Q4_K_M', {
  variants: [{ name: 'Q4_K_M', primary_file: 'Qwen3-Embedding-0.6B-Q4_K_M.gguf' }],
}), undefined, 'different quantizations must not be silently substituted');
assert.equal(find([builtin], 'huggingface', 'Q8_0', { variants: [], mmproj_files: [] }), undefined,
  'unknown variant metadata must not be guessed');
assert.equal(find([builtin], 'huggingface', 'Q8_0', {
  ...variants, mmproj_files: ['mmproj.gguf'],
}), undefined, 'multimodal variants require their own registration');
assert.equal(find([{ ...builtin, checkpoints: { main: builtin.checkpoint, mmproj: 'other.gguf' } }]), undefined,
  'a registered multimodal model is not equivalent to a bare GGUF');
assert.equal(find([{ ...builtin, source: 'extra_models_dir' }]), undefined,
  'external unmanaged files must not be treated as registry registrations');
assert.equal(find([{ ...builtin, id: 'user.MyEmbedding' }])?.id, 'user.MyEmbedding',
  'a server-registered user model must be reused without replacing its definition');
assert.equal(find([], 'huggingface'), undefined,
  'genuinely new online models must keep the normal registration flow');
assert.equal(find([builtin], 'huggingface', 'Q8_0', variants, 'flm'), undefined,
  'non-llamacpp recipes must not be matched with GGUF rules');

const loomRepo = 'loom-fun/bartowski-Qwen2.5-0.5B-Instruct-loom';
const loomBuiltin = { id: 'Qwen2.5-0.5B-Instruct-Loom', recipe: 'loom', checkpoint: loomRepo, source: 'huggingface' };
const findLoom = (models, repository = loomRepo, provider = 'huggingface') =>
  findRegisteredRemoteModel(models, provider, repository, 'default', 'loom', undefined);
assert.equal(findLoom([loomBuiltin])?.id, loomBuiltin.id, 'a catalog Loom bundle must preserve its server ID');
assert.equal(findLoom([loomBuiltin], 'loom-fun-staging/bartowski-Qwen2.5-0.5B-Instruct-loom'), undefined,
  'a Loom bundle from another repository must keep the normal registration flow');
assert.equal(findLoom([{ ...loomBuiltin, recipe: 'llamacpp' }]), undefined,
  'only Loom registrations can stand in for a Loom bundle');

assert.match(manager, /active\.downloadId \|\| `model:\$\{active\.modelName\}`/,
  'remote cancellation must address the exact resolved download id');
assert.ok(remoteCapabilitiesSource.includes('remoteCapabilityEvidence'), 'remote capabilities must use structured evidence');
assert.ok(remoteCapabilitiesSource.includes('tokenizer.chat_template'), 'GGUF chat-template metadata must be consumed when provided');
assert.ok(remoteCapabilitiesSource.includes('pooling_type'), 'GGUF pooling metadata must be consumed when provided');
assert.ok(remoteCapabilitiesSource.includes('hasUsableGguf'), 'validated GGUF structure must be available as repository evidence');
assert.doesNotMatch(remoteCapabilitiesSource, /pipeline\.includes\(/,
  'remote capability matching must not be broad substring guessing');
assert.ok(manager.indexOf("renderProviderZone('huggingface')") < manager.indexOf("renderProviderZone('modelscope')"),
  'ModelScope results must be rendered below Hugging Face');
assert.match(manager, /compactLabel: 'Online Catalog: Hugging Face'/, 'Hugging Face results must use the requested online-catalog section label');
assert.match(manager, /compactLabel: 'Online Catalog: ModelScope'/, 'ModelScope results must use the requested online-catalog section label');
assert.doesNotMatch(manager, /expandedRemoteModel|row__detail row__detail--remote|row__expand/,
  'remote registry rows must select the detail pane instead of expanding duplicate inline details');
assert.doesNotMatch(manager, /row__action--download|row__action--hf-link/,
  'remote registry rows must not duplicate download or provider-link actions from the detail pane');
assert.match(styles, /\.hf-detail__gguf-list \{[\s\S]*?display: flex;[\s\S]*?flex-direction: column;/,
  'remote variants must remain one vertical list at every detail-pane width');
assert.match(detailPanelSource, /role="radiogroup"[\s\S]*?onClick=\{\(\) => setSelectedVariantName\(v\.name\)\}/,
  'variant rows must select a quantization instead of starting a download');
assert.match(detailPanelSource, /appearance="primary"[\s\S]*?onClick=\{\(\) => onHfPull\?\.\(hfModel\.id, selectedVariant\.name, recipe\)\}/,
  'the selected quantization must have one explicit primary download action');
assert.ok(detailPanelSource.indexOf('hf-detail__gguf-primary-action') < detailPanelSource.indexOf('role="radiogroup"'),
  'the primary download action must stay above the variant list so long lists cannot hide it');
assert.match(detailPanelSource, /hfVariants\.mmproj_files\.length > 0[\s\S]*?Included components[\s\S]*?Vision projector \(MMProj\)/,
  'remote details must describe a detected mmproj as an included component');
assert.doesNotMatch(detailPanelSource, /hfVariants\.suggested_labels\.length > 0[\s\S]*?>Capabilities<\/span>/,
  'provider capability labels must not create a duplicate Capabilities block in remote details');
assert.doesNotMatch(detailPanelSource, /hf-detail__gguf-action/,
  'variant rows must not repeat a Download action for every quantization');

assert.doesNotMatch(capabilitiesSource, /found\.size === 0\) found\.add\('chat'\)/,
  'unknown capability must not silently become Chat');
assert.doesNotMatch(capabilitiesSource, /MULTIMODAL_CHAT_NAME_PATTERNS|capabilityFromName/,
  'classification must never guess from a model or repository name');
assert.doesNotMatch(capabilitiesSource, /registry_source/,
  'an installed model must not be classified by which registry it came from');
assert.match(remoteCapabilitiesSource, /Repository IDs, display names and the user's search query are deliberately\r?\n \* excluded/,
  'remote registry rows must avoid name guessing');
assert.match(listPanelSource, /const identity = identityFromModelInfo\(m\);/,
  'task filtering asks for the identity rather than re-deriving collection rules');

assert.match(nav, /const \[catalogsOpen, setCatalogsOpen\] = useState\(true\)/, 'Online Catalogs must be independently collapsible');
assert.match(nav, /aria-expanded=\{catalogsOpen\}[\s\S]*aria-controls="nav-online-catalogs"[\s\S]*setCatalogsOpen/, 'Online Catalogs must use the standard collapsible section header');
assert.match(nav, /\{catalogsOpen && \([\s\S]*id="nav-online-catalogs"/, 'catalog checkboxes must hide when collapsed');
assert.match(nav, /className="model-nav-rail__section-toggle"[\s\S]*aria-expanded=\{catalogsOpen\}[\s\S]*>\s*<Icon name=\{catalogsOpen \? 'chevron-down' : 'chevron-right'\}[\s\S]*<span>\{t\('Online Catalogs'\)\}<\/span>/,
  'Online Catalogs must use the same collapsible heading treatment as the other filter sections');
assert.match(nav, /className="backends__toggle model-nav-rail__provider-option"/,
  'online catalogs must reuse the Backends checkbox treatment');
assert.match(nav, /type="checkbox"[\s\S]*checked=\{enabled\}[\s\S]*onChange=\{\(\) => onToggleProvider\(provider\.key\)\}/,
  'online catalogs must use explicit checkbox toggles');
assert.match(nav, /const showCount = searchActive && primaryFilter === 'all' && enabled;/,
  'provider counts must only render while that provider is actually participating in an online search');
assert.match(nav, /\{showCount && \([\s\S]*model-nav-rail__nav-count[\s\S]*\{count\}/,
  'each provider must show its own result count, including zero during an active search');
assert.doesNotMatch(nav, /providerCounts\.huggingface \+ providerCounts\.modelscope/,
  'provider counts must not be aggregated on the Online Catalogs heading');
assert.ok(nav.indexOf('model-nav-rail__section--backends') < nav.indexOf('Online Catalogs'),
  'Online Catalogs must be below Backends');
assert.ok(nav.indexOf('Online Catalogs') < nav.indexOf('aria-controls="nav-tags"'),
  'Online Catalogs must remain directly before Tags');
assert.doesNotMatch(styles, /model-nav-rail__section--providers\s*\{[\s\S]*border-top:/,
  'Online Catalogs must not add a divider below Backends');
assert.match(styles, /\.model-nav-rail__provider-list \{[\s\S]*padding: 2px var\(--space-2\) 0;/,
  'catalog checkboxes must align horizontally with the task/backend controls');
assert.match(styles, /input\[type="checkbox"\] \{[^}]*width: 16px;[^}]*height: 16px;[^}]*border-radius: 4px;/,
  'catalog checkboxes must inherit the exact Backends checkbox geometry, now shared by one global rule');
assert.match(styles, /\.model-nav-rail__provider-option \{[^}]*width:\s*100%;[^}]*min-height:\s*25px;/s,
  'catalog options must remain aligned and occupy the available rail width');
assert.match(manager, /providerCounts=\{providerCounts\}[\s\S]*searchActive=\{remoteSearchActive\}/,
  'ModelManager must pass the online search activity signal to the nav rail');

const { remoteCapabilityEvidence } = loadTypeScriptModule(path.join(root, 'src/remoteModelCapabilities.ts'));
const { capabilityFromModelInfo, modelCapabilityTags } = loadTypeScriptModule(path.join(root, 'src/modelCapabilities.ts'));
const {
  HUGGING_FACE_SEARCH_LIMIT,
  detectHuggingFaceBackendFromMetadata,
  isCompatibleHuggingFaceRecipe,
  isCompatibleHuggingFaceVariantResult,
  wantsHuggingFaceBackendDetection,
} = loadTypeScriptModule(huggingFaceSearchPath);
const {
  registrySearchRows, recipeMayRunHere, plannedRegistrySearches, mergeRegistrySearches, missingCompanionRoles,
} = loadTypeScriptModule(
  path.join(root, 'src/features/models/registrySearch.ts'),
);

assert.equal(HUGGING_FACE_SEARCH_LIMIT, 12, 'GUI2 caps Hugging Face search at its top 12 download-ranked results');
const searchRows = registrySearchRows({
  results: [
    { repository_id: ' org/vision-GGUF ', source: 'huggingface', task: 'image-text-to-text', tags: ['gguf', 7], downloads: 5, likes: 2 },
    { repository_id: 'org/vision-GGUF', source: 'huggingface', task: 'text-generation' },
    { repository_id: 'org/elsewhere', source: 'ms' },
    { repository_id: '', source: 'huggingface' },
    { repository_id: 'org/untagged' },
  ],
}, 'huggingface');
assert.deepEqual(searchRows.map(row => row.id), ['org/vision-GGUF', 'org/untagged'],
  'search rows keep one row per repository of the searched provider');
assert.deepEqual(
  { task: searchRows[0].pipeline_tag, tags: searchRows[0].tags, downloads: searchRows[0].downloads, source: searchRows[0].source },
  { task: 'image-text-to-text', tags: ['gguf'], downloads: 5, source: 'huggingface' },
  'search rows carry the provider task and counts the capability filters read',
);
assert.deepEqual(registrySearchRows({ results: [{ repository_id: 'qwen/x', source: 'ms' }] }, 'modelscope').map(row => row.source),
  ['modelscope'], 'provider aliases resolve to the canonical provider');
assert.throws(() => registrySearchRows({ error: { message: 'Hugging Face search returned HTTP 429' } }, 'huggingface'),
  /HTTP 429/, 'a registry error reaches the search zone');
assert.throws(() => registrySearchRows({ error: {} }, 'modelscope'), /ModelScope registry search failed/);

const loomInfo = state => ({ recipes: { loom: { backends: { rocm: { state } } } } });
assert.equal(recipeMayRunHere(null, 'loom'), true, 'unknown system info must not hide Loom bundles');
assert.equal(recipeMayRunHere(loomInfo('unsupported'), 'loom'), false,
  'no Loom bundle search where no Loom backend can run');
assert.equal(recipeMayRunHere(loomInfo('installable'), 'loom'), true, 'an installable Loom backend keeps the bundle search');
assert.equal(recipeMayRunHere({ recipes: {} }, 'loom'), false, 'a server without the Loom recipe skips the bundle search');
const tiered = (tier, state) => ({ recipes: { vllm: { backends: { rocm: { tier, state } } } } });
assert.equal(recipeMayRunHere(tiered('experimental', 'installable'), 'vllm'), false,
  'an experimental backend counts only once installed, as lemond shows its models');
assert.equal(recipeMayRunHere(tiered('experimental', 'installed'), 'vllm'), true);
assert.equal(recipeMayRunHere(tiered('experimental', 'update_available'), 'vllm'), true);
assert.equal(recipeMayRunHere(tiered('core', 'installable'), 'vllm'), true);

const everything = {
  recipes: Object.fromEntries(['loom', 'vllm', 'sd-cpp', 'whispercpp'].map(recipe => [recipe,
    { backends: { any: { tier: 'core', state: 'installed' } } }])),
};
assert.deepEqual(plannedRegistrySearches('huggingface', everything, 12), [
  { format: 'gguf', limit: 12 },
  { format: 'loom', limit: 6 },
  { kind: 'llm', limit: 6 },
  { kind: 'image', limit: 6 },
  { kind: 'transcription', limit: 6 },
], 'each backend that runs here adds one capped Hugging Face search');
assert.deepEqual(plannedRegistrySearches('huggingface', { recipes: {} }, 12), [{ format: 'gguf', limit: 12 }],
  'no search is spent on a backend that cannot run here');
assert.deepEqual(plannedRegistrySearches('modelscope', everything, 14), [{ format: 'gguf', limit: 14 }],
  'ModelScope keeps its single GGUF search');
assert.deepEqual(
  mergeRegistrySearches(
    { source: 'huggingface', results: [{ repository_id: 'a' }, { repository_id: 'b' }] },
    [null, { results: [{ repository_id: 'b' }, { repository_id: 'c' }] }],
  ).results.map(result => result.repository_id),
  ['a', 'b', 'c'],
  'merged searches keep the GGUF order and add each repository once',
);
assert.deepEqual(
  missingCompanionRoles("Failed to load model 'user.Qwen-Image': sd-server failed to start. The image checkpoint holds only the diffusion model; missing companion checkpoints: text_encoder, vae"),
  ['text_encoder', 'vae'],
  'the roles lemond names are read from a failed load',
);
assert.deepEqual(missingCompanionRoles('sd-server failed to start'), [], 'other load failures name no roles');
assert.equal(isCompatibleHuggingFaceVariantResult(null), false, 'failed variant discovery must use repository fallback detection');
assert.equal(isCompatibleHuggingFaceVariantResult({ recipe: 'llamacpp', variants: [] }), false,
  'repositories without downloadable variants must use repository fallback detection');
assert.equal(isCompatibleHuggingFaceVariantResult({ recipe: 'llamacpp', variants: [{}] }), true,
  'downloadable llama.cpp repositories must remain visible');
for (const recipe of ['sd-cpp', 'whispercpp', 'vllm']) {
  assert.equal(isCompatibleHuggingFaceVariantResult({ recipe, variants: [{}] }, () => true), true,
    `${recipe} repositories classified by /pull/variants are installable where the backend runs`);
  assert.equal(isCompatibleHuggingFaceVariantResult({ recipe, variants: [{}] }, () => false), false,
    `${recipe} repositories are hidden where the backend cannot run`);
}
assert.equal(wantsHuggingFaceBackendDetection({ id: 'FastFlowLM/model', tags: [] }), true,
  'FastFlowLM rows may still be recognized from repository metadata');
assert.equal(wantsHuggingFaceBackendDetection({ id: 'org/model', tags: ['onnx'] }), true,
  'ONNX rows may still be recognized from repository metadata');
assert.equal(wantsHuggingFaceBackendDetection({ id: 'org/model', tags: ['gguf', 'text-to-image'] }), false,
  'no huggingface.co request for a row repository metadata cannot rescue');
assert.equal(detectHuggingFaceBackendFromMetadata('FastFlowLM/model', { siblings: [] }), 'flm',
  'empty variant discovery must recover supported FastFlowLM repositories');
assert.equal(detectHuggingFaceBackendFromMetadata('org/model', { siblings: [{ rfilename: 'model.onnx' }] }), 'ryzenai-llm',
  'empty variant discovery must recover supported ONNX repositories');
assert.equal(detectHuggingFaceBackendFromMetadata('org/moonshine-base', { siblings: [{ rfilename: 'model.onnx' }] }), 'moonshine',
  'Moonshine detection must precede generic ONNX detection');
assert.equal(detectHuggingFaceBackendFromMetadata('org/whisper', { tags: ['whisper'], siblings: [{ rfilename: 'model.bin' }] }), 'whispercpp',
  'Whisper repositories must be identified from repository files');
assert.equal(detectHuggingFaceBackendFromMetadata('org/flux-model', { siblings: [] }), 'sd-cpp',
  'image repositories must be identified even without a pipeline tag');
assert.equal(detectHuggingFaceBackendFromMetadata('org/unknown', { siblings: [{ rfilename: 'weights.bin' }] }), null,
  'unknown repositories must resolve as incompatible');
assert.equal(isCompatibleHuggingFaceRecipe('flm'), true, 'supported fallback recipes must remain visible');
assert.equal(isCompatibleHuggingFaceRecipe('ryzenai-llm'), true, 'supported ONNX fallback recipes must remain visible');
assert.equal(isCompatibleHuggingFaceRecipe(null), false, 'unknown fallback results must be removed');
assert.match(manager, /detectHuggingFaceBackend\(candidate\.id, ac\.signal\)/,
  'failed or empty variants must fall through to repository backend detection');
assert.match(manager, /isCompatibleHuggingFaceVariantResult\(variants, canRun\)/,
  'Hugging Face results must apply backend compatibility after enrichment');
assert.match(manager, /if \(!wantsHuggingFaceBackendDetection\(candidate\)\) \{\s*setHfDetectedRecipes\(prev => \(\{ \.\.\.prev, \[key\]: null \}\)\);/,
  'rows nothing here can install are hidden without a huggingface.co request');
assert.match(manager, /const candidates = hfResults;/,
  'every row is checked, since each search caps the rows it adds');
assert.match(manager, /if \(!openMissingCompanionsEditor\(model, err\)\) showModelError/,
  'an image model missing companions opens its definition instead of only an error');

const unknownByNameOnly = remoteCapabilityEvidence({
  id: 'org/embedding-chat-reranker-name-only',
  modelId: 'org/embedding-chat-reranker-name-only',
  likes: 0,
  downloads: 0,
  tags: [],
  source: 'modelscope',
}, {
  checkpoint: 'org/embedding-chat-reranker-name-only',
  recipe: 'llamacpp',
  repo_kind: 'gguf',
  suggested_name: 'embedding-chat-reranker-name-only',
  suggested_labels: [],
  mmproj_files: [],
  variants: [],
});
assert.equal(unknownByNameOnly.primary, 'unknown', 'repository names must not determine capability');

const ggufVisionChat = remoteCapabilityEvidence({
  id: 'org/model', modelId: 'org/model', likes: 0, downloads: 0, tags: [], source: 'modelscope',
}, {
  checkpoint: 'org/model', recipe: 'llamacpp', repo_kind: 'gguf', suggested_name: 'model',
  suggested_labels: [], mmproj_files: ['mmproj-f16.gguf'], variants: [],
  gguf_metadata: { tokenizer: { chat_template: '{{ messages }}' } },
});
assert.deepEqual({ primary: ggufVisionChat.primary, confidence: ggufVisionChat.confidence }, { primary: 'chat', confidence: 'repository' });
assert.ok(ggufVisionChat.labels.includes('vision'));
assert.ok(!ggufVisionChat.labels.includes('omni'), 'vision input alone must not identify an Omni collection');

const mmprojVisionChatWithoutMetadata = remoteCapabilityEvidence({
  id: 'org/model', modelId: 'org/model', likes: 0, downloads: 0, tags: [], source: 'modelscope',
}, {
  checkpoint: 'org/model', recipe: 'llamacpp', repo_kind: 'gguf', suggested_name: 'model',
  suggested_labels: [], mmproj_files: ['mmproj-f16.gguf'],
  variants: [{ name: 'Q4_K_M', primary_file: 'model-Q4_K_M.gguf', files: ['model-Q4_K_M.gguf'], sharded: false, size_bytes: 1 }],
});
assert.deepEqual(
  { primary: mmprojVisionChatWithoutMetadata.primary, confidence: mmprojVisionChatWithoutMetadata.confidence },
  { primary: 'chat', confidence: 'repository' },
  'validated GGUF + mmproj structure is repository evidence for vision-capable chat',
);
assert.ok(mmprojVisionChatWithoutMetadata.labels.includes('vision'));

const ggufEmbedding = remoteCapabilityEvidence({
  id: 'org/model', modelId: 'org/model', likes: 0, downloads: 0, tags: [], source: 'huggingface',
}, {
  checkpoint: 'org/model', recipe: 'llamacpp', repo_kind: 'gguf', suggested_name: 'model',
  suggested_labels: [], mmproj_files: [], variants: [],
  gguf_metadata: { bert: { pooling_type: 2 } },
});
assert.deepEqual({ primary: ggufEmbedding.primary, confidence: ggufEmbedding.confidence }, { primary: 'embedding', confidence: 'repository' });

const providerReranker = remoteCapabilityEvidence({
  id: 'org/model', modelId: 'org/model', likes: 0, downloads: 0, tags: [],
  pipeline_tag: 'text-ranking', source: 'modelscope',
});
assert.deepEqual({ primary: providerReranker.primary, confidence: providerReranker.confidence }, { primary: 'reranking', confidence: 'provider' });

const providerVisionChat = remoteCapabilityEvidence({
  id: 'unsloth/Qwen3.6-35B-A3B-GGUF', modelId: 'unsloth/Qwen3.6-35B-A3B-GGUF',
  likes: 0, downloads: 0, tags: ['Image-Text-to-Text', 'GGUF'], source: 'modelscope',
});
assert.deepEqual(
  { primary: providerVisionChat.primary, confidence: providerVisionChat.confidence },
  { primary: 'chat', confidence: 'provider' },
  'exact provider task tags must identify vision-capable chat without name guessing',
);
assert.ok(providerVisionChat.labels.includes('vision'));

const remoteUnknown = {
  id: 'org/embedding-name-only', name: 'org/embedding-name-only', recipe: 'llamacpp',
  source: 'modelscope', registry_source: 'modelscope', labels: [],
};
assert.equal(capabilityFromModelInfo(remoteUnknown), 'unknown');
assert.deepEqual(modelCapabilityTags(remoteUnknown), []);
assert.equal(capabilityFromModelInfo({ id: 'local-model', recipe: 'llamacpp', labels: [] }), 'unknown',
  'an unlabeled local model must not infer a deployment mode from its recipe');
assert.equal(capabilityFromModelInfo({ id: 'local-model', recipe: 'llamacpp', labels: ['chat'] }), 'chat',
  'a local model with an explicit chat label must remain classified as chat');
assert.equal(capabilityFromModelInfo({ id: 'local-embedding', recipe: 'llamacpp', labels: ['embeddings'] }), 'embedding',
  'the same llama.cpp backend must also support embedding deployment');

console.log('Model provider search and capability contract checks passed.');
