const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const source = path.join(__dirname, '../src/features/chat/thinkingMode.ts');
const compiled = ts.transpileModule(fs.readFileSync(source, 'utf8'), {
  fileName: source,
  compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
  reportDiagnostics: true,
});
assert.equal((compiled.diagnostics || []).filter(d => d.category === ts.DiagnosticCategory.Error).length, 0);
const mod = { exports: {} };
new Function('module', 'exports', compiled.outputText)(mod, mod.exports);
const { chatThinkingModes, chatThinkingModesForModel, resolveChatThinkingMode, chatThinkingParams, chatThinkingLabel, chatThinkingDescription } = mod.exports;

const binary = ['normal', 'off'];
assert.deepEqual(chatThinkingModes(), binary);
assert.deepEqual(chatThinkingModes([]), binary);
assert.deepEqual(chatThinkingModes(['none']), binary);
assert.deepEqual(chatThinkingParams('normal'), { enable_thinking: true });
assert.deepEqual(chatThinkingParams('off'), { enable_thinking: false });

const qwen = chatThinkingModes(['none', 'low', 'medium', 'xhigh', 'low', null, 'invalid level']);
assert.deepEqual(qwen, ['default', 'effort:none', 'effort:low', 'effort:medium', 'effort:xhigh']);
assert.equal(resolveChatThinkingMode('normal', qwen), 'default');
assert.equal(resolveChatThinkingMode('off', qwen), 'effort:none');
assert.equal(resolveChatThinkingMode('effort:none', binary), 'off');
assert.equal(resolveChatThinkingMode('effort:xhigh', qwen), 'effort:xhigh');
assert.equal(resolveChatThinkingMode('effort:high', qwen), 'default');
assert.equal(resolveChatThinkingMode('effort:xhigh', binary), 'normal');
assert.deepEqual(chatThinkingParams('default'), {});
for (const effort of ['none', 'low', 'medium', 'high', 'xhigh', 'max', 'minimal', 'custom-level']) {
  assert.deepEqual(chatThinkingParams(`effort:${effort}`), { reasoning_effort: effort });
}
const noOff = chatThinkingModes(['low', 'high', 'custom-level']);
assert.deepEqual(noOff, ['default', 'effort:low', 'effort:high', 'effort:custom-level']);
assert.equal(resolveChatThinkingMode('off', noOff), 'default');
assert.equal(chatThinkingLabel('effort:xhigh'), 'Extra high');
assert.equal(chatThinkingLabel('effort:none'), 'Off');
assert.equal(chatThinkingLabel('effort:custom-level'), 'Custom-level');
assert.equal(chatThinkingDescription('normal'), 'Model thinks before answering');
assert.equal(chatThinkingDescription('default'), 'Use model default');
for (const mode of ['off', 'effort:none', 'effort:off']) {
  assert.equal(chatThinkingDescription(mode), 'Disable or minimize reasoning');
}
for (const effort of ['minimal', 'low', 'medium', 'high', 'xhigh', 'max', 'custom-level', 'future_effort']) {
  assert.equal(chatThinkingDescription(`effort:${effort}`), null);
}
// A render before loading must not discard the raw preference before sending.
const savedEffort = 'effort:xhigh';
const preparedModels = [
  { model_name: 'Omni' },
  { model_name: 'Primary', reasoning_effort_levels: ['none', 'low', 'medium', 'xhigh'] },
  { model_name: 'Vision', reasoning_effort_levels: ['low', 'high'] },
];
assert.equal(resolveChatThinkingMode(savedEffort, chatThinkingModesForModel('Primary', [])), 'normal');
assert.deepEqual(
  chatThinkingParams(resolveChatThinkingMode(savedEffort, chatThinkingModesForModel('primary', preparedModels))),
  { reasoning_effort: 'xhigh' },
);
assert.deepEqual(chatThinkingModesForModel('Primary', preparedModels), qwen);
assert.deepEqual(
  chatThinkingParams(resolveChatThinkingMode(savedEffort, chatThinkingModesForModel('Vision', preparedModels))),
  {},
);
assert.deepEqual(chatThinkingModesForModel('Omni', preparedModels), binary);

const chat = fs.readFileSync(path.join(__dirname, '../src/components/ChatView.tsx'), 'utf8');
assert.match(chat, /const thinkingModelName = isCollectionModel\(currentKnownModelInfo\)\s*\? getPrimaryChatComponent\(currentKnownModelInfo, knownModelInfos\) \|\| currentModel\s*:\s*currentModel;/);
assert.match(chat, /const thinkingModes = chatThinkingModesForModel\(thinkingModelName, loadedModels\)/);
assert.match(chat, /const thinkingPreference = thinkingPreferences\.get\(thinkingPreferenceKey\) \?\? loadChatThinkingMode\(currentModel\)/);
assert.match(chat, /const requestThinkingMode = resolveChatThinkingMode\(\s*thinkingPreference, chatThinkingModesForModel\(requestModelName, requestLoadedModels\),\s*\)/);
assert.match(chat, /await startAssistantResponse\(\s*convoId,\s*preparedSnapshot,[\s\S]*?false,\s*preparedLoadedModels,\s*\)/);
console.log('chat thinking capability, request and description tests passed');
