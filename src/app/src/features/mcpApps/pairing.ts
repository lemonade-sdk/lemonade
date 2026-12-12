// A separately installed local proxy must prove possession of its one-time
// startup key before it receives any app HTML, arguments or result metadata.
export const SANDBOX_URL = 'http://127.0.0.1:13306/sandbox.html';
export function canHostApps(): boolean {
  return typeof window !== 'undefined' && window.isSecureContext && !!globalThis.crypto?.subtle
    && !('__TAURI_INTERNALS__' in window) && window.api?.isWebApp !== false && /^https?:$/.test(window.location.protocol)
    && window.location.origin !== new URL(SANDBOX_URL).origin;
}
export function validatePairingKey(value: string): string {
  const key = value.trim();
  if (!/^[0-9a-f]{64}$/.test(key)) throw new Error('Enter the 64-character sandbox pairing key.');
  return key;
}
export function challenge(): string {
  return Array.from(crypto.getRandomValues(new Uint8Array(32)), byte => byte.toString(16).padStart(2, '0')).join('');
}
export async function verifyProxy(key: string, host: string, nonce: string, proof: unknown): Promise<boolean> {
  if (typeof proof !== 'string' || !/^[0-9a-f]{64}$/.test(proof)) return false;
  const bytes = (hex: string) => Uint8Array.from(hex.match(/../g) || [], byte => parseInt(byte, 16));
  const cryptoKey = await crypto.subtle.importKey('raw', bytes(validatePairingKey(key)), { name: 'HMAC', hash: 'SHA-256' }, false, ['verify']);
  return crypto.subtle.verify('HMAC', cryptoKey, bytes(proof), new TextEncoder().encode(`${host}\n${nonce}`));
}
