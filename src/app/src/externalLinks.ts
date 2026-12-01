export const LEMONADE_RELEASES_URL = 'https://github.com/lemonade-sdk/lemonade/releases';

// The desktop host opens links in the system browser; the web app has only window.open.
export function openExternal(url?: string): void {
  if (!url) return;
  const hostApi = (window as unknown as { api?: { openExternal?: (url: string) => void } }).api;
  if (hostApi?.openExternal) {
    hostApi.openExternal(url);
    return;
  }
  window.open(url, '_blank', 'noopener,noreferrer');
}
