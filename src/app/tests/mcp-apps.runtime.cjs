const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const ts = require('typescript');

const source = path.resolve(__dirname, '../src/features/mcpApps');
const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'lemonade-mcp-apps-'));
for (const name of ['client', 'pairing', 'registry', 'bridge']) {
  const js = ts.transpileModule(fs.readFileSync(path.join(source, `${name}.ts`), 'utf8'), {
    compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS },
    reportDiagnostics: true,
  });
  assert.equal(js.diagnostics?.length ?? 0, 0);
  fs.writeFileSync(path.join(temp, `${name}.js`), js.outputText);
}
const { endpoint, McpConnection, readRpc, UI_MIME, UI_PROTOCOL, visibleTo } = require(path.join(temp, 'client.js'));
const registry = require(path.join(temp, 'registry.js'));
const { verifyProxy, challenge } = require(path.join(temp, 'pairing.js'));
const { createHmac } = require('node:crypto');
const { AppBridge, downloadResource } = require(path.join(temp, 'bridge.js'));
const rpc = (id, result, headers = {}) => new Response(JSON.stringify({ jsonrpc: '2.0', id, result }), { headers: { 'Content-Type': 'application/json', ...headers } });
const tool = { name: 'chart', inputSchema: { type: 'object' }, _meta: { ui: { resourceUri: 'ui://test/chart' } } };
const privateTool = { name: 'refresh', inputSchema: { type: 'object' }, _meta: { ui: { visibility: ['app'] } } };
const original = global.fetch;

async function main() {
  assert.equal(endpoint('http://127.0.0.1:8000/mcp'), 'http://127.0.0.1:8000/mcp');
  for (const bad of ['file:///tmp/file', 'http://192.168.1.1/mcp', 'https://u:p@example.org/mcp', 'https://example.org/mcp?token=secret', 'https://example.org/mcp#fragment']) assert.throws(() => endpoint(bad));
  assert.equal(visibleTo(privateTool, 'model'), false);
  assert.equal(visibleTo(privateTool, 'app'), true);
  // SSE returns immediately on the matched event even while the stream stays open.
  const sse = new Response(new ReadableStream({ start(c) {
    c.enqueue(new TextEncoder().encode('data: {"jsonrpc":"2.0","method":"notifications/progress"}\r\n\r\n'));
    c.enqueue(new TextEncoder().encode('data: {"jsonrpc":"2.0","id":7,"result":{"ok":true}}\r\n\r\n'));
  } }), { headers: { 'content-type': 'text/event-stream' } });
  assert.deepEqual(await readRpc(sse, 7), { ok: true });
  // Valid SSE line endings include CR alone and mixed endings. Split at every
  // byte to cover CRLF across chunks; a single CRLF must not end an event.
  for (const [line, blank] of [['\r', '\r'], ['\n', '\n'], ['\r\n', '\r\n'], ['\r\n', '\r'], ['\n', '\r\n']]) {
    const event = `data: {"jsonrpc":"2.0",${line}data: "id":7,"result":{"ok":true}}${line}${blank}`;
    const stream = new ReadableStream({ start(c) {
      for (const byte of new TextEncoder().encode(event)) c.enqueue(Uint8Array.of(byte));
      c.close();
    } });
    assert.deepEqual(await readRpc(new Response(stream, { headers: { 'content-type': 'text/event-stream' } }), 7), { ok: true });
  }

  const pairingKey = 'a'.repeat(64);
  const nonce = challenge();
  const origin = 'https://gui.example.org';
  const proof = createHmac('sha256', Buffer.from(pairingKey, 'hex')).update(`${origin}\n${nonce}`).digest('hex');
  assert.equal(await verifyProxy(pairingKey, origin, nonce, proof), true);
  assert.equal(await verifyProxy(pairingKey, origin, challenge(), proof), false);
  assert.equal(await verifyProxy(pairingKey, 'https://evil.example.org', nonce, proof), false);
  assert.equal(await verifyProxy(pairingKey, origin, nonce, '0'.repeat(64)), false);
  assert.throws(() => endpoint('http://127.0.0.1:3000/mcp?token=secret'));
  await assert.rejects(readRpc(new Response('{}', { headers: { 'content-type': 'text/html' } }), 1), /content type/);
  await assert.rejects(registry.connectProvider('Test', 'http://127.0.0.1:8000/mcp', '', true), /pairing key/);
  const requests = [];
  global.fetch = async (url, init) => {
    assert.equal(url, 'http://127.0.0.1:8000/mcp');
    assert.equal(init.redirect, 'error'); assert.equal(init.credentials, 'omit');
    assert.equal(init.headers.Authorization, 'Bearer own-token');
    if (init.method === 'DELETE') return new Response(null, { status: 204 });
    const request = JSON.parse(init.body); requests.push(request.method);
    if (request.method === 'server/discover') return new Response(JSON.stringify({ jsonrpc: '2.0', id: request.id, error: { code: -32601, message: 'Unknown method' } }), { headers: { 'Content-Type': 'application/json' } });
    if (request.method === 'initialize') {
      assert.deepEqual(request.params.capabilities.extensions['io.modelcontextprotocol/ui'].mimeTypes, [UI_MIME]);
      return rpc(request.id, { protocolVersion: '2025-11-25' }, { 'Mcp-Session-Id': 'own-session' });
    }
    assert.equal(init.headers['Mcp-Session-Id'], 'own-session');
    if (request.method === 'notifications/initialized') return new Response(null, { status: 202 });
    if (request.method === 'tools/list') return rpc(request.id, request.params.cursor ? { tools: [privateTool] } : { tools: [tool], nextCursor: 'page2' });
    if (request.method === 'tools/call') return rpc(request.id, { content: [{ type: 'text', text: 'summary' }], _meta: { secret: 'local-only' } });
    if (request.method === 'resources/read') return rpc(request.id, { contents: [{ uri: 'ui://test/chart', mimeType: UI_MIME, text: '<html>chart</html>' }] });
    throw Error(`Unexpected ${request.method}`);
  };
  const provider = await registry.connectProvider('Test', 'http://127.0.0.1:8000/mcp', 'own-token', true, pairingKey);
  assert.equal(provider.tools.length, 2);
  assert.equal(await registry.verifyProviderProxy(provider.id, origin, nonce, proof), true);
  assert.equal(Object.hasOwn(provider, 'pairingKey'), false);
  assert.equal(registry.isExternalRuntimeName(registry.runtimeName(provider, provider.tools[0])), true);
  assert.ok(requests.includes('notifications/initialized'));
  assert.notEqual(registry.runtimeName(provider, provider.tools[0]), registry.runtimeName(provider, provider.tools[1]));
  await assert.rejects(registry.callProviderTool(provider.id, 'refresh', {}, 'model'), /not authorized/);
  const result = await registry.callProviderTool(provider.id, 'chart', { n: 1 }, 'model');
  assert.equal(registry.modelResult(result), 'summary');
  assert.equal(registry.modelResult({ _meta: { secret: 'secret' } }), 'MCP tool completed.');
  const view = registry.createAppView(provider, provider.tools[0], { n: 1 }, result);
  assert.ok(view);
  assert.equal(await registry.readApp(view), '<html>chart</html>');
  assert.equal(registry.decodeHtmlResource({ contents: [{ uri: 'ui://x', mimeType: UI_MIME, blob: Buffer.from('π').toString('base64') }] }, 'ui://x'), 'π');
  assert.throws(() => registry.decodeHtmlResource({ contents: [{ uri: 'ui://x', mimeType: 'text/html', text: 'html' }] }, 'ui://x'));
  const sent = []; let calls = 0, downloads = 0, allow = false, height = 0;
  const bridge = new AppBridge(view, {
    send: message => sent.push(message), setHeight: n => { height = n; }, theme: () => 'dark', platform: () => 'web', initialized() {},
    confirmTool: () => allow, callTool: async () => { calls++; return { content: [] }; }, confirmDownload: () => allow, download: () => { downloads++; },
  });
  const req = (method, params = {}, id = 1) => ({ jsonrpc: '2.0', method, params, id });
  await bridge.receive(req('tools/call', { name: 'refresh' })); assert.equal(calls, 0);
  await bridge.receive(req('ui/initialize', { protocolVersion: UI_PROTOCOL }));
  assert.equal(sent.at(-1).result.protocolVersion, UI_PROTOCOL);
  assert.ok(!sent.some(m => m.method === 'ui/notifications/tool-result'));
  await bridge.receive({ jsonrpc: '2.0', method: 'ui/notifications/initialized' });
  assert.equal(sent.at(-1).params._meta.secret, 'local-only');
  await bridge.receive(req('tools/call', { name: 'refresh' })); assert.equal(calls, 0);
  allow = true;
  await bridge.receive(req('tools/call', { name: 'refresh' })); assert.equal(calls, 1);
  await bridge.receive(req('ui/update-model-context', { content: [] })); assert.equal(sent.at(-1).error.code, -32601);
  await bridge.receive(req('resources/read', { uri: 'file:///etc/passwd' })); assert.equal(sent.at(-1).error.code, -32601);
  await bridge.receive({ jsonrpc: '2.0', method: 'ui/notifications/size-changed', params: { height: 1000000 } }); assert.equal(height, 900);
  const pdf = { contents: [{ type: 'resource', resource: { uri: 'file:///../../test.pdf', mimeType: 'application/pdf', blob: Buffer.from('%PDF-1.7\n').toString('base64') } }] };
  assert.equal(downloadResource(pdf).filename, 'test.pdf');
  await bridge.receive(req('ui/download-file', pdf)); assert.equal(downloads, 1);
  assert.throws(() => downloadResource({ contents: [{ type: 'resource_link', uri: 'file:///etc/passwd' }] }));
  bridge.close(); await bridge.receive(req('tools/call', { name: 'refresh' })); assert.equal(calls, 1);
  const lifetime = registry.providerSignal(provider.id);
  registry.disconnectProvider(provider.id);
  assert.equal(lifetime.aborted, true);
  await assert.rejects(registry.readApp(view), /disconnected/);

  global.fetch = async (url, init) => {
    const request = JSON.parse(init.body);
    assert.equal(init.headers['MCP-Protocol-Version'], '2026-07-28');
    assert.equal(init.headers['Mcp-Method'], request.method);
    assert.equal(request.params._meta['io.modelcontextprotocol/protocolVersion'], '2026-07-28');
    assert.equal(request._meta, undefined);
    if (request.method === 'server/discover') return rpc(request.id, { resultType: 'complete', supportedVersions: ['2026-07-28'], capabilities: {} });
    if (request.method === 'tools/list') return rpc(request.id, { resultType: 'complete', tools: [tool] });
    if (request.method === 'resources/read') assert.equal(init.headers['Mcp-Name'], request.params.uri);
    return rpc(request.id, { resultType: 'complete', contents: [] });
  };
  const modern = new McpConnection('https://mcp.example.org/mcp', '', true);
  await modern.initialize(); assert.equal((await modern.tools()).length, 1);
  await modern.read('ui://test/chart');
  let attempts = 0;
  global.fetch = async (url, init) => {
    attempts++;
    const request = JSON.parse(init.body);
    return rpc(request.id, { resultType: 'input_required', inputRequests: {}, requestState: 'state' });
  };
  await assert.rejects(modern.call('chart', {}), /incomplete/);
  assert.equal(attempts, 1, 'never retry a tool call');
  modern.close();
  global.fetch = async () => { attempts++; return new Response(null, { status: 401 }); };
  const denied = new McpConnection('https://mcp.example.org/mcp', '', false);
  await assert.rejects(denied.initialize(), /HTTP 401/);
  assert.equal(attempts, 2, 'authentication errors do not trigger a fallback handshake');
  denied.close();
  console.log('MCP Apps runtime checks passed (legacy/modern, SSE, visibility, metadata, resource decoding, lifecycle, approvals, PDF).');
}
main().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => { registry.clearProviders(); global.fetch = original; fs.rmSync(temp, { recursive: true, force: true }); });
