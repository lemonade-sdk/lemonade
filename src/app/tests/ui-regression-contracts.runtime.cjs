const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const ts = require('typescript');

const root = path.resolve(__dirname, '..');
const files = {
  app: path.join(root, 'src/App.tsx'),
  chat: path.join(root, 'src/components/ChatView.tsx'),
  connect: path.join(root, 'src/components/ConnectView.tsx'),
  apps: path.join(root, 'src/components/AppsView.tsx'),
  backendManager: path.join(root, 'src/components/BackendManager.tsx'),
  modelManager: path.join(root, 'src/components/ModelManager.tsx'),
  catalogLayout: path.join(root, 'src/components/WorkspaceCatalogLayout.tsx'),
  mcpPanel: path.join(root, 'src/components/McpPanel.tsx'),
  api: path.join(root, 'src/api.ts'),
  mcpRuntime: path.join(root, 'src/tools/mcpRuntime.ts'),
  navigation: path.join(root, 'src/features/navigation/workspaceNavigation.ts'),
};
const sources = Object.fromEntries(Object.entries(files).map(([key, filename]) => [key, fs.readFileSync(filename, 'utf8')]));
const styles = fs.readFileSync(path.join(root, 'src/styles/styles.css'), 'utf8');
const fontStack = filename => fs.readFileSync(path.join(root, filename), 'utf8')
  .match(/--font-sans:\s*([^;]+);/)?.[1]?.replace(/\s+/g, ' ').trim() || '';
const appFontStack = fontStack('src/styles/tokens.css');
assert.match(appFontStack, /system-ui.*"Microsoft YaHei UI"/);
assert.doesNotMatch(appFontStack, /"Microsoft YaHei"/);
assert.equal(fontStack('src/styles/critical.generated.css'), appFontStack);

for (const [key, filename] of Object.entries(files)) {
  const compiled = ts.transpileModule(sources[key], {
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
}

// JSX text and JSX attribute strings are not JavaScript string literals: a `\uXXXX`
// sequence there reaches the user verbatim instead of the character it names.
const jsxEscape = /\\(?:u\{[0-9a-fA-F]+\}|u[0-9a-fA-F]{4}|x[0-9a-fA-F]{2})/;
// Prose em dashes are disallowed in rendered UI copy. A standalone
// em dash may still represent an unavailable value.
const proseEmDash = /[\p{L}\p{N}]\s*—\s*[\p{L}\p{N}]/u;
const decodeJsxEmDash = text => text.replace(/&(?:mdash|#(?:0*8212|x0*2014));/g, '—');
assert.match(
  'Model tuning details are unavailable — for this model.',
  proseEmDash,
  'proseEmDash must detect sentence-style em dashes',
);
assert.doesNotMatch(
  '—',
  proseEmDash,
  'proseEmDash must allow standalone unavailable-value placeholders',
);
for (const entity of ['&mdash;', '&#8212;', '&#x2014;']) {
  assert.match(decodeJsxEmDash(`Alpha ${entity} Beta`), proseEmDash);
}
assert.doesNotMatch(decodeJsxEmDash('&mdash;'), proseEmDash);

const collectTsx = dir => fs.readdirSync(dir, { withFileTypes: true }).flatMap(entry => {
  const full = path.join(dir, entry.name);
  if (entry.isDirectory()) return collectTsx(full);
  return entry.isFile() && full.endsWith('.tsx') ? [full] : [];
});

const isFunctionBoundary = node => (
  ts.isArrowFunction(node)
  || ts.isFunctionExpression(node)
  || ts.isFunctionDeclaration(node)
  || ts.isMethodDeclaration(node)
  || ts.isGetAccessorDeclaration(node)
  || ts.isSetAccessorDeclaration(node)
);

const staticTemplateText = node => [node.head.text, ...node.templateSpans.flatMap(span => [
  ts.isStringLiteral(span.expression) || ts.isNoSubstitutionTemplateLiteral(span.expression)
    ? span.expression.text : 'x',
  span.literal.text,
])].join('');
const emptyTemplateSource = ts.createSourceFile(
  'empty-template.tsx', '<span>{`${""}—${""}`}</span>', ts.ScriptTarget.ES2022, true, ts.ScriptKind.TSX,
);
const emptyTemplate = emptyTemplateSource.statements[0].expression.children.find(ts.isJsxExpression).expression;
assert.equal(staticTemplateText(emptyTemplate), '—', 'preserve empty static template substitutions');

for (const filename of collectTsx(path.join(root, 'src'))) {
  const sourceFile = ts.createSourceFile(
    filename,
    fs.readFileSync(filename, 'utf8'),
    ts.ScriptTarget.ES2022,
    true,
    ts.ScriptKind.TSX,
  );

  const failAtNode = (node, message) => {
    const { line } = sourceFile.getLineAndCharacterOfPosition(node.getStart(sourceFile));
    assert.fail(`${path.relative(root, filename)}:${line + 1} ${message}`);
  };

  const checkUiCopy = (node, text) => {
    if (proseEmDash.test(text)) {
      failAtNode(node, 'contains an em dash used as UI prose punctuation; use normal punctuation instead');
    }
  };

  // Ignore implementation strings in helpers, callbacks, prompts and logs.
  const isDirectlyRenderedJsxExpression = node => {
    let current = node.parent;
    while (current) {
      if (ts.isJsxExpression(current)) return true;
      if (isFunctionBoundary(current)) return false;
      current = current.parent;
    }
    return false;
  };

  const visit = node => {
    if (ts.isJsxText(node)) {
      const text = node.getText(sourceFile);
      const found = text.match(jsxEscape);
      if (found) failAtNode(node, `renders "${found[0]}" literally; write the character itself`);
      checkUiCopy(node, decodeJsxEmDash(text));
    }
    if (ts.isStringLiteral(node)) {
      const isJsxAttribute = node.parent && ts.isJsxAttribute(node.parent);
      if (isJsxAttribute) {
        const found = node.getText(sourceFile).match(jsxEscape);
        if (found) failAtNode(node, `renders "${found[0]}" literally; write the character itself`);
        checkUiCopy(node, decodeJsxEmDash(node.text));
      } else if (isDirectlyRenderedJsxExpression(node)) {
        checkUiCopy(node, node.text);
      }
    }
    if (ts.isNoSubstitutionTemplateLiteral(node) && isDirectlyRenderedJsxExpression(node)) {
      checkUiCopy(node, node.text);
    }
    if (ts.isTemplateExpression(node) && isDirectlyRenderedJsxExpression(node)) {
      const text = staticTemplateText(node);
      checkUiCopy(node, text);
    }
    ts.forEachChild(node, visit);
  };
  visit(sourceFile);
}

// The accent stays yellow in both themes but every --bg-* token flips from
// near-black to near-white, so accent-background text must come from --accent-on.
const accentBackground = /background(?:-color)?:\s*var\(--accent(?:-hover|-strong)?\)/;
const themeFlippedText = /color:\s*var\(--bg-[\w-]+\)/;

for (const stylesheet of ['src/styles/styles.css', 'src/styles/critical.generated.css']) {
  const css = fs.readFileSync(path.join(root, stylesheet), 'utf8');
  for (const [, selector, body] of css.matchAll(/([^{}]+)\{([^{}]*)\}/g)) {
    if (accentBackground.test(body) && themeFlippedText.test(body)) {
      assert.fail(`${stylesheet}: ${selector.trim().split('\n').pop().trim()} puts theme-flipped text on an accent background; use var(--accent-on)`);
    }
  }
}

assert.match(sources.app, /<span className="titlebar__brand-name">lemonade<\/span>/);
assert.match(sources.app, /type="search"[\s\S]*?role="combobox"[\s\S]*?aria-expanded=\{navigationSearchOpen\}/);
assert.match(sources.app, /aria-activedescendant=/);
assert.match(sources.app, /className=\{`titlebar\$\{isDesktop \? ' titlebar--desktop' : ''\}`\}/);
assert.match(sources.app, /className="titlebar__window-btn titlebar__window-btn--minimize"[\s\S]*?onClick=\{\(\) => window\.api\?\.minimizeWindow\?\.\(\)\}[\s\S]*?aria-label=(?:"Minimize"|\{t\('Minimize'\)\})/);
assert.match(styles, /\.titlebar\s*\{[\s\S]*?grid-template-columns:\s*minmax\(0, 1fr\) auto minmax\(0, 1fr\)/);
assert.match(styles, /\.titlebar__utilities-toggle\s*\{[\s\S]*?border:\s*1px solid var\(--border-subtle\)/);
assert.match(styles, /\.titlebar--desktop \.titlebar__utilities-toggle,[\s\S]*?\.titlebar--desktop \.titlebar__utilities-toggle:hover,[\s\S]*?\.titlebar--desktop \.titlebar__utilities-toggle\[aria-expanded="true"\]\s*\{\s*border-color:\s*transparent/);
assert.match(styles, /\.titlebar--desktop \.titlebar__window-btn--minimize\s*\{\s*position:\s*relative/);
assert.match(styles, /\.titlebar--desktop \.titlebar__window-btn--minimize::before\s*\{[\s\S]*?content:\s*'';[\s\S]*?position:\s*absolute;[\s\S]*?inset-inline-start:\s*-1px;[\s\S]*?width:\s*1px;[\s\S]*?height:\s*25px;[\s\S]*?background:\s*linear-gradient\([\s\S]*?transparent 0%,[\s\S]*?color-mix\(in srgb, var\(--border-strong\) 70%, transparent\) 50%,[\s\S]*?transparent 100%[\s\S]*?pointer-events:\s*none/);
assert.match(styles, /@media \(max-width: 900px\)[\s\S]*?\.titlebar\.titlebar--desktop\s*\{[\s\S]*?column-gap:\s*var\(--space-1\)/);
assert.match(styles, /@media \(max-width: 900px\)[\s\S]*?\.titlebar--desktop \.titlebar__brand\s*\{[\s\S]*?margin-inline-start:\s*var\(--space-1\)/);
assert.match(styles, /@media \(max-width: 820px\)[\s\S]*?\.titlebar--desktop \.titlebar__nav\s*\{[\s\S]*?transform:\s*translateX\(clamp\(-44px, calc\(\(100vw - 820px\) \* 0\.2\), 0px\)\)/);
assert.match(styles, /\.titlebar--desktop \.titlebar__right,[\s\S]*?\.titlebar--desktop \.titlebar__utility-menu\s*\{\s*gap:\s*var\(--space-1\)/);
assert.match(styles, /@media \(max-width: 480px\)[\s\S]*?\.titlebar\.titlebar--desktop\s*\{[\s\S]*?grid-template-columns:\s*minmax\(0, 1fr\) auto minmax\(0, 1fr\)/);
assert.match(styles, /@media \(max-width: 480px\)[\s\S]*?\.titlebar--desktop \.titlebar__nav button\s*\{[\s\S]*?min-width:\s*30px/);

assert.match(sources.chat, /role="menuitem"[\s\S]*?data-mcp-entry="tools"[\s\S]*?aria-label=(?:"Tools"|\{t\('Tools'\)\})/);
assert.doesNotMatch(sources.chat, /data-mcp-entry="(?:lemonade|external)"/);
assert.match(sources.chat, /const openMcpPicker = useCallback\(\(\) => \{[\s\S]*?setMcpPickerOpen\(true\)/);
assert.match(sources.chat, /role="tab"[\s\S]*?>[\s\S]*?Lemonade tools[\s\S]*?<\/button>/);
assert.match(sources.chat, /role="tab"[\s\S]*?>[\s\S]*?External MCP servers[\s\S]*?<\/button>/);
const composerImagesRule = styles.match(/\.composer__images\s*\{([^}]*)\}/)?.[1] || '';
assert.match(composerImagesRule, /max-width:\s*var\(--max-content-width\)/);
assert.match(composerImagesRule, /margin:\s*0 auto/);
assert.match(composerImagesRule, /overflow-x:\s*auto/);

assert.match(sources.app, /const handleModelSelectFromModels = useCallback\(\(modelName: string\) => \{[\s\S]*?handleModelSelect\(modelName\);[\s\S]*?setComposerFocusEpoch\(epoch => epoch \+ 1\)/);
assert.match(sources.app, /<ModelManager[\s\S]*?onModelSelect=\{handleModelSelectFromModels\}/);
assert.match(sources.app, /<ChatView[\s\S]*?onModelSelect=\{handleModelSelect\}/);
assert.equal(
  (sources.app.match(/setComposerFocusEpoch\(/g) || []).length,
  1,
  'only the Models-workspace handler may bump the composer focus epoch',
);
assert.match(sources.chat, /if \(composerFocusEpoch === 0\) return;[\s\S]*?requestAnimationFrame\(\(\) => inputRef\.current\?\.focus\(\)\)/);

// Streaming must stop following when the user scrolls up, and resume near the bottom.
assert.match(sources.chat, /const threadFollowBottomRef = useRef\(true\)/);
assert.match(sources.chat, /onScroll=\{handleThreadScroll\}/);
assert.match(sources.chat, /threadFollowBottomRef\.current =\s*thread\.scrollHeight - thread\.scrollTop - thread\.clientHeight <= CHAT_SCROLL_BOTTOM_THRESHOLD_PX/);
assert.equal((sources.chat.match(/if \(!threadFollowBottomRef\.current\) return;/g) || []).length, 2,
  'check the follow state both when scheduling and when applying a scroll');
assert.match(sources.chat, /threadFollowBottomRef\.current = true;\s*scrollToBottom\(\)/);

assert.doesNotMatch(sources.navigation, /defineSection\('app-directory'/);
assert.doesNotMatch(sources.connect, /AppsView|app-directory/);
assert.match(sources.apps, /<WorkspaceCatalogLayout[\s\S]*?railLabel=(?:"App categories"|\{t\(.App categories.\)\})/);
assert.match(sources.apps, /className="apps-workspace"/);
assert.doesNotMatch(sources.apps, /embedded\?: boolean|apps__category-filters|WorkspaceMetadataChip/);
assert.match(sources.catalogLayout, /workspace-catalog-layout\$\{railCollapsed \? ' workspace--rail-collapsed' : ''\}/);
assert.match(sources.catalogLayout, /className="workspace-filter-list"/);

assert.match(sources.backendManager, /const \[showLogos, setShowLogos\] = useState\(true\)/);
assert.match(sources.backendManager, /data-backends-unsupported-toggle[\s\S]*?data-backends-logo-toggle/);
assert.match(sources.backendManager, /checked=\{showLogos\}[\s\S]*?<span>(?:Show logos|\{t\('Show logos'\)\})<\/span>/);
assert.match(sources.backendManager, /showLogos \? \([\s\S]*?data-backend-logo[\s\S]*?: \([\s\S]*?workspace-card__name backend-card__name/);

assert.match(sources.modelManager, /EXTRA_MODELS_DIR_SOURCE = 'extra_models_dir'/);
assert.match(sources.modelManager, /isExtraModelsDirModel\(model\)[\s\S]*?showExternalModelDeleteNotice\(model\)[\s\S]*?return;/);
assert.match(sources.modelManager, /managed in your external models folder\. Delete it directly from that folder\./);
assert.doesNotMatch(sources.modelManager, /openExternalModelsFolder|manager__toast-folder-action/);
assert.match(sources.api, /draft_file\?: string;/);
assert.match(sources.modelManager, /const draftFile = recipe !== 'strata' \? vdata\?\.variants\.find\(v => v\.name === variantName\)\?\.draft_file : undefined;/);
assert.match(sources.modelManager, /draft: `\$\{modelId\}:\$\{draftFile\}`/);
assert.match(sources.modelManager, /mmproj: recipe !== 'strata' \? vdata\?\.mmproj_files\?\.\[0\] : undefined,[\s\S]*?checkpoints,[\s\S]*?labels:/);

assert.match(sources.mcpPanel, /transport: 'streamable-http'/);
assert.match(sources.mcpPanel, />(?:HTTP endpoint|\{t\('HTTP endpoint'\)\})</);
assert.match(sources.mcpPanel, />(?:Local process|\{t\('Local process'\)\})</);
assert.match(sources.mcpPanel, /placeholder="http:\/\/127\.0\.0\.1:3000\/mcp"/);
assert.match(sources.mcpPanel, />(?:Bearer token from environment|\{t\('Bearer token from environment'\)\})</);
assert.match(sources.mcpPanel, /Test connection/);
assert.match(sources.mcpPanel, /api\.testMcpServer\(serverPayload\(draft\)\)/);
assert.match(sources.mcpPanel, /External MCP connections are temporarily unavailable/);
assert.match(sources.api, /export type McpTransport = 'streamable-http' \| 'stdio' \| 'builtin'/);
assert.match(sources.api, /async testMcpServer\(/);
assert.doesNotMatch(sources.api, /body: \{ server: \{ \.\.\.server, transport: 'stdio' \} \}/);
assert.doesNotMatch(sources.api, /\/internal\/mcp/);
assert.match(sources.mcpRuntime, /return \[LEMONADE_MCP_SERVER\]/);
assert.match(
  sources.chat,
  /const selectionEpoch = modelSelectionEpochRef\.current;[\s\S]{0,80}try \{\s*const video = await start\(/,
  'the video reload must compare against the epoch from before the job, not after the stop',
);
assert.match(
  sources.chat,
  /if \(recoverableVideoJobId\(err\) && job\) \{[\s\S]{0,700}videoJob: job,/,
  'a video job the chat lost track of must stay on the message so it can be resumed',
);
assert.match(sources.chat, /api\.resumeVideoGeneration\(job, control\)/);
assert.match(
  sources.chat,
  /videoJob: parseVideoJobRef\(m\.videoJob\),/,
  'a video job saved on a message must survive a reload so Resume stays available',
);
assert.match(
  sources.chat,
  /const stillHere = \(\) => activeIdRef\.current === convoId\s*&& modelSelectionEpochRef\.current === selectionEpoch\s*&& \(!job \|\| api\.baseUrl === job\.baseUrl\);/,
  'the reload after a stop must skip a newer model selection and another server',
);
assert.match(
  sources.chat,
  /if \(stillHere\(\)\) \{\s*await loadModelForChat\([\s\S]{0,160}if \(stillHere\(\)\) onModelSelect\(model\.name/,
  'a model picked while the reload runs must not be overwritten by it',
);
assert.match(
  sources.chat,
  /if \(stillHere\(\)\) \{\s*await loadModelForChat\(model\.name, [^;]*, undefined, job\?\.baseUrl\);/,
  'the reload after a stop must be bound to the server that ran the job',
);
assert.match(
  sources.api,
  /if \(expectedBaseUrl !== undefined && this\.baseUrl !== expectedBaseUrl\) \{[\s\S]{0,120}\}\s*const result = await this\._json\('\/api\/v1\/load'/,
  'a bound load must check the server right before /load is sent',
);
for (const [field, key] of [['frames', 'video_frames'], ['width', 'width'], ['height', 'height'], ['steps', 'steps']]) {
  assert.match(
    sources.chat,
    new RegExp(`\\.\\.\\.\\(sent\\('${field}'\\) \\? \\{ ${key}: videoSettings\\.${field} \\} : \\{\\}\\)`),
    `an unedited video ${field} must be left to the model's server default`,
  );
}
assert.match(
  sources.chat,
  /onRetry=\{msg\.role === 'assistant' && i > lastVideoJobIndex \?/,
  'Retry must not drop a video job that can still be resumed',
);
assert.match(
  sources.chat,
  /onEditUser=\{msg\.role === 'user' && i > lastVideoJobIndex \?/,
  'Edit & Resend must not drop a video job that can still be resumed',
);
assert.equal(
  (sources.chat.match(/if \(holdsVideoJob\(convo\.messages, (?:userIndex \+ 1|messageIndex)\)\) return;/g) || []).length,
  2,
  'Retry and Edit & Resend refuse to drop a resumable video job',
);
assert.match(sources.chat, /api\.cancelVideoJob\(job\)/, 'deleting a conversation cancels its retained video jobs');

console.log('UI regression contract checks passed.');
