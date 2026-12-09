const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const chat = fs.readFileSync(path.join(root, 'src/components/ChatView.tsx'), 'utf8');
const styles = fs.readFileSync(path.join(root, 'src/styles/styles.css'), 'utf8');

const userActions = chat.slice(chat.indexOf("if (message.role === 'user')"), chat.indexOf('const displayModel = message.model'));
assert.match(userActions, /!isEditing && \(message\.content \|\| onBranch\) && \(\s*<div className="message__actions"/);
assert.match(userActions, /<CopyButton text=\{message\.content\} \/>/);
assert.match(userActions, /onEditUser && message\.content && \(\s*<button[\s\S]*?t\('Edit & resend'\)/);
assert.match(chat, /<CopyButton text=\{message\.content \|\| message\.thinking \|\| ''\}/);

const copyButton = chat.slice(chat.indexOf('const CopyButton'), chat.indexOf('const MessageBubble'));
assert.match(copyButton, /\.then\(\(\) => setState\('copied'\)\)/);
assert.match(copyButton, /\.catch\(\(\) => setState\('failed'\)\)/);
assert.match(copyButton, /setTimeout\(\(\) => setState\('idle'\), 2000\)/);
assert.match(copyButton, /name=\{state === 'copied' \? 'check' : 'copy'\}/);
assert.match(styles, /\.message__action--copied[\s\S]*?color:\s*var\(--success\)/);
assert.match(styles, /\.message__action--failed[\s\S]*?color:\s*var\(--danger\)/);

const generatedImages = chat.slice(chat.indexOf('{message.generatedImages && message.generatedImages.length > 0 && ('), chat.indexOf('{message.audioUrl && ('));
assert.doesNotMatch(generatedImages, /href=\{src\}/, 'generated images download through a Blob, not a data: href');
assert.match(generatedImages, /downloadImage\(src, filename\)/);
assert.match(generatedImages, /\.catch\(\(\) => setFailedImageIndex\(i\)\)/);
assert.match(generatedImages, /message__image-download-status\" role=\"alert\"/);
assert.match(styles, /\.message__image-download--failed\s*\{[^}]*color:\s*var\(--danger\)/);
assert.match(generatedImages, /message\.generatedImageNames\?\.\[i\]/);
assert.match(generatedImages, /aria-label=\{`\$\{failedImageIndex === i \? t\('Retry download'\) : t\('Download'\)\} \$\{t\('Image'\)\} \$\{i \+ 1\}`\}/);
assert.match(chat, /generatedImageNames: undefined,/, 'image names are stripped before persisting');
assert.match(styles, /\.message__image-download\s*\{\s*position:\s*absolute;/);
assert.match(styles, /\.message__image-item\s*\{[^}]*align-self:\s*flex-start;/);

function extractFunction(name) {
  const source = chat.match(new RegExp(`function ${name}\\([^)]*\\): string \\{[\\s\\S]*?\\n\\}`))?.[0];
  assert.ok(source, `${name} helper exists`);
  return source;
}
const helperJs = ts.transpileModule(`${extractFunction('imageDownloadExtension')}\n${extractFunction('imageDownloadName')}`, {
  compilerOptions: { target: ts.ScriptTarget.ES2022 },
}).outputText;
const { imageDownloadExtension, imageDownloadName } = Function(`${helperJs}\nreturn { imageDownloadExtension, imageDownloadName };`)();

assert.equal(imageDownloadExtension('data:image/png;base64,AA=='), 'png');
assert.equal(imageDownloadExtension('data:image/jpeg;base64,AA=='), 'jpg');
assert.equal(imageDownloadExtension('data:image/webp;base64,AA=='), 'webp');
assert.equal(imageDownloadExtension('data:image/svg+xml;base64,AA=='), 'svg');
assert.equal(imageDownloadExtension('https://example.org/image.gif?cache=1'), 'gif');

assert.equal(imageDownloadName('data:image/png;base64,AA==', 'SD-Turbo-1.png', 'fallback-1'), 'SD-Turbo-1.png');
assert.equal(imageDownloadName('data:image/jpeg;base64,AA==', 'SD-Turbo-edit-2.png', 'fallback-1'), 'SD-Turbo-edit-2.jpg');
assert.equal(imageDownloadName('data:image/png;base64,AA==', '', 'Flux 2 Klein-3'), 'Flux-2-Klein-3.png');
assert.equal(imageDownloadName('data:image/png;base64,AA==', undefined, 'lemonade-image-1'), 'lemonade-image-1.png');
assert.equal(imageDownloadName('data:image/png;base64,AA==', '../../evil/name.png', 'x'), '..-..-evil-name.png');

const helperSource = name => chat.match(new RegExp(`function ${name}\\([\\s\\S]*?\\n\\}`))?.[0];
const branchSource = ['branchTitle', 'isPersistableAssistantMessage', 'createConversationBranch'].map(helperSource);
assert.ok(branchSource.every(Boolean), 'branch helpers exist');
const branchJs = ts.transpileModule(branchSource.join('\n'), {
  compilerOptions: { target: ts.ScriptTarget.ES2022 },
}).outputText;
let nextId = 0;
const createBranch = Function('generateId', 'deriveTitle', branchJs + '\nreturn createConversationBranch;')(
  () => 'branch-' + ++nextId, messages => messages[0].content,
);
const t = (_key, { title }) => 'Branch: ' + title;
const model = { name: 'first-model' };
const source = {
  id: 'original', title: 'Question', model: { name: 'later-model' }, updatedAt: 0,
  messages: [
    { role: 'user', content: '[image prompt not persisted]', fromBrowserPrompt: true, model },
    { role: 'assistant', content: 'Answer', model },
    { role: 'user', content: 'Later' },
    { role: 'assistant', content: 'Later answer', model },
    { role: 'user', content: 'Failed' },
    { role: 'assistant', content: "I couldn't complete that request.", isError: true },
    { role: 'user', content: 'Retry me' },
  ],
};
const first = createBranch(source, 1, t);
const second = createBranch(source, 1, t);
const nested = createBranch(first, 1, t);
assert.equal(new Set([source.id, first.id, second.id, nested.id]).size, 4);
assert.deepEqual(first.messages, source.messages.slice(0, 2));
assert.notEqual(first.messages, source.messages);
assert.equal(first.model, model);
assert.equal(first.branchedFrom, source.id);
assert.equal(first.title, 'Branch: Question', 'titles come from the stored title, not redacted content');
assert.equal(nested.title, first.title, 'branch titles do not accumulate prefixes');
assert.equal(nested.branchedFrom, first.id);
assert.equal(nested.messages[0].fromBrowserPrompt, true, 'imported content retains its tool restrictions');
first.messages.push({ role: 'user', content: 'New branch message' });
assert.equal(source.messages[2].content, 'Later');
assert.equal(second.messages.length, 2);
assert.equal(createBranch(source, 99, t), null);
assert.equal(createBranch(source, 5, t), null, 'error replies cannot be branched');
assert.deepEqual(createBranch(source, 2, t).messages, source.messages.slice(0, 2), 'a user branch ends before that message');
assert.deepEqual(createBranch(source, 6, t).messages, source.messages.slice(0, 4), 'a user branch drops trailing failed turns');
assert.deepEqual(createBranch(source, 0, t).messages, []);
const videoJob = { id: 'job-1', baseUrl: 'http://server' };
const withJob = { ...source, messages: [...source.messages.slice(0, 3), { role: 'assistant', content: 'Lost contact with the video job.', videoJob, model }] };
const jobBranch = createBranch(withJob, 3, t);
assert.equal(jobBranch.messages.at(-1).videoJob, undefined, 'a branch never shares a resumable video job');
assert.equal(withJob.messages[3].videoJob, videoJob, 'the source keeps its video job');
for (const index of [0, 1, 2, 6]) {
  const branch = createBranch(source, index, t);
  const last = branch.messages.at(-1);
  assert.ok(!last || (last.role === 'assistant' && !last.isError), `branch from ${index} ends on a successful reply`);
}
assert.match(chat, /onBranch=\{!isBusy && !msg\.isError \? \(\) => handleBranchConversation\(i\) : undefined\}/);
assert.match(chat, /<Icon name="git-branch-plus" size=\{13\} \/> \{t\('Branch conversation'\)\}/);
assert.match(userActions, /\{branchAction\}/);
assert.match(chat.slice(chat.indexOf('const displayModel = message.model')), /\{branchAction\}/);
assert.match(chat, /setConversations\(prev => \[branch, \.\.\.prev\]\);\s*setActiveId\(branch\.id\);/);
assert.match(chat, /branchedFrom: typeof obj\.branchedFrom === 'string'/, 'branch lineage survives reload');
assert.match(chat, /c\.branchedFrom \? branchTitle\(titleFromInput\(text/, 'editing a branch keeps its label');
assert.match(chat, /imageMessageId: originalUserMessage\.imageMessageId \?\? generateId\(\)/, 'retried turns are tagged');
assert.match(chat, /imageMessageId: originalMessage\.imageMessageId \?\? generateId\(\)/, 'edited turns are tagged');
assert.match(chat, /setDraftFromBrowserPrompt\(!!source\.fromBrowserPrompt\)/, 'a restored imported prompt keeps its provenance');
assert.match(chat, /fromBrowserPrompt: isExternalPrompt \|\| draftFromBrowserPrompt \|\| undefined/, 'the resent imported prompt stays tool-restricted');
const branchHandler = chat.slice(chat.indexOf('const handleBranchConversation'), chat.indexOf('const handleEmptyStateModelSelect'));
assert.doesNotMatch(branchHandler, /createImageEditPreview/, 'branch attachments are not restored before the model switch settles');
const branchDraftEffect = chat.slice(chat.indexOf('if (!branchDraft) return;'));
assert.match(branchDraftEffect, /setImageMode\('edit'\)/, 'image-edit drafts return in edit mode');
assert.match(branchDraftEffect, /void addAttachments\(branchDraft\.files, isCurrent\)/, 'chat drafts use the regular attachment encoding');
assert.match(chat, /if \(!canSubmitContent \|\| isBusy \|\| !currentModelSnapshot \|\| branchDraft\) return;/, 'Enter and programmatic sends wait for branch attachments');
assert.match(chat, /const canSubmit = !!currentModel && !isBusy && !branchDraft/, 'the Send button waits for branch attachments');
assert.ok(chat.indexOf('if (!branchDraft) return;') > chat.indexOf('const addAttachments'), 'branch draft effect runs after the model-switch resets');

// Exercise the real attachment callback and restore effects with deferred image encoding.
const restoreSource = chat.slice(chat.indexOf('  const addAttachments ='), chat.indexOf('  const handlePaste ='));
const restoreJs = ts.transpileModule(restoreSource, {
  compilerOptions: { target: ts.ScriptTarget.ES2022 },
}).outputText;
const runRestore = Function('ctx', `
  const {
    useCallback, useEffect, activeId, activeIdRef, branchDraft, branchRestoreTokenRef,
    currentModel, supportsImageEdit, setBranchDraft, inputValue, pendingImages,
    setPendingImages, setDraftFromBrowserPrompt, isOpenMossTts, openMossMode,
    canUseAudioInput, currentCapability, modeSupportsChatCompletions,
    acceptsImageAttachments, imageMode, model3dSettings, MAX_IMAGES, t,
    imageToBase64, createImageEditPreview, setImageAttachmentError,
    imageSelectionSeqRef, maxImageAttachments, releaseImagePreview,
    fixedImagePreset, toLoomReference, setImageMode,
  } = ctx;
  ${restoreJs}
`);

async function checkBranchRestore(cancel) {
  const file = { type: 'image/png', size: 1 };
  const originalDraft = { conversationId: 'branch', model: 'vision', files: [file], imageEdit: false };
  let draft = originalDraft;
  let provenance = true;
  let images = [];
  let finishEncoding;
  let encodeCalls = 0;
  const encoding = new Promise(resolve => { finishEncoding = resolve; });
  const activeIdRef = { current: 'branch' };
  const branchRestoreTokenRef = { current: null };
  const cleanups = [];
  const ctx = {
    useCallback: callback => callback,
    useEffect: effect => { cleanups.push(effect()); },
    activeId: 'branch', activeIdRef, branchDraft: draft, branchRestoreTokenRef,
    currentModel: 'vision', supportsImageEdit: false, inputValue: '',
    pendingImages: images, isOpenMossTts: false, openMossMode: 'design',
    canUseAudioInput: false, currentCapability: 'chat', modeSupportsChatCompletions: true,
    acceptsImageAttachments: true, imageMode: 'generate', model3dSettings: { sourceMode: 'text' },
    MAX_IMAGES: 4, t: text => text, setImageAttachmentError: () => {},
    createImageEditPreview: () => assert.fail('chat restore must not create blob previews'),
    releaseImagePreview: () => assert.fail('chat restore must not release a preview'),
    imageSelectionSeqRef: { current: 0 }, maxImageAttachments: 4,
    fixedImagePreset: false,
    toLoomReference: () => assert.fail('chat restore must not convert a reference'),
    imageToBase64: () => { encodeCalls++; return encoding; },
    setBranchDraft: update => { draft = typeof update === 'function' ? update(draft) : update; },
    setPendingImages: update => { images = typeof update === 'function' ? update(images) : update; },
    setDraftFromBrowserPrompt: value => { provenance = value; },
    setImageMode: () => assert.fail('a chat draft is not restored in edit mode'),
  };
  runRestore(ctx);
  // A render caused by unrelated state must not start a second conversion.
  runRestore({ ...ctx, useEffect: effect => { effect(); } });
  assert.equal(encodeCalls, 1);
  assert.equal(draft, originalDraft, 'restore stays pending during encoding');
  assert.equal(provenance, true, 'an image-only imported draft keeps its provenance');
  assert.deepEqual(images, []);
  const replacement = { ...originalDraft, conversationId: 'other' };
  if (cancel === 'navigate') activeIdRef.current = 'other';
  if (cancel === 'cleanup') cleanups.forEach(cleanup => cleanup?.());
  if (cancel) draft = replacement;
  finishEncoding('data:image/jpeg;base64,AA==');
  await new Promise(resolve => setImmediate(resolve));
  assert.deepEqual(images, cancel ? [] : [{ preview: 'data:image/jpeg;base64,AA==', original: file }]);
  assert.equal(draft, cancel ? replacement : null, 'stale completion cannot clear a newer draft');
}

function checkBranchRestoreImageEdit() {
  const files = [{ type: 'image/png', size: 1, name: 'a.png' },
                 { type: 'image/png', size: 1, name: 'b.png' }];
  let images = [];
  let draft = { conversationId: 'branch', model: 'loom', files, imageEdit: true };
  const imageSelectionSeqRef = { current: 3 };
  const ctx = {
    useCallback: callback => callback,
    useEffect: effect => { effect(); },
    activeId: 'branch', activeIdRef: { current: 'branch' }, branchDraft: draft,
    branchRestoreTokenRef: { current: null },
    currentModel: 'loom', supportsImageEdit: true, inputValue: '',
    pendingImages: images, isOpenMossTts: false, openMossMode: 'design',
    canUseAudioInput: false, currentCapability: 'chat', modeSupportsChatCompletions: true,
    acceptsImageAttachments: true, imageMode: 'generate', model3dSettings: { sourceMode: 'text' },
    MAX_IMAGES: 4, t: text => text, setImageAttachmentError: () => {},
    fixedImagePreset: true, imageSelectionSeqRef,
    createImageEditPreview: file => `blob:${file.name}`,
    imageToBase64: () => assert.fail('an image-edit draft restores previews directly'),
    setImageMode: mode => { assert.equal(mode, 'edit'); },
    setBranchDraft: update => { draft = typeof update === 'function' ? update(draft) : update; },
    setPendingImages: update => { images = typeof update === 'function' ? update(images) : update; },
    setDraftFromBrowserPrompt: () => {},
  };
  runRestore(ctx);
  assert.deepEqual(images.map(image => image.original.name), ['a.png'],
    'a fixed-preset edit restores one reference');
  assert.equal(imageSelectionSeqRef.current, 4, 'the restore supersedes a reference still being prepared');
}

(async () => {
  await checkBranchRestore(null);
  await checkBranchRestore('navigate');
  await checkBranchRestore('cleanup');
  checkBranchRestoreImageEdit();
  console.log('Chat message actions regression checks passed.');
})().catch(error => {
  console.error(error);
  process.exitCode = 1;
});
