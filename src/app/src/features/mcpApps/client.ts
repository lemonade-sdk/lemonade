export type Json = Record<string, unknown>;
export const UI_MIME = 'text/html;profile=mcp-app';
export const UI_PROTOCOL = '2026-01-26';
const LEGACY = ['2025-11-25', '2025-06-18', '2025-03-26'];
const MODERN = '2026-07-28';
const CLIENT = { name: 'Lemonade GUI', version: '1.0.0' };
const MAX_RESPONSE = 24 * 1024 * 1024;
const MAX_TOOLS = 256;
export const MAX_TOOL_ARGUMENTS = 16 * 1024;
const MAX_CATALOG_BYTES = 2 * 1024 * 1024;

export function record(value: unknown): Json | undefined {
  return value !== null && typeof value === 'object' && !Array.isArray(value) ? value as Json : undefined;
}

export function endpoint(value: string): string {
  if (value.length > 2048) throw new Error('MCP endpoint is too long.');
  const url = new URL(value.trim());
  if (url.username || url.password || url.search || url.hash) throw new Error('Use an endpoint without embedded credentials, query or fragment.');
  if (url.protocol !== 'https:' && !(url.protocol === 'http:' && ['localhost', '127.0.0.1', '[::1]'].includes(url.hostname))) {
    throw new Error('MCP requires HTTPS, or HTTP on localhost.');
  }
  return url.href;
}

export interface ExternalTool {
  name: string;
  description?: string;
  inputSchema: Json;
  _meta?: Json;
  title?: string;
}

export function uiMeta(tool: ExternalTool): Json | undefined { return record(tool._meta?.ui); }
export function uiUri(tool: ExternalTool): string | undefined {
  const uri = uiMeta(tool)?.resourceUri ?? tool._meta?.['ui/resourceUri'];
  return typeof uri === 'string' && uri.startsWith('ui://') && uri.length <= 2048 ? uri : undefined;
}
export function visibleTo(tool: ExternalTool, audience: 'model' | 'app'): boolean {
  const visibility = uiMeta(tool)?.visibility;
  return visibility === undefined || (Array.isArray(visibility) && visibility.includes(audience));
}

class HttpError extends Error {
  constructor(public readonly status: number, method: string) { super(`MCP ${method}: HTTP ${status}`); }
}

class RpcError extends Error {
  constructor(public readonly code: number, message: string) { super(message); }
}

// Read only the matching response. SSE streams can remain open after the RPC
// result arrives; never wait for their EOF or accumulate an unbounded body.
export async function readRpc(response: Response, id: number): Promise<Json> {
  const reader = response.body?.getReader();
  if (!reader) throw new Error('Missing MCP response body.');
  const decoder = new TextDecoder();
  const mime = (response.headers.get('content-type') || '').split(';', 1)[0].trim().toLowerCase();
  const sse = mime === 'text/event-stream';
  if (!sse && mime !== 'application/json') {
    void reader.cancel().catch(() => undefined);
    throw new Error('Unsupported MCP response content type.');
  }
  let buffer = '';
  let size = 0;
  const match = (raw: string): Json | undefined => {
    const message = record(JSON.parse(raw));
    if (!message || message.jsonrpc !== '2.0' || message.id !== id || 'method' in message) return;
    if (message.error !== undefined) {
      const error = record(message.error);
      throw new RpcError(typeof error?.code === 'number' ? error.code : -32603, String(error?.message ?? 'MCP error').slice(0, 1000));
    }
    const result = record(message.result);
    if (!result) throw new Error('Invalid MCP result.');
    return result;
  };
  try {
    for (;;) {
      const { value, done } = await reader.read();
      size += value?.byteLength ?? 0;
      if (size > MAX_RESPONSE) throw new Error('MCP response exceeds the size limit.');
      buffer += decoder.decode(value, { stream: !done });
      if (sse) {
        let boundary: RegExpExecArray | null;
        // Do not allow a CRLF pair to backtrack into two line endings.
        while ((boundary = /(?:\r\n|\r(?!\n)|\n){2}/.exec(buffer))) {
          const event = buffer.slice(0, boundary.index);
          buffer = buffer.slice(boundary.index + boundary[0].length);
          const data = event.split(/\r\n|\r|\n/).filter(line => line.startsWith('data:')).map(line => line.slice(5).replace(/^ /, '')).join('\n');
          if (!data) continue;
          const result = match(data);
          if (result) return result;
        }
      } else if (done) {
        const result = match(buffer);
        if (result) return result;
      }
      if (done) throw new Error('MCP response ended without a matching result.');
    }
  } finally {
    void reader.cancel().catch(() => undefined);
  }
}

export class McpConnection {
  readonly url: string;
  private session = '';
  private version = '';
  private sequence = 0;
  private closed = false;
  private lifetime = new AbortController();
  private readonly capabilities: Json;

  constructor(url: string, private token: string, apps: boolean) {
    this.url = endpoint(url);
    if (token.length > 8192 || /[\x00-\x1f\x7f]/.test(token)) throw new Error('Invalid MCP bearer token.');
    this.capabilities = apps ? { extensions: { 'io.modelcontextprotocol/ui': { mimeTypes: [UI_MIME] } } } : {};
  }

  private async exchange(method: string, params: Json, notification = false, signal?: AbortSignal): Promise<Json> {
    if (this.closed || signal?.aborted) throw new Error('MCP connection closed or request cancelled.');
    const controller = new AbortController();
    const cancel = () => controller.abort();
    this.lifetime.signal.addEventListener('abort', cancel, { once: true });
    signal?.addEventListener('abort', cancel, { once: true });
    const timeout = setTimeout(cancel, method === 'server/discover' || method === 'initialize' ? 10000 : 120000);
    const id = ++this.sequence;
    const headers: Record<string, string> = { Accept: 'application/json, text/event-stream', 'Content-Type': 'application/json' };
    if (this.token) headers.Authorization = `Bearer ${this.token}`;
    if (this.version) headers['MCP-Protocol-Version'] = this.version;
    if (this.session) headers['Mcp-Session-Id'] = this.session;
    const message: Json = { jsonrpc: '2.0', method, params, ...(notification ? {} : { id }) };
    if (this.version === MODERN) {
      headers['Mcp-Method'] = method;
      const name = method === 'resources/read' ? params.uri : params.name;
      if (typeof name === 'string') headers['Mcp-Name'] = name;
      message.params = { ...params, _meta: {
        'io.modelcontextprotocol/protocolVersion': MODERN,
        'io.modelcontextprotocol/clientInfo': CLIENT,
        'io.modelcontextprotocol/clientCapabilities': this.capabilities,
      } };
    }
    try {
      const response = await fetch(this.url, {
        method: 'POST', headers, body: JSON.stringify(message), signal: controller.signal,
        credentials: 'omit', redirect: 'error', referrerPolicy: 'no-referrer', cache: 'no-store',
      });
      if (!response.ok) {
        void response.body?.cancel().catch(() => undefined);
        throw new HttpError(response.status, method);
      }
      if (method === 'initialize') this.session = response.headers.get('Mcp-Session-Id') || '';
      if (notification) {
        void response.body?.cancel().catch(() => undefined);
        return {};
      }
      const result = await readRpc(response, id);
      if (this.version === MODERN && result.resultType !== 'complete') {
        throw new Error('Unsupported or incomplete MCP 2026 result.');
      }
      return result;
    } finally {
      clearTimeout(timeout);
      signal?.removeEventListener('abort', cancel);
      this.lifetime.signal.removeEventListener('abort', cancel);
    }
  }

  async initialize(): Promise<void> {
    // Probe the stateless revision first. Only the read-only discovery probe
    // is retried using the legacy handshake; tool calls are never replayed.
    this.version = MODERN;
    try {
      const discovered = await this.exchange('server/discover', {});
      const versions = discovered.supportedVersions;
      if (Array.isArray(versions) && versions.includes(MODERN)) return;
      throw new Error('No supported MCP protocol version offered.');
    } catch (error) {
      // Only a legacy-compatible rejection of the discovery request is a
      // reason to try initialize. A browser may also reject the modern-only
      // CORS preflight; a single legacy probe is safe in that case. Never
      // retry authentication errors, timeouts or actual tool invocations.
      if (this.closed || !(
        (error instanceof RpcError && [-32600, -32601, -32602].includes(error.code))
        || (error instanceof HttpError && [400, 404, 405, 415].includes(error.status))
        || error instanceof TypeError
      )) throw error;
    }
    this.version = '';
    const result = await this.exchange('initialize', { protocolVersion: LEGACY[0], capabilities: this.capabilities, clientInfo: CLIENT });
    if (typeof result.protocolVersion !== 'string' || !LEGACY.includes(result.protocolVersion)) throw new Error('Unsupported MCP protocol version.');
    this.version = result.protocolVersion;
    await this.exchange('notifications/initialized', {}, true);
  }

  async tools(): Promise<ExternalTool[]> {
    const tools: ExternalTool[] = [];
    const names = new Set<string>();
    const cursors = new Set<string>();
    let cursor: string | undefined;
    let catalogBytes = 0;
    for (let page = 0; page < 16; page++) {
      const result = await this.exchange('tools/list', cursor ? { cursor } : {});
      if (!Array.isArray(result.tools)) throw new Error('Invalid tools/list result.');
      catalogBytes += new TextEncoder().encode(JSON.stringify(result.tools)).length;
      if (catalogBytes > MAX_CATALOG_BYTES) throw new Error('MCP tool catalog exceeds the size limit.');
      for (const raw of result.tools) {
        const tool = record(raw);
        if (!tool || typeof tool.name !== 'string' || !tool.name || tool.name.length > 256 || !record(tool.inputSchema) || names.has(tool.name)) throw new Error('Invalid or duplicate MCP tool.');
        names.add(tool.name);
        if (names.size > MAX_TOOLS) throw new Error('MCP server exposes too many tools.');
        // The small client does not implement modern custom argument headers.
        // Skip such tools rather than issue a malformed request.
        if (this.version === MODERN && (JSON.stringify(tool.inputSchema).includes('"x-mcp-header"') || !/^[\x21-\x7e]+$/.test(tool.name))) continue;
        tools.push({ name: tool.name, description: typeof tool.description === 'string' ? tool.description.slice(0, 16000) : undefined, title: typeof tool.title === 'string' ? tool.title.slice(0, 256) : undefined, inputSchema: record(tool.inputSchema)!, _meta: record(tool._meta) });
      }
      if (result.nextCursor === undefined || result.nextCursor === '') return tools;
      if (typeof result.nextCursor !== 'string' || result.nextCursor.length > 4096 || cursors.has(result.nextCursor)) throw new Error('Invalid MCP pagination cursor.');
      cursor = result.nextCursor;
      cursors.add(cursor);
    }
    throw new Error('MCP tool pagination exceeds the limit.');
  }

  call(name: string, args: Json, signal?: AbortSignal): Promise<Json> {
    if (new TextEncoder().encode(JSON.stringify(args)).length > MAX_TOOL_ARGUMENTS) return Promise.reject(new Error('MCP arguments exceed the size limit.'));
    return this.exchange('tools/call', { name, arguments: args }, false, signal);
  }
  read(uri: string, signal?: AbortSignal): Promise<Json> {
    if (!uri.startsWith('ui://') || uri.length > 2048 || !/^[\x21-\x7e]+$/.test(uri)) return Promise.reject(new Error('Invalid MCP UI resource URI.'));
    return this.exchange('resources/read', { uri }, false, signal);
  }
  close(): void {
    if (this.closed) return;
    this.closed = true;
    this.lifetime.abort();
    if (this.session) {
      const headers: Record<string, string> = { 'Mcp-Session-Id': this.session, 'MCP-Protocol-Version': this.version };
      if (this.token) headers.Authorization = `Bearer ${this.token}`;
      // A server is allowed to reject DELETE. Disconnect locally regardless.
      const controller = new AbortController();
      const timer = setTimeout(() => controller.abort(), 3000);
      void fetch(this.url, { method: 'DELETE', headers, credentials: 'omit', redirect: 'error', referrerPolicy: 'no-referrer', signal: controller.signal }).then(response => response.body?.cancel()).catch(() => undefined).finally(() => clearTimeout(timer));
    }
    this.token = '';
  }
}
