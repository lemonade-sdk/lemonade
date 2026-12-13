import React, { useCallback, useEffect, useRef, useState } from 'react';
import api, { ConnectionStatus, friendlyErrorMessage } from '../api';
import { translate, useI18n } from '../i18n';
import ExternalMcpPanel from './ExternalMcpPanel';

const MCP_PROTOCOL_VERSION = '2025-11-25';
const CLIENT_VERSION = '0.1.0';

type GatewayStatus = 'idle' | 'checking' | 'connected' | 'unavailable';
interface GatewayTool {
  name: string;
  description?: string;
  inputSchema?: Record<string, unknown>;
}

export interface McpPanelProps {
  connectionStatus: ConnectionStatus;
  isActive: boolean;
}

function toolInputMetadata(inputSchema: Record<string, unknown> | undefined, locale: Parameters<typeof translate>[1]): string {
  if (!inputSchema) return translate('Input schema unavailable', locale);
  const properties = inputSchema.properties;
  if (!properties || typeof properties !== 'object' || Array.isArray(properties)) {
    return translate('No input parameters', locale);
  }

  const inputCount = Object.keys(properties).length;
  if (inputCount === 0) return translate('No input parameters', locale);

  const required = Array.isArray(inputSchema.required)
    ? inputSchema.required.filter(value => typeof value === 'string').length
    : 0;
  return translate(inputCount === 1 ? '1 input' : '{count} input parameters', locale, { count: inputCount })
    + (required ? ` · ${translate('{count} required', locale, { count: required })}` : '');
}

function mcpHeaders(sessionId?: string, protocolVersion?: string): Record<string, string> {
  const headers: Record<string, string> = {
    Accept: 'application/json, text/event-stream',
    'Content-Type': 'application/json',
  };
  const credential = api.apiKey || api.adminApiKey;
  if (credential) headers.Authorization = `Bearer ${credential}`;
  if (protocolVersion) headers['MCP-Protocol-Version'] = protocolVersion;
  if (sessionId) headers['Mcp-Session-Id'] = sessionId;
  return headers;
}

function requestSignal(parent: AbortSignal, timeoutMs: number): AbortSignal {
  const timeout = AbortSignal.timeout(timeoutMs);
  const any = (AbortSignal as unknown as { any?: (signals: AbortSignal[]) => AbortSignal }).any;
  return any ? any([parent, timeout]) : parent;
}

const McpPanel: React.FC<McpPanelProps> = ({ connectionStatus, isActive }) => {
  const { locale, t } = useI18n();
  const [gatewayStatus, setGatewayStatus] = useState<GatewayStatus>('idle');
  const [gatewayTools, setGatewayTools] = useState<GatewayTool[]>([]);
  const [gatewayError, setGatewayError] = useState('');
  const [copyNotice, setCopyNotice] = useState('');
  const abortRef = useRef<AbortController | null>(null);
  const copyTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);
  const mcpUrl = `${api.baseUrl}/mcp`;

  const loadGatewayTools = useCallback(async () => {
    abortRef.current?.abort();
    const controller = new AbortController();
    abortRef.current = controller;
    const { signal } = controller;
    setGatewayStatus('checking');
    setGatewayError('');
    try {
      const init = await fetch(mcpUrl, {
        method: 'POST',
        headers: mcpHeaders(),
        body: JSON.stringify({
          jsonrpc: '2.0', id: 1, method: 'initialize',
          params: {
            protocolVersion: MCP_PROTOCOL_VERSION,
            capabilities: { tools: {} },
            clientInfo: { name: 'lemonade-app', version: CLIENT_VERSION },
          },
        }),
        signal: requestSignal(signal, 8000),
      });
      if (!init.ok) throw new Error(`initialize HTTP ${init.status}`);
      const initBody = await init.json() as { result?: { protocolVersion?: string }; error?: { message?: string } };
      if (initBody.error || !initBody.result?.protocolVersion) {
        throw new Error(initBody.error?.message || 'Invalid initialize response');
      }
      const negotiatedProtocolVersion = initBody.result.protocolVersion;
      const sessionId = init.headers.get('Mcp-Session-Id') || undefined;
      await fetch(mcpUrl, {
        method: 'POST',
        headers: mcpHeaders(sessionId, negotiatedProtocolVersion),
        body: JSON.stringify({ jsonrpc: '2.0', method: 'notifications/initialized' }),
        signal,
      }).catch(() => undefined);
      const list = await fetch(mcpUrl, {
        method: 'POST',
        headers: mcpHeaders(sessionId, negotiatedProtocolVersion),
        body: JSON.stringify({ jsonrpc: '2.0', id: 2, method: 'tools/list' }),
        signal: requestSignal(signal, 8000),
      });
      if (!list.ok) throw new Error(`tools/list HTTP ${list.status}`);
      const listBody = await list.json() as { result?: { tools?: GatewayTool[] }; error?: { message?: string } };
      if (listBody.error) throw new Error(listBody.error.message || 'tools/list failed');
      if (!signal.aborted) {
        setGatewayTools(Array.isArray(listBody.result?.tools) ? listBody.result!.tools! : []);
        setGatewayStatus('connected');
      }
    } catch (error) {
      if ((error as { name?: string }).name !== 'AbortError') {
        setGatewayError(friendlyErrorMessage(error));
        setGatewayStatus('unavailable');
      }
    }
  }, [mcpUrl]);

  useEffect(() => {
    if (!isActive || connectionStatus !== 'connected') {
      abortRef.current?.abort();
      setGatewayStatus('idle');
      setGatewayTools([]);
      return;
    }
    void loadGatewayTools();
    return () => abortRef.current?.abort();
  }, [connectionStatus, isActive, loadGatewayTools]);

  const gatewayLabel = gatewayStatus === 'connected' ? t('Connected')
    : gatewayStatus === 'checking' ? t('Checking…')
      : gatewayStatus === 'unavailable' ? t('Unavailable') : t('Not checked');
  const copyEndpoint = async () => {
    try {
      await navigator.clipboard.writeText(mcpUrl);
      setCopyNotice('Copied');
    } catch {
      setCopyNotice(t('Select and copy the URL manually'));
    }
    if (copyTimerRef.current) clearTimeout(copyTimerRef.current);
    copyTimerRef.current = setTimeout(() => setCopyNotice(''), 2500);
  };

  return (
    <section className="connect__section connect__section--mcp" aria-label={t('MCP Gateway')} data-mcp-panel>
      <p className="connect__hint">
        {t('Lemonade exposes its tools through MCP. External MCP connections belong to this GUI.')}
      </p>

      <div className="mcp-panel">
        <section className="mcp-panel__card" aria-labelledby="lemonade-mcp-title">
          <div className="mcp-panel__card-header">
            <div><h3 id="lemonade-mcp-title">{t('Lemon-Tools MCP server')}</h3><p>{t('Use Lemonade from Claude, VS Code, Cursor, MCP Inspector, or another MCP client.')}</p></div>
            <div className={`mcp-panel__status mcp-panel__status--${gatewayStatus}`} role="status" aria-live="polite" aria-atomic="true" data-mcp-status><span className="mcp-panel__status-dot" />{gatewayLabel}</div>
          </div>
          <div className="mcp-panel__url-copy-row">
            <input id="mcp-endpoint-display" className="mcp-panel__url-input" value={mcpUrl} readOnly aria-label={t('Lemon-Tools MCP endpoint URL')} />
            <button type="button" className="btn btn--ghost mcp-panel__copy-btn" aria-label={t('Copy MCP endpoint URL to clipboard')} onClick={() => void copyEndpoint()}>{t('Copy')}</button>
            <button type="button" className="btn btn--ghost" aria-label={t('Refresh MCP tools list')} onClick={() => void loadGatewayTools()} disabled={gatewayStatus === 'checking'}>{t('Refresh')}</button>
          </div>
          <div className="sr-only" role="status" aria-live="polite" aria-atomic="true" data-mcp-copy-live>{copyNotice}</div>
          {gatewayError && <div className="connect__error" role="alert" data-mcp-tools-error>{t('Could not load MCP tools: {error}', { error: gatewayError })}</div>}
          {gatewayStatus === 'connected' && gatewayTools.length > 0 ? (
            <details className="mcp-panel__tool-disclosure">
              <summary>{t('Tools ({count})', { count: gatewayTools.length })}</summary>
              <ul className="mcp-panel__tool-list" aria-label={t('Lemon-Tools MCP tools')} data-mcp-tools-list>
                {gatewayTools.map(tool => (
                  <li key={tool.name} className="mcp-panel__tool-row">
                    <div className="mcp-panel__tool-heading">
                      <code className="mcp-panel__tool-name">{tool.name}</code>
                      <span className="mcp-panel__tool-meta">{toolInputMetadata(tool.inputSchema, locale)}</span>
                    </div>
                    {tool.description && <p className="mcp-panel__tool-description">{tool.description}</p>}
                  </li>
                ))}
              </ul>
            </details>
          ) : gatewayStatus === 'connected' ? <p className="connect__empty">{t('No tools returned.')}</p> : null}
        </section>

        {isActive && <ExternalMcpPanel />}
      </div>
    </section>
  );
};

export default McpPanel;
