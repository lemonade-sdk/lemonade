import { MAX_TOOL_ARGUMENTS, record, UI_PROTOCOL, type Json } from './client';
import type { McpAppView } from './registry';

export const PROXY_READY = 'ui/notifications/sandbox-proxy-ready';
export const RESOURCE_READY = 'ui/notifications/sandbox-resource-ready';
export const rpcNotification = (method: string, params: Json = {}): Json => ({ jsonrpc: '2.0', method, params });
export const rpcResult = (id: string | number, result: Json): Json => ({ jsonrpc: '2.0', id, result });
export const rpcError = (id: string | number, code: number, message: string): Json => ({ jsonrpc: '2.0', id, error: { code, message } });
export interface BridgeHooks {
  send(message: Json): void;
  setHeight(height: number): void;
  confirmTool(name: string, args: Json, signal: AbortSignal): Promise<boolean> | boolean;
  callTool(name: string, args: Json, signal: AbortSignal): Promise<Json>;
  confirmDownload(name: string): boolean;
  download(blob: Blob, filename: string): void;
  theme(): 'light' | 'dark';
  platform(): 'desktop' | 'web';
  initialized(): void;
}
const MAX_DOWNLOAD = 16 * 1024 * 1024;

export function downloadResource(params: Json): { filename: string; blob: Blob } {
  if (!Array.isArray(params.contents) || params.contents.length !== 1) throw new Error('Only one embedded PDF download is supported.');
  const content = record(params.contents[0]);
  const resource = content?.type === 'resource' ? record(content.resource) : undefined;
  if (!resource || resource.mimeType !== 'application/pdf' || typeof resource.blob !== 'string' || resource.blob.length > Math.ceil(MAX_DOWNLOAD / 3) * 4 + 4) throw new Error('Only embedded PDF data is supported.');
  const bytes = Uint8Array.from(atob(resource.blob), value => value.charCodeAt(0));
  if (bytes.length > MAX_DOWNLOAD || String.fromCharCode(...bytes.slice(0, 5)) !== '%PDF-') throw new Error('Invalid or oversized PDF data.');
  const tail = typeof resource.uri === 'string' ? resource.uri.split('/').pop() || '' : '';
  const stem = tail.replace(/\.pdf$/i, '').replace(/[^a-zA-Z0-9_-]/g, '-').slice(0, 100) || 'document';
  return { filename: `${stem}.pdf`, blob: new Blob([bytes], { type: 'application/pdf' }) };
}

// Only the MCP server which supplied this view may be reached. The component
// validates the WindowProxy and proxy origin before passing a message here.
export class AppBridge {
  private phase: 'new' | 'initializing' | 'ready' | 'closed' = 'new';
  private readonly controller = new AbortController();
  private busy = false;
  constructor(private view: McpAppView, private hooks: BridgeHooks) {}
  close(): void { this.phase = 'closed'; this.controller.abort(); }
  async receive(raw: unknown): Promise<void> {
    if (this.phase === 'closed') return;
    const message = record(raw);
    if (!message || message.jsonrpc !== '2.0' || typeof message.method !== 'string') return;
    const id = typeof message.id === 'number' || typeof message.id === 'string' ? message.id : undefined;
    const params = record(message.params) || {};
    const respond = (result: Json) => { if (!this.controller.signal.aborted && id !== undefined) this.hooks.send(rpcResult(id, result)); };
    const fail = (code: number, error: string) => { if (!this.controller.signal.aborted && id !== undefined) this.hooks.send(rpcError(id, code, error)); };
    if (message.method === 'ui/initialize' && id !== undefined && this.phase === 'new') {
      if (params.protocolVersion !== UI_PROTOCOL) { fail(-32602, 'Unsupported MCP Apps protocol version.'); return; }
      this.phase = 'initializing';
      respond({ protocolVersion: UI_PROTOCOL, hostInfo: { name: 'Lemonade GUI', version: '1.0.0' },
        hostCapabilities: { serverTools: { listChanged: false }, downloadFile: {}, sandbox: { permissions: {}, csp: {} } },
        hostContext: { toolInfo: { tool: this.view.tool }, theme: this.hooks.theme(), displayMode: 'inline', availableDisplayModes: ['inline'], containerDimensions: { maxHeight: 900 }, platform: this.hooks.platform() } });
      return;
    }
    if (message.method === 'ui/notifications/initialized' && id === undefined && this.phase === 'initializing') {
      this.phase = 'ready';
      this.hooks.send(rpcNotification('ui/notifications/tool-input', { arguments: this.view.args }));
      this.hooks.send(rpcNotification('ui/notifications/tool-result', this.view.result));
      this.hooks.initialized();
      return;
    }
    if (this.phase !== 'ready') { fail(-32000, 'App is not initialized.'); return; }
    if (message.method === 'ui/notifications/size-changed' && id === undefined) {
      if (typeof params.height === 'number' && Number.isFinite(params.height)) this.hooks.setHeight(Math.min(900, Math.max(100, Math.ceil(params.height))));
      return;
    }
    if (id === undefined) return;
    if (message.method === 'ping') { respond({}); return; }
    if (message.method === 'ui/request-display-mode') { respond({ mode: 'inline' }); return; }
    if (this.busy) { fail(-32000, 'Another app request is in progress.'); return; }
    this.busy = true;
    try {
      if (message.method === 'tools/call') {
        const name = params.name;
        const args = params.arguments === undefined ? {} : record(params.arguments);
        if (typeof name !== 'string' || name.length > 256 || !args || new TextEncoder().encode(JSON.stringify(args)).length > MAX_TOOL_ARGUMENTS) { fail(-32602, 'Invalid tool parameters.'); return; }
        if (!await this.hooks.confirmTool(name, args, this.controller.signal) || this.controller.signal.aborted) { fail(-32000, 'Tool call not approved.'); return; }
        respond(await this.hooks.callTool(name, args, this.controller.signal));
      } else if (message.method === 'ui/download-file') {
        const file = downloadResource(params);
        if (!this.hooks.confirmDownload(file.filename)) { respond({ isError: true }); return; }
        this.hooks.download(file.blob, file.filename);
        respond({});
      } else {
        // Never forward arbitrary RPC, open links, grant OS permissions or
        // insert data into model context from untrusted app messages.
        fail(-32601, 'Method not supported by this host.');
      }
    } catch (error) {
      fail(-32000, error instanceof Error ? error.message.slice(0, 1000) : 'App request failed.');
    } finally { this.busy = false; }
  }
}
