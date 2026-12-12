import { test, expect } from '@playwright/test';
import { spawn } from 'node:child_process';
import { createHmac, randomBytes } from 'node:crypto';
import { createServer } from 'node:http';
import path from 'node:path';
import { readFileSync } from 'node:fs';
import ts from 'typescript';

// Exercise the real sandbox response headers and both browsing contexts. Do
// not mock these requests: the browser's CSP and sandbox must do the blocking.
test('MCP Apps sandbox isolates the host and blocks ordinary network loads', async ({ page }) => {
  const received: string[] = [];
  const host = createServer((request, response) => {
    received.push(request.url || '/');
    response.writeHead(200, { 'Content-Type': 'text/html' });
    response.end('<!doctype html><html><body>Trusted GUI</body></html>');
  });
  await new Promise<void>((resolve, reject) => {
    host.once('error', reject);
    host.listen(0, '127.0.0.1', resolve);
  });
  const address = host.address();
  if (!address || typeof address === 'string') throw new Error('No test host address');
  const origin = `http://127.0.0.1:${address.port}`;
  const proxy = spawn(process.platform === 'win32' ? 'python' : 'python3', [path.resolve(__dirname, '../../../tools/mcp-apps-sandbox.py'), '--host-origin', origin, '--port', '0'], { stdio: ['ignore', 'pipe', 'pipe'] });
  try {
    const { sandbox, key } = await new Promise<{ sandbox: string; key: string }>((resolve, reject) => {
      let output = '';
      const timeout = setTimeout(() => reject(new Error('Sandbox failed to start')), 10000);
      proxy.once('error', err => { clearTimeout(timeout); reject(err); });
      proxy.once('exit', code => { clearTimeout(timeout); reject(new Error(`Sandbox exited: ${code}`)); });
      proxy.stdout.on('data', data => {
        output += String(data);
        const address = /MCP Apps sandbox on (http:\/\/127\.0\.0\.1:\d+);/.exec(output);
        const key = /Sandbox pairing key \(keep private\): ([a-f0-9]{64})/.exec(output);
        if (address && key) { clearTimeout(timeout); resolve({ sandbox: address[1], key: key[1] }); }
      });
    });
    const nonce = randomBytes(32).toString('hex');
    const proof = createHmac('sha256', Buffer.from(key, 'hex')).update(`${origin}\n${nonce}`).digest('hex');
    const url = `${sandbox}/sandbox.html?host=${encodeURIComponent(origin)}&nonce=${nonce}`;
    const forbiddenNavigations: string[] = [];
    page.on('framenavigated', frame => {
      if (frame.url().startsWith(`${origin}/app-`)) forbiddenNavigations.push(frame.url());
    });
    // The response header must use a startup-validated origin, never an
    // attacker-controlled query parameter (including encoded line breaks).
    const injected = `${sandbox}/sandbox.html?host=${encodeURIComponent(origin + '\r\nX-Injected: yes')}&nonce=${nonce}`;
    const refused = await page.request.get(injected);
    expect(refused.status()).toBe(403);
    expect(refused.headers()['x-injected']).toBeUndefined();
    const allowed = await page.request.get(url);
    expect(allowed.status()).toBe(200);
    expect(allowed.headers()['content-security-policy']).toContain(`frame-ancestors ${origin}`);
    await page.goto(origin);
    await page.evaluate(({ url, sandbox, proof, origin }) => {
      const host = document.createElement('div'); host.id = 'report'; document.body.append(host);
      const frame = document.createElement('iframe');
      frame.sandbox.add('allow-scripts', 'allow-same-origin');
      window.addEventListener('message', event => {
        if (event.source !== frame.contentWindow || event.origin !== sandbox) return;
        if (event.data?.method === 'ui/notifications/sandbox-proxy-ready' && event.data.params?.proof === proof) {
          const html = `<!doctype html><html><body><script>
            const report = {};
            try { report.parent = parent.document.body.textContent; } catch { report.parent = 'blocked'; }
            try { report.top = top.document.body.textContent; } catch { report.top = 'blocked'; }
            parent.postMessage({jsonrpc:'2.0',method:'test/report',params:report},'*');
            parent.postMessage({jsonrpc:'2.0',method:'ui/notifications/sandbox-proxy-ready',params:{proof:'spoof'}},'*');
            fetch(${JSON.stringify(origin + '/app-fetch')}).catch(()=>{});
            new Image().src=${JSON.stringify(origin + '/app-image')};
            const nested=document.createElement('iframe');nested.src=${JSON.stringify(origin + '/app-frame')};document.body.appendChild(nested);
            setTimeout(()=>{
              try { location.href=${JSON.stringify(origin + '/app-navigation')}; }
              finally { parent.postMessage({jsonrpc:'2.0',method:'test/navigation-attempted'},'*'); }
            },0);
          <\/script>`;
          frame.contentWindow?.postMessage({ jsonrpc: '2.0', method: 'ui/notifications/sandbox-resource-ready', params: { html } }, sandbox);
        } else if (event.data?.method === 'test/report') {
          host.textContent = JSON.stringify(event.data.params);
        } else if (event.data?.method === 'test/navigation-attempted') {
          host.dataset.navigationAttempted = 'true';
        } else if (event.data?.params?.proof === 'spoof') {
          host.textContent = 'spoofed';
        }
      });
      frame.src = url;
      document.body.append(frame);
    }, { url, sandbox, proof, origin });
    await expect(page.locator('#report')).toHaveText(JSON.stringify({ parent: 'blocked', top: 'blocked' }));
    await expect(page.locator('#report')).toHaveAttribute('data-navigation-attempted', 'true');
    expect(received.filter(request => request.startsWith('/app-'))).toEqual([]);
    expect(forbiddenNavigations).toEqual([]);
    await expect(page.locator('#report')).not.toHaveText('spoofed');
    expect(page.url()).toBe(`${origin}/`);
  } finally {
    proxy.kill();
    host.closeAllConnections();
    await new Promise<void>(resolve => host.close(() => resolve()));
  }
});

// Exercise the real native dialog, including cancellation and serialized requests.
test('MCP tool approval allows only explicit consent', async ({ page }) => {
  const compile = (name: string) => ts.transpileModule(
    readFileSync(path.resolve(__dirname, '../src/features/mcpApps', `${name}.ts`), 'utf8'),
    { compilerOptions: { target: ts.ScriptTarget.ES2020, module: ts.ModuleKind.CommonJS } },
  ).outputText;
  await page.setContent('<!doctype html><html><body></body></html>');
  await page.evaluate(({ client, approval }) => {
    const clientExports = {};
    new Function('exports', client)(clientExports);
    const approvalExports = {} as { approveTool: typeof import('../src/features/mcpApps/approval').approveTool };
    new Function('exports', 'require', approval)(approvalExports, (name: string) => {
      if (name !== './client') throw new Error(`Unexpected dependency: ${name}`);
      return clientExports;
    });
    const controller = new AbortController();
    window.addEventListener('test-abort-approval', () => controller.abort(), { once: true });
    const outcomes: boolean[] = [];
    for (const [index, name] of ['Allow me', 'Cancel me', 'Escape me', 'Abort me'].entries()) {
      void approvalExports.approveTool('Confirm tool', 'Allow', 'Cancel', 'Test provider', name, { index },
        index === 3 ? controller.signal : undefined).then(allowed => {
        outcomes[index] = allowed;
        document.body.dataset.approvals = JSON.stringify(outcomes);
      });
    }
  }, { client: compile('client'), approval: compile('approval') });
  const dialog = page.getByRole('dialog', { name: 'Confirm tool' });
  await expect(dialog).toHaveCount(1);
  await expect(dialog).toContainText('Allow me');
  await dialog.getByRole('button', { name: 'Allow', exact: true }).click();
  await expect(dialog).toHaveCount(1);
  await expect(dialog).toContainText('Cancel me');
  await dialog.getByRole('button', { name: 'Cancel', exact: true }).click();
  await expect(dialog).toContainText('Escape me');
  await page.keyboard.press('Escape');
  await expect(dialog).toContainText('Abort me');
  await page.evaluate(() => window.dispatchEvent(new Event('test-abort-approval')));
  await expect(dialog).toHaveCount(0);
  await expect(page.locator('body')).toHaveAttribute('data-approvals', '[true,false,false,false]');
});
