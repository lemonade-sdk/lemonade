export const LEMONADE_RELEASES_URL = 'https://github.com/lemonade-sdk/lemonade/releases';
const NEW_TAB = '_blank';
const NEW_TAB_FEATURES = 'noopener,noreferrer';

// The desktop host opens links in the system browser; the web app has only window.open.
export function openExternal(url?: string): void {
  if (!url) return;
  const hostApi = (window as unknown as { api?: { openExternal?: (url: string) => void } }).api;
  if (hostApi?.openExternal) {
    hostApi.openExternal(url);
    return;
  }
  window.open(url, NEW_TAB, NEW_TAB_FEATURES);
}
