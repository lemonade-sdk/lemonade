import { MAX_TOOL_ARGUMENTS, type Json } from './client';

// A native dialog gives the user the complete, scrollable arguments, rather
// than approving a truncated preview. Serialize requests from parallel calls.
let queue: Promise<unknown> = Promise.resolve();
export function approveTool(title: string, approve: string, cancel: string, provider: string, name: string, args: Json, signal?: AbortSignal): Promise<boolean> {
  const details = JSON.stringify(args, null, 2);
  if (new TextEncoder().encode(details).length > MAX_TOOL_ARGUMENTS) return Promise.resolve(false);
  const run = () => {
    if (signal?.aborted || typeof document === 'undefined' || !document.body) return Promise.resolve(false);
    return new Promise<boolean>(resolve => {
      const dialog = document.createElement('dialog');
      if (typeof dialog.showModal !== 'function') { resolve(false); return; }
      dialog.setAttribute('aria-label', title);
      dialog.style.cssText = 'max-width:min(640px,90vw);max-height:85vh;background:var(--bg-secondary,#fff);color:var(--text-primary,#111);border:1px solid var(--border-subtle,#888);border-radius:8px;padding:20px;';
      const heading = document.createElement('h2');
      heading.textContent = title;
      const target = document.createElement('p');
      target.textContent = `${provider}\n${name}`;
      target.style.cssText = 'white-space:pre-wrap;overflow-wrap:anywhere;';
      const pre = document.createElement('pre');
      pre.textContent = details;
      pre.tabIndex = 0;
      pre.style.cssText = 'max-height:45vh;overflow:auto;white-space:pre-wrap;overflow-wrap:anywhere;';
      const yes = document.createElement('button');
      yes.type = 'button'; yes.className = 'btn btn--primary'; yes.textContent = approve;
      const no = document.createElement('button');
      no.type = 'button'; no.className = 'btn btn--ghost'; no.textContent = cancel;
      no.autofocus = true;
      const actions = document.createElement('div');
      actions.style.cssText = 'display:flex;justify-content:flex-end;gap:8px;';
      actions.append(no, yes);
      dialog.append(heading, target, pre, actions);
      let finished = false;
      const finish = (approved: boolean) => {
        if (finished) return;
        finished = true;
        signal?.removeEventListener('abort', abort);
        if (dialog.open) dialog.close();
        dialog.remove();
        resolve(approved && !signal?.aborted);
      };
      const abort = () => finish(false);
      yes.onclick = () => finish(true);
      no.onclick = abort;
      dialog.addEventListener('cancel', event => { event.preventDefault(); abort(); });
      dialog.addEventListener('close', abort);
      signal?.addEventListener('abort', abort, { once: true });
      document.body.append(dialog);
      try { dialog.showModal(); } catch { abort(); }
    });
  };
  const result = queue.then(run, run);
  queue = result.catch(() => false);
  return result;
}
