const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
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

const { capabilityFromModelInfo, usesFixedImagePreset } = loadTypeScriptModule(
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

console.log('Loom image settings checks passed.');
