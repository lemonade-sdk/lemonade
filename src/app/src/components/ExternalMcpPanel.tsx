import React, { useState, useSyncExternalStore } from 'react';
import { useI18n } from '../i18n';
import { connectProvider, disconnectProvider, getProviders, subscribeProviders, SANDBOX_URL } from '../features/mcpApps/registry';
import { canHostApps } from '../features/mcpApps/pairing';
import { uiUri, visibleTo } from '../features/mcpApps/client';

export default function ExternalMcpPanel() {
  const { t } = useI18n();
  const providers = useSyncExternalStore(subscribeProviders, getProviders);
  const [name, setName] = useState('');
  const [url, setUrl] = useState('');
  const [token, setToken] = useState('');
  const [apps, setApps] = useState(false);
  const [pairingKey, setPairingKey] = useState('');
  const appsAvailable = canHostApps();
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const connect = async (event: React.FormEvent) => {
    event.preventDefault();
    if (busy) return;
    setBusy(true);
    setError('');
    try {
      await connectProvider(name, url, token, apps && appsAvailable, pairingKey);
      setName(''); setUrl(''); setApps(false);
    } catch (err) {
      const message = err instanceof Error ? err.message : '';
      switch (message) {
        case 'Enter the 64-character sandbox pairing key.':
          setError(t('Enter the 64-character sandbox pairing key.')); break;
        case 'Enter a provider name of 1–100 characters.':
          setError(t('Enter a provider name of 1–100 characters.')); break;
        case 'Too many external MCP connections.':
          setError(t('Too many external MCP connections.')); break;
        case 'MCP endpoint is too long.':
          setError(t('MCP endpoint is too long.')); break;
        case 'Use an endpoint without embedded credentials, query or fragment.':
          setError(t('Use an endpoint without embedded credentials, query or fragment.')); break;
        case 'MCP requires HTTPS, or HTTP on localhost.':
          setError(t('MCP requires HTTPS, or HTTP on localhost.')); break;
        case 'Invalid MCP bearer token.':
          setError(t('Invalid MCP bearer token.')); break;
        case 'Connection cancelled.':
          setError(t('Connection cancelled.')); break;
        default:
          setError(err instanceof TypeError
            ? t('Could not reach the MCP endpoint. Check the URL, network and CORS settings.')
            : message ? t('MCP connection failed: {error}', { error: message.slice(0, 200) }) : t('MCP connection failed.'));
      }
    }
    finally { setToken(''); setPairingKey(''); setBusy(false); }
  };
  return (
    <section className="mcp-panel__card" aria-labelledby="external-mcp-title">
      <div className="mcp-panel__card-header"><div><h3 id="external-mcp-title">{t('External MCP servers')}</h3>
        <p>{t('Connect directly from this GUI, independently of the Lemonade inference server. Connections and credentials last only for this session.')}</p></div></div>
      <p className="connect__hint">{t('Only connect providers you trust. Selecting a tool allows its description to be sent to the model. Tool calls require approval; model-visible results are sent to the inference server.')}</p>
      <form className="mcp-server-form" onSubmit={event => void connect(event)}>
        <label><span>{t('Name')}</span><input value={name} onChange={event => setName(event.target.value)} maxLength={100} required disabled={busy} /></label>
        <label><span>{t('HTTP endpoint')}</span><input type="url" value={url} onChange={event => setUrl(event.target.value)} placeholder="http://127.0.0.1:3000/mcp" required disabled={busy} /></label>
        <label className="mcp-server-form__wide"><span>{t('Bearer token (session only, optional)')}</span><input type="password" autoComplete="off" value={token} onChange={event => setToken(event.target.value)} disabled={busy} /></label>
        <label className="mcp-server-form__wide"><span><input type="checkbox" checked={apps && appsAvailable} onChange={event => setApps(event.target.checked)} disabled={busy || !appsAvailable} /> {t('Enable MCP Apps for this provider (experimental)')}</span></label>
        {!appsAvailable && <p className="mcp-server-form__wide connect__hint">{t('MCP Apps are available only in secure browser contexts. Desktop App support is pending native isolation tests.')}</p>}
        {apps && appsAvailable && <>
          <p className="mcp-server-form__wide connect__hint">{t('MCP Apps require a trusted local sandbox proxy at {url}. Use its startup pairing key. The browser sandbox restricts ordinary network requests and native permissions.', { url: SANDBOX_URL })}</p>
          <label className="mcp-server-form__wide"><span>{t('Sandbox pairing key (session only)')}</span><input type="password" autoComplete="off" value={pairingKey} onChange={event => setPairingKey(event.target.value)} required disabled={busy} maxLength={64} /></label>
        </>}
        <div className="mcp-server-form__wide"><button className="btn btn--primary" type="submit" disabled={busy}>{busy ? t('Connecting…') : t('Connect')}</button></div>
      </form>
      {error && <div role="alert" className="connect__error">{error}</div>}
      {providers.length === 0 ? <p className="connect__empty">{t('No external MCP servers are connected.')}</p> : providers.map(provider => (
        <article className="mcp-server-card" key={provider.id}>
          <div className="mcp-server-card__heading"><strong>{provider.name}</strong><span>{provider.url}</span></div>
          <p>{provider.apps ? t('MCP Apps enabled') : t('MCP Apps disabled')}</p>
          <details className="mcp-panel__tool-disclosure"><summary>{t('Tools ({count})', { count: provider.tools.length })}</summary>
            <ul className="mcp-panel__tool-list">{provider.tools.map(tool => <li key={tool.name} className="mcp-panel__tool-row"><code>{tool.name}</code>{uiUri(tool) && <span> · MCP App</span>}{!visibleTo(tool, 'model') && <span> · {t('App only')}</span>}{tool.description && <p>{tool.description}</p>}</li>)}</ul>
          </details>
          <button type="button" className="btn btn--ghost" onClick={() => disconnectProvider(provider.id)}>{t('Disconnect')}</button>
        </article>
      ))}
    </section>
  );
}
