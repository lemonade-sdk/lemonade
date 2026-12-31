import { useEffect } from 'react';

const ESCAPE_KEY = 'Escape';

// Calls `onEscape` for an Escape keydown anywhere in the document while `active`.
// `preventDefault` keeps the webview from acting on the key as well, such as leaving
// full screen.
export function useEscapeKey(onEscape: () => void, active = true, preventDefault = false): void {
  useEffect(() => {
    if (!active) return;
    const onKeyDown = (event: KeyboardEvent) => {
      if (event.key !== ESCAPE_KEY) return;
      if (preventDefault) event.preventDefault();
      onEscape();
    };
    document.addEventListener('keydown', onKeyDown);
    return () => document.removeEventListener('keydown', onKeyDown);
  }, [onEscape, active, preventDefault]);
}
