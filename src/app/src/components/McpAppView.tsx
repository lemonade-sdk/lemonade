import React, { useEffect, useRef, useState, useSyncExternalStore } from 'react';
import { useI18n } from '../i18n';
import { downloadBlob } from '../download';
import { AppBridge, PROXY_READY, RESOURCE_READY, rpcNotification } from '../features/mcpApps/bridge';
import { callProviderTool, getProviders, readApp, SANDBOX_URL, subscribeProviders, verifyProviderProxy, type McpAppView as View } from '../features/mcpApps/registry';
import { approveTool } from '../features/mcpApps/approval';
import { canHostApps, challenge } from '../features/mcpApps/pairing';
import { record } from '../features/mcpApps/client';

export const McpAppView: React.FC<{ view: View }> = ({ view }) => {
  const { t } = useI18n();
  const providers = useSyncExternalStore(subscribeProviders, getProviders);
  const provider = providers.find(item => item.id === view.providerId && item.apps);
  const [open, setOpen] = useState(false);
  if (!provider || !canHostApps()) return null;
  return (
    <div style={{ marginBlock: 8 }}>
      <button type="button" className="btn btn--ghost" onClick={() => setOpen(value => !value)} aria-expanded={open}>
        {open ? t('Close MCP App') : t('Open MCP App')}
      </button>
      {open && <AppFrame key={view.id} view={view} providerName={provider.name} providerUrl={provider.url} />}
    </div>
  );
};

const AppFrame: React.FC<{ view: View; providerName: string; providerUrl: string }> = ({ view, providerName, providerUrl }) => {
  const { t } = useI18n();
  const frame = useRef<HTMLIFrameElement>(null);
  const [height, setHeight] = useState(280);
  const [error, setError] = useState('');
  const [ready, setReady] = useState(false);
  // Translation changes must not restart an interactive app or re-send input.
  const translate = useRef(t);
  translate.current = t;

  useEffect(() => {
    const iframe = frame.current;
    if (!iframe) return;
    const controller = new AbortController();
    const sandbox = new URL(SANDBOX_URL);
    const hostOrigin = window.location.origin;
    if (hostOrigin === 'null' || hostOrigin === sandbox.origin) {
      setError(translate.current('MCP Apps require a separate, non-opaque host origin.'));
      return;
    }
    const nonce = challenge();
    sandbox.searchParams.set('host', hostOrigin);
    sandbox.searchParams.set('nonce', nonce);
    let proxyReady = false;
    let verifying = false;
    let timer: ReturnType<typeof setTimeout> | undefined;
    let html: string | undefined;
    let failed = false;
    const cleanup = () => {
      controller.abort();
      if (timer !== undefined) clearTimeout(timer);
      bridge.close();
      window.removeEventListener('message', receive);
    };
    const fail = (message: string) => {
      if (controller.signal.aborted) return;
      failed = true;
      cleanup();
      iframe.removeAttribute('src');
      setError(message);
    };
    const send = (message: Record<string, unknown>) => {
      if (!controller.signal.aborted) iframe.contentWindow?.postMessage(message, sandbox.origin);
    };
    const bridge = new AppBridge(view, {
      send, setHeight,
      theme: () => document.documentElement.dataset.theme === 'light' ? 'light' : 'dark',
      platform: () => 'web',
      initialized: () => { if (timer !== undefined) clearTimeout(timer); setReady(true); },
      confirmTool: (name, args, signal) => approveTool(translate.current('Allow MCP App tool call?'), translate.current('Allow'), translate.current('Cancel'), `${providerName} (${providerUrl})`, name, args, signal),
      callTool: (name, args, signal) => callProviderTool(view.providerId, name, args, 'app', signal),
      confirmDownload: filename => window.confirm(`${translate.current('Download PDF from MCP App?')}\n${providerName}\n${filename}`),
      download: downloadBlob,
    });
    function receive(event: MessageEvent): void {
      if (controller.signal.aborted || event.source !== iframe!.contentWindow || event.origin !== sandbox.origin) return;
      const message = record(event.data);
      if (!message || message.jsonrpc !== '2.0') return;
      try { if (JSON.stringify(message).length > 24 * 1024 * 1024) return; } catch { return; }
      if (message.method === PROXY_READY && !proxyReady && !verifying && html !== undefined) {
        verifying = true;
        void verifyProviderProxy(view.providerId, hostOrigin, nonce, record(message.params)?.proof).then(valid => {
          if (controller.signal.aborted) return;
          if (!valid) { fail(translate.current('MCP Apps sandbox authentication failed.')); return; }
          proxyReady = true;
          send(rpcNotification(RESOURCE_READY, { html, sandbox: 'allow-scripts', csp: {}, permissions: {} }));
          html = undefined;
        }).catch(() => fail(translate.current('MCP Apps sandbox authentication failed.')));
      } else if (proxyReady && typeof message.method === 'string' && !message.method.startsWith('ui/notifications/sandbox-')) {
        void bridge.receive(message);
      }
    }
    // A replacement outer document must never inherit an initialized bridge.
    let proxyLoads = 0;
    const onLoad = () => { if (iframe.getAttribute('src') && ++proxyLoads > 1) fail(translate.current('MCP Apps sandbox navigation blocked.')); };
    iframe.addEventListener('load', onLoad);
    window.addEventListener('message', receive);
    void readApp(view, controller.signal).then(resource => {
      if (controller.signal.aborted) return;
      html = resource;
      timer = setTimeout(() => fail(translate.current('MCP Apps sandbox did not initialize. Start the trusted local sandbox proxy and check its allowed GUI origin.')), 12000);
      iframe.src = sandbox.href;
    }).catch(err => {
      if (!controller.signal.aborted) fail(String(err instanceof Error ? err.message : err));
    });
    return () => { if (!failed) cleanup(); iframe.removeEventListener('load', onLoad); iframe.removeAttribute('src'); };
  }, [view, providerName, providerUrl]);

  return (
    <div style={{ border: '1px solid var(--border-subtle)', borderRadius: 'var(--radius-md)', overflow: 'hidden' }}>
      {error ? <p role="alert" className="connect__error">{error}</p> : !ready ? <p role="status">{t('Loading MCP App...')}</p> : null}
      <iframe ref={frame} title={`${providerName}: ${view.tool.title || view.tool.name}`} sandbox="allow-scripts allow-same-origin"
        allow="camera 'none'; microphone 'none'; geolocation 'none'; clipboard-read 'none'; clipboard-write 'none'; display-capture 'none'"
        referrerPolicy="no-referrer" style={{ display: error ? 'none' : 'block', width: '100%', height, border: 0 }} />
    </div>
  );
};
