// Prefix native values so they cannot collide with legacy UI state identifiers.
export type ChatThinkingMode = 'normal' | 'off' | 'default' | `effort:${string}`;

export function chatThinkingModes(levels?: readonly string[]): ChatThinkingMode[] {
  const native = [...new Set((levels ?? []).filter(level =>
    typeof level === 'string' && /^[a-zA-Z0-9_-]{1,64}$/.test(level),
  ))];
  if (!native.some(level => level !== 'none' && level !== 'off')) return ['normal', 'off'];
  return ['default', ...native.map((level): ChatThinkingMode => `effort:${level}`)];
}

export function chatThinkingModesForModel(
  modelName: string,
  loadedModels: readonly { model_name: string; reasoning_effort_levels?: readonly string[] }[],
): ChatThinkingMode[] {
  const model = loadedModels.find(item => item.model_name.toLowerCase() === modelName.toLowerCase());
  return chatThinkingModes(model?.reasoning_effort_levels);
}

export function resolveChatThinkingMode(preference: string, modes: readonly ChatThinkingMode[]): ChatThinkingMode {
  const selected = modes.find(mode => mode === preference);
  if (selected) return selected;
  if (preference === 'off' || preference === 'effort:none' || preference === 'effort:off') {
    const disabled = modes.find(mode => mode === 'off' || mode === 'effort:none' || mode === 'effort:off');
    if (disabled) return disabled;
  }
  // Migrate old On preferences to the backend default. Never forward a stale
  // effort after switching models, losing metadata or changing a backend.
  return modes[0] ?? 'normal';
}

export function chatThinkingParams(mode: ChatThinkingMode): Record<string, unknown> {
  if (mode === 'default') return {};
  if (mode === 'normal' || mode === 'off') return { enable_thinking: mode === 'normal' };
  // Native controls travel through the OpenAI-compatible API without also
  // setting enable_thinking or injecting /no_think into the user's prompt.
  return { reasoning_effort: mode.slice('effort:'.length) };
}

// Only describe the controls with a backend-independent meaning. Native effort
// levels are model-defined, including future levels not known to Lemonade.
export function chatThinkingDescription(mode: ChatThinkingMode): string | null {
  switch (mode) {
    case 'normal': return 'Model thinks before answering';
    case 'off':
    case 'effort:none':
    case 'effort:off': return 'Disable or minimize reasoning';
    case 'default': return 'Use model default';
    default: return null;
  }
}

export function chatThinkingLabel(mode: ChatThinkingMode): string {
  switch (mode) {
    case 'normal': return 'On';
    case 'off':
    case 'effort:none':
    case 'effort:off': return 'Off';
    case 'default': return 'Default';
    case 'effort:minimal': return 'Minimal';
    case 'effort:low': return 'Low';
    case 'effort:medium': return 'Medium';
    case 'effort:high': return 'High';
    case 'effort:xhigh': return 'Extra high';
    case 'effort:max': return 'Maximum';
    default: {
      const level = mode.slice('effort:'.length);
      return level.charAt(0).toUpperCase() + level.slice(1);
    }
  }
}
