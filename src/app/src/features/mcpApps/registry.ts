import { McpConnection, visibleTo, uiUri, record, UI_MIME, type ExternalTool, type Json } from './client';

import { validatePairingKey, verifyProxy } from './pairing';

export { SANDBOX_URL } from './pairing';
export const MAX_UI_HTML = 8 * 1024 * 1024;
export const MAX_APP_RESULT = 16 * 1024 * 1024;

export interface Provider {
  id: string;
  name: string;
  url: string;
  apps: boolean;
  tools: ExternalTool[];
}
interface ConnectedProvider { provider: Provider; connection: McpConnection; pairingKey: string; lifetime: AbortController }
const connections = new Map<string, ConnectedProvider>();
const pending = new Set<McpConnection>();
let snapshot: Provider[] = [];
const listeners = new Set<() => void>();
export const getProviders = () => snapshot;
export function subscribeProviders(listener: () => void): () => void {
  listeners.add(listener);
  return () => { listeners.delete(listener); };
}
function publish(): void {
  snapshot = [...connections.values()].map(entry => entry.provider);
  for (const listener of listeners) listener();
}
function randomId(): string {
  return Array.from(crypto.getRandomValues(new Uint8Array(8)), byte => byte.toString(16).padStart(2, '0')).join('');
}
export async function connectProvider(name: string, url: string, token: string, apps: boolean, pairingKey = ''): Promise<Provider> {
  const key = apps ? validatePairingKey(pairingKey) : '';
  if (!name.trim() || name.trim().length > 100) throw new Error('Enter a provider name of 1–100 characters.');
  if (connections.size + pending.size >= 16) throw new Error('Too many external MCP connections.');
  const connection = new McpConnection(url, token, apps);
  pending.add(connection);
  try {
    await connection.initialize();
    const tools = await connection.tools();
    if (!pending.has(connection)) throw new Error('Connection cancelled.');
    const provider = { id: `mcp_${randomId()}`, name: name.trim(), url: connection.url, apps, tools };
    connections.set(provider.id, { provider, connection, pairingKey: key, lifetime: new AbortController() });
    publish();
    return provider;
  } catch (error) {
    connection.close();
    throw error;
  } finally { pending.delete(connection); }
}
export function disconnectProvider(id: string): void {
  const entry = connections.get(id);
  if (!entry) return;
  connections.delete(id);
  entry.lifetime.abort();
  entry.connection.close();
  publish();
}
export function clearProviders(): void {
  for (const connection of pending) connection.close();
  pending.clear();
  for (const entry of connections.values()) { entry.lifetime.abort(); entry.connection.close(); }
  connections.clear();
  publish();
}
function requireProvider(id: string): ConnectedProvider {
  const entry = connections.get(id);
  if (!entry) throw new Error('MCP provider is disconnected.');
  return entry;
}
export const isExternalRuntimeName = (name: string): boolean => /^mcp_[0-9a-f]{16}_/.test(name);
export function providerSignal(id: string): AbortSignal { return requireProvider(id).lifetime.signal; }
export async function verifyProviderProxy(id: string, origin: string, nonce: string, proof: unknown): Promise<boolean> {
  const entry = requireProvider(id);
  return entry.provider.apps && await verifyProxy(entry.pairingKey, origin, nonce, proof) && connections.get(id) === entry;
}
export function runtimeName(provider: Provider, tool: ExternalTool): string {
  // The random per-connection namespace prevents stale persisted tool selections
  // from granting permission to a newly configured server with the same name.
  const index = provider.tools.indexOf(tool);
  const name = tool.name.replace(/[^A-Za-z0-9_-]/g, '_').slice(0, 30);
  return `${provider.id}_${index}_${name}`;
}
export interface McpAppView {
  id: string;
  providerId: string;
  tool: ExternalTool;
  args: Json;
  result: Json;
}

export async function callProviderTool(providerId: string, name: string, args: Json, audience: 'model' | 'app', signal?: AbortSignal): Promise<Json> {
  const entry = requireProvider(providerId);
  const tool = entry.provider.tools.find(item => item.name === name);
  if (!tool || !visibleTo(tool, audience) || (audience === 'app' && !entry.provider.apps)) throw new Error('MCP tool is not authorized for this caller.');
  if (signal?.aborted) throw new Error('MCP call cancelled.');
  const result = await entry.connection.call(name, args, signal);
  if (!connections.has(providerId) || signal?.aborted) throw new Error('MCP call cancelled.');
  // Multi-round-trip input requests are not supported or silently approved.
  if (result.resultType === 'input_required' || result.inputRequests !== undefined || result.inputRequired !== undefined) throw new Error('This MCP tool requires unsupported additional client input.');
  if (!Array.isArray(result.content) && !record(result.structuredContent)) throw new Error('Invalid MCP tool result.');
  return result;
}
export function createAppView(provider: Provider, tool: ExternalTool, args: Json, result: Json): McpAppView | undefined {
  if (!provider.apps || !uiUri(tool) || result.isError === true || !connections.has(provider.id)) return;
  if (JSON.stringify(result).length > MAX_APP_RESULT || JSON.stringify(args).length > MAX_UI_HTML) return;
  return { id: randomId(), providerId: provider.id, tool, args, result };
}
export function decodeHtmlResource(result: Json, uri: string): string {
  if (!Array.isArray(result.contents)) throw new Error('Invalid MCP UI resource.');
  const matches = result.contents.map(record).filter(item => item?.uri === uri && item.mimeType === UI_MIME);
  if (matches.length !== 1) throw new Error('Expected exactly one matching MCP App HTML resource.');
  const resource = matches[0]!;
  let html: string;
  if (typeof resource.text === 'string') html = resource.text;
  else if (typeof resource.blob === 'string' && resource.blob.length <= Math.ceil(MAX_UI_HTML / 3) * 4 + 4) {
    const bytes = Uint8Array.from(atob(resource.blob), value => value.charCodeAt(0));
    html = new TextDecoder('utf-8', { fatal: true }).decode(bytes);
  } else throw new Error('MCP UI resource has no supported HTML content.');
  if (new TextEncoder().encode(html).length > MAX_UI_HTML) throw new Error('MCP UI resource is too large.');
  return html;
}
export async function readApp(view: McpAppView, signal?: AbortSignal): Promise<string> {
  const { connection, provider } = requireProvider(view.providerId);
  if (!provider.apps) throw new Error('MCP Apps are not enabled for this provider.');
  const tool = provider.tools.find(item => item.name === view.tool.name);
  const uri = tool && uiUri(tool);
  if (!uri) throw new Error('No MCP App resource declared.');
  const result = await connection.read(uri, signal);
  return decodeHtmlResource(result, uri);
}

export function modelResult(result: Json): string {
  // UI-only metadata and binary resources must not be sent to a remote LLM.
  const blocks = Array.isArray(result.content) ? result.content : [];
  const text = blocks.flatMap(raw => {
    const block = record(raw);
    if (block?.type === 'text' && typeof block.text === 'string') return [block.text];
    if (block?.type === 'resource_link' || block?.type === 'resource') return ['[MCP resource omitted from model context]'];
    if (block?.type === 'image' || block?.type === 'audio') return ['[MCP media omitted from model context]'];
    return [];
  });
  // Structured content is explicitly model-visible under MCP. Never include
  // top-level _meta; cap context and redact long base64/data URI payloads.
  if (result.structuredContent !== undefined) text.push(JSON.stringify(result.structuredContent));
  const summary = text.join('\n').replace(/data:[^;,\s"'<>]+;base64,[A-Za-z0-9+/=]+/gi, '[media omitted]').replace(/[A-Za-z0-9+/]{1024,}={0,2}/g, '[media omitted]');
  return (summary || (result.isError === true ? 'MCP tool failed.' : 'MCP tool completed.')).slice(0, 64000);
}
