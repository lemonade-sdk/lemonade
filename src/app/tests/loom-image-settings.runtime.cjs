const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { test } = require('node:test');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');

function loadTypeScriptModule(filename) {
  const source = fs.readFileSync(filename, 'utf8');
  const compiled = ts.transpileModule(source, {
    compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS, esModuleInterop: true },
    fileName: filename,
    reportDiagnostics: true,
  });
  assert.equal((compiled.diagnostics || []).length, 0);
  const module = { exports: {} };
  Function('exports', 'require', 'module', '__filename', '__dirname', compiled.outputText)(
    module.exports, require, module, filename, path.dirname(filename),
  );
  return module.exports;
}

const { capabilityFromModelInfo, modelDeclaresImageEdit, modelSupportsImageEdit, usesFixedImagePreset } = loadTypeScriptModule(
  path.join(root, 'src/modelCapabilities.ts'),
);

assert.equal(usesFixedImagePreset('loom'), true, 'a Loom bundle fixes its image geometry in its preset');
assert.equal(usesFixedImagePreset('Loom'), true, 'the recipe name is matched without regard to case');
for (const recipe of ['sd-cpp', 'thenoise', 'llamacpp', '', undefined, null]) {
  assert.equal(usesFixedImagePreset(recipe), false, `${String(recipe)} keeps the size, steps and CFG controls`);
}

const discoveredImageBundle = { id: 'Z-Image-Turbo-Loom', recipe: 'loom', labels: ['image'] };
assert.equal(capabilityFromModelInfo(discoveredImageBundle), 'image', 'a discovered Loom image bundle is an image model');
const discoveredTextBundle = { id: 'Qwen3-4B-Loom', recipe: 'loom', labels: ['chat', 'reasoning'] };
assert.equal(capabilityFromModelInfo(discoveredTextBundle), 'chat', 'a discovered Loom text bundle is a chat model');

const chatView = fs.readFileSync(path.join(root, 'src/components/ChatView.tsx'), 'utf8');
const requestStart = chatView.indexOf('const imageOptions: Record<string, unknown> = fixedImagePreset');
assert.ok(requestStart > 0, 'the image request must branch on the fixed preset');
const requestBlock = chatView.slice(requestStart, chatView.indexOf('const sources = imageIds', requestStart));
const fixedBranch = requestBlock.slice(0, requestBlock.indexOf(': {'));
assert.ok(!/steps|cfg_scale|size/.test(fixedBranch), 'a fixed-preset model sends only the seed');
for (const label of ['Steps', 'CFG Scale', 'Width', 'Height']) {
  const at = chatView.indexOf(`<span>{t('${label}')}</span>`);
  assert.ok(at > 0, `the ${label} control is present`);
  assert.ok(chatView.slice(Math.max(0, at - 220), at).includes('!fixedImagePreset'), `the ${label} control is hidden for a fixed preset`);
}

const referenceCallAt = chatView.indexOf('`${text.trim()} -- ${MODEL3D_REFERENCE_PROMPT}`');
assert.ok(referenceCallAt > 0, 'the text-to-3D reference step exists');
const referencePresetAt = chatView.indexOf('usesFixedImagePreset(referenceRecipe)');
assert.ok(referencePresetAt > 0 && referencePresetAt < referenceCallAt,
  'the text-to-3D reference step omits the size for a fixed preset');

function chatCallback(name) {
  const prefix = `  const ${name} = useCallback(`;
  const start = chatView.indexOf(prefix);
  assert.notEqual(start, -1, `${name} callback exists`);
  const end = chatView.indexOf('\n  }, [', start);
  assert.notEqual(end, -1, `${name} callback has a dependency list`);
  return `const ${name} = ${chatView.slice(start + prefix.length, end + '\n  }'.length)};`;
}

const callbacks = ['runCapabilityRequest', 'startAssistantResponse', 'handleRetryAssistant', 'handleEditUserMessage'];
const compiledCallbacks = ts.transpileModule(callbacks.map(chatCallback).join('\n'), {
  compilerOptions: { target: ts.ScriptTarget.ES2020 },
}).outputText;

function imageChat(recipe, withAttachment, fixedImagePreset, labels = null, modelName = null) {
  const calls = [];
  const replies = [];
  const image = new Blob(['image'], { type: 'image/png' });
  const imageSettingsCommittedRef = { current: false };
  const model = { name: modelName || `${recipe}-image`, capability: 'image', recipe };
  const user = {
    role: 'user', content: 'A garden',
    ...(withAttachment ? { images: ['data:image/png;base64,AA=='], imageIds: ['image-1'] } : {}),
  };
  const api = {
    imageEdit: async (...args) => { calls.push(['edit', ...args]); return []; },
    imageGeneration: async (...args) => { calls.push(['generate', ...args]); return []; },
  };
  const context = {
    activeId: 'chat', isBusy: false, connectionStatus: 'connected',
    currentModel: model.name, currentModelSnapshot: model, currentLoadedModel: null,
    currentKnownModelInfo: labels ? { labels } : null,
    isCollectionModel: () => false,
    conversations: [{ id: 'chat', messages: [user, { role: 'assistant' }] }],
    threadFollowBottomRef: { current: false }, thinkingSticky: { current: false },
    getApiClient: async () => api, modeSupportsChatCompletions: false,
    fixedImagePreset, usesFixedImagePreset, modelSupportsImageEdit, modelDeclaresImageEdit,
    imageMode: 'generate', imageSettingsCommittedRef,
    imageSettings: { width: 512, height: 512, steps: 4, cfgScale: 1, seed: '' },
    imageSizeTouchedRef: { current: false },
    blobFromDataUrl: () => image,
    imageRegistry: {
      pruneForRestart: () => {},
      resolve: (...args) => { calls.push(['resolve', ...args]); return [{ original: image }]; },
      addOutputsBestEffort: async () => ({}),
    },
    appendAssistantMessage: (_id, reply) => replies.push(reply),
    setConversations: () => {}, setCapabilityBusyConvoIds: () => {}, onRefresh: () => {},
    hasBrowserPromptContext: () => false, holdsVideoJob: () => false, titleFromInput: text => text,
    generateId: () => 'generated-id',
    t: text => text, friendlyErrorMessage: error => error.message, friendlyChatError: text => text,
  };
  const handlers = new Function(...Object.keys(context), `${compiledCallbacks}\nreturn { ${callbacks.join(', ')} };`)(
    ...Object.values(context),
  );
  return { ...handlers, calls, replies, imageSettingsCommittedRef, model, image, user };
}

for (const [label, send] of [
  ['Retry', chat => chat.handleRetryAssistant(1)],
  ['Save & resend', chat => chat.handleEditUserMessage(0, 'A sunny garden')],
  ['New request', chat => chat.startAssistantResponse('chat', chat.model, chat.user, [], [], false)],
]) {
  test(`${label} blocks edits for a fixed-preset request`, async () => {
    const chat = imageChat('loom', true, false);
    await send(chat);
    assert.deepEqual(chat.calls, [], 'Reject before resolving sources or calling the image API');
    assert.equal(chat.imageSettingsCommittedRef.current, false);
    assert.equal(chat.replies.length, 1);
    assert.equal(chat.replies[0].isError, true);
    assert.match(chat.replies[0].content, /Choose a model that supports image editing/);
  });
}

for (const [label, send] of [
  ['Retry', chat => chat.handleRetryAssistant(1)],
  ['Save & resend', chat => chat.handleEditUserMessage(0, 'A sunny garden')],
]) {
  test(`${label} blocks edits for a fixed-preset model named like an editor`, async () => {
    const chat = imageChat('loom', true, true, null, 'Qwen-Image-Edit-Loom');
    await send(chat);
    assert.deepEqual(chat.calls, [], 'A repository name is not a declaration of edit support');
    assert.equal(chat.replies[0].isError, true);
    assert.match(chat.replies[0].content, /Choose a model that supports image editing/);
  });
}

test('Edit mode is allowed for a fixed-preset Loom model that declares edit support', async () => {
  const chat = imageChat('loom', true, true, ['image', 'edit']);
  await chat.handleEditUserMessage(0, 'A sunny garden');
  assert.deepEqual(chat.calls, [
    ['resolve', 'chat', ['image-1']],
    ['edit', chat.model.name, 'A sunny garden', [chat.image], { seed: -1 }],
  ]);
  assert.equal(chat.replies[0].isError, undefined);
});

test('Save & resend sends one edit for an eligible image model', async () => {
  const edit = imageChat('sd-cpp', true, false);
  await edit.handleEditUserMessage(0, 'A sunny garden');
  assert.deepEqual(edit.calls, [
    ['resolve', 'chat', ['image-1']],
    ['edit', edit.model.name, 'A sunny garden', [edit.image], { steps: 4, cfg_scale: 1, seed: -1 }],
  ]);
  assert.equal(edit.replies[0].isError, undefined);
});

test('Retry sends one generation request for a text-only Loom prompt', async () => {
  const generate = imageChat('loom', false, true);
  await generate.handleRetryAssistant(1);
  assert.deepEqual(generate.calls, [['generate', generate.model.name, 'A garden', { seed: -1 }]]);
  assert.equal(generate.replies[0].isError, undefined);
});

test('api.imageGeneration leaves size out unless the caller sets it', async () => {
  const apiSource = fs.readFileSync(path.join(root, 'src/api.ts'), 'utf8');
  const signature = apiSource.indexOf('async imageGeneration(');
  assert.ok(signature > 0, 'api.imageGeneration exists');
  const open = apiSource.indexOf('{', apiSource.indexOf(')', signature));
  const close = apiSource.indexOf('\n  }', open);
  assert.ok(close > open, 'api.imageGeneration body found');
  const body = apiSource.slice(open + 1, close);
  const compiled = ts.transpileModule(`async function imageGeneration(model, prompt, opts) {${body}}`, {
    compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
  });
  assert.equal((compiled.diagnostics || []).length, 0);
  const imageGeneration = new Function(`${compiled.outputText}\nreturn imageGeneration;`)();
  const requests = [];
  const client = {
    _json: async (_path, init) => {
      requests.push(init.body);
      return { data: [{ b64_json: 'AA==' }] };
    },
  };
  await imageGeneration.call(client, 'Beers-SFT-Loom', 'A garden', { seed: -1 });
  assert.equal('size' in requests[0], false, 'a fixed-preset model must not receive a default size');
  assert.equal(requests[0].model, 'Beers-SFT-Loom');
  assert.equal(requests[0].response_format, 'b64_json');
  await imageGeneration.call(client, 'z-image-turbo', 'A garden', { n: 1, size: '1024x1024' });
  assert.equal(requests[1].size, '1024x1024', 'an explicit size is sent unchanged');
  await imageGeneration.call(client, 'z-image-turbo', 'A garden', { size: '   ' });
  assert.equal('size' in requests[2], false, 'a blank size is treated as omitted');
});

const compiledAttachments = ts.transpileModule(
  [chatCallback('addAttachments'), chatCallback('releaseImagePreview')].join('\n'),
  { compilerOptions: { target: ts.ScriptTarget.ES2020 } },
).outputText;

function attachHarness({ maxImageAttachments = 1, fixedImagePreset = false,
  toLoomReference = async file => file } = {}) {
  const state = { pending: [], errors: [] };
  const sequence = { current: 0 };
  const validations = [];
  const previewUrls = new Set();
  const mediaUrls = new Set();
  const context = {
    isOpenMossTts: false, openMossMode: 'generate', canUseAudioInput: false,
    currentCapability: 'image', imageMode: 'edit', modeSupportsChatCompletions: false,
    model3dSettings: { sourceMode: 'text' },
    acceptsImageAttachments: true, setPendingAudioFiles: () => {},
    pendingImages: state.pending,
    setPendingImages: updater => {
      state.pending = typeof updater === 'function' ? updater(state.pending) : updater;
    },
    maxImageAttachments, imageSelectionSeqRef: sequence, fixedImagePreset, toLoomReference,
    imageRegistry: {
      validateUploadBytes: files => new Promise(resolve => validations.push({ files, resolve })),
    },
    createImageEditPreview: file => `blob:${file.name}`,
    imageToBase64: async file => `data:${file.name}`,
    blobToDataUrl: async () => 'data:source',
    setImageAttachmentError: message => state.errors.push(message),
    t: text => text,
    imagePreviewUrlsRef: { current: previewUrls },
    generatedMediaUrlsRef: { current: mediaUrls },
  };
  const handlers = new Function(
    ...Object.keys(context),
    `${compiledAttachments}\nreturn { addAttachments, releaseImagePreview };`,
  )(...Object.values(context));
  return {
    ...handlers, validations, previewUrls, mediaUrls, errors: state.errors, sequence,
    setPending: images => { state.pending = images; },
    selected: () => state.pending.map(image => image.original.name),
  };
}

test('A superseded single reference keeps the newest selection', async () => {
  const harness = attachHarness();
  harness.previewUrls.add('blob:first.png');
  harness.mediaUrls.add('blob:first.png');
  const revoked = [];
  const originalRevoke = URL.revokeObjectURL;
  URL.revokeObjectURL = url => revoked.push(url);
  try {
    const older = harness.addAttachments([new File(['a'], 'first.png', { type: 'image/png' })]);
    const newer = harness.addAttachments([new File(['b'], 'second.png', { type: 'image/png' })]);
    assert.equal(harness.validations.length, 2, 'both selections validate');
    harness.validations[1].resolve();
    await newer;
    assert.deepEqual(harness.selected(), ['second.png']);
    harness.validations[0].resolve();
    await older;
    assert.deepEqual(harness.selected(), ['second.png'], 'the older selection must not win');
    assert.deepEqual(revoked, ['blob:first.png'], 'the discarded preview is released');
    assert.equal(harness.previewUrls.size, 0, 'the discarded preview stops being tracked');
    assert.equal(harness.mediaUrls.size, 0, 'the discarded preview stops being tracked as media');
    assert.deepEqual(harness.errors.filter(Boolean), []);
  } finally {
    URL.revokeObjectURL = originalRevoke;
  }
});

test('Restoring a branched edit supersedes a reference still being prepared', async () => {
  const restoreAt = chatView.indexOf('if (branchDraft.imageEdit) {');
  assert.ok(restoreAt > 0, 'the branch restore path exists');
  const restore = chatView.slice(restoreAt, chatView.indexOf('setPendingImages(', restoreAt));
  assert.ok(restore.includes('imageSelectionSeqRef.current += 1'),
    'the restore advances the selection sequence before it sets the reference');

  const harness = attachHarness();
  const older = harness.addAttachments([new File(['a'], 'older.png', { type: 'image/png' })]);
  harness.restoreBranch = files => {
    harness.sequence.current += 1;
    harness.setPending(files.map(file => ({ preview: `blob:${file.name}`, original: file })));
  };
  harness.restoreBranch([new File(['b'], 'restored.png', { type: 'image/png' })]);
  harness.validations[0].resolve();
  await older;
  assert.deepEqual(harness.selected(), ['restored.png'], 'the restored reference must not be replaced');
});

test('A single reference selection completes normally', async () => {
  const harness = attachHarness();
  const pending = harness.addAttachments([new File(['a'], 'only.png', { type: 'image/png' })]);
  harness.validations[0].resolve();
  await pending;
  assert.deepEqual(harness.selected(), ['only.png']);
  assert.deepEqual(harness.errors.filter(Boolean), []);
});

test('A fixed-preset edit converts a WebP reference before it is uploaded', async () => {
  const converted = [];
  const harness = attachHarness({
    fixedImagePreset: true,
    toLoomReference: async file => {
      converted.push(file.name);
      return new File(['png'], 'reference.png', { type: 'image/png' });
    },
  });
  const pending = harness.addAttachments([new File(['webp'], 'photo.webp', { type: 'image/webp' })]);
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(harness.validations.length, 1);
  assert.deepEqual(harness.validations[0].files.map(file => file.name), ['reference.png'],
    'validation sees the converted reference');
  harness.validations[0].resolve();
  await pending;
  assert.deepEqual(harness.selected(), ['reference.png']);
  assert.deepEqual(converted, ['photo.webp']);
});
