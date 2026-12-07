import type { ModelInfo } from '../../api';
import { capabilityFromModelInfo, isCollectionRecipe, isOnDemandModelInfo } from '../../modelCapabilities';

export type VariantSource = 'huggingface' | 'modelscope' | 'local_path';

export function variantModelId(model: ModelInfo): string {
  return String(model.model_name ?? model.name ?? model.id ?? '').trim();
}

export function variantRecipe(model: ModelInfo): string {
  return String(model.recipe ?? '').trim().toLowerCase();
}

export type CompanionCheckpointField = { role: string; required: boolean; supported: boolean };

// Older servers do not expose checkpoint metadata. Keep the existing form's
// known roles in that case; an explicit empty list from a new server is final.
const LEGACY_COMPANION_ROLES: Readonly<Record<string, readonly string[]>> = {
  llamacpp: ['mmproj'],
  gufo: ['mmproj'],
  'sd-cpp': ['text_encoder', 'vae'],
  thenoise: ['text_encoder', 'vae'],
};

function roleList(value: unknown): string[] | undefined {
  return Array.isArray(value) && value.every(role => typeof role === 'string' && role.trim())
    ? [...new Set(value as string[])] : undefined;
}

export function companionCheckpointFields(
  recipe: string, capability: string, systemInfo: Record<string, unknown> | null,
  standaloneUpscaler = false, inherited: Readonly<Record<string, string>> = {},
): CompanionCheckpointField[] {
  const recipes = systemInfo?.recipes as Record<string, Record<string, unknown>> | undefined;
  const metadata = recipes?.[recipe];
  const required = roleList(metadata?.required_checkpoints) ?? ['main'];
  const optional = metadata?.optional_checkpoints === undefined
    ? (Object.prototype.hasOwnProperty.call(LEGACY_COMPANION_ROLES, recipe) ? LEGACY_COMPANION_ROLES[recipe] : [])
    : roleList(metadata.optional_checkpoints) ?? [];
  const fields = new Map<string, CompanionCheckpointField>();
  for (const role of [...required, ...optional]) {
    if (role === 'main') continue;
    const isRequired = required.includes(role);
    const chat = capability === 'chat' || capability === 'omni';
    if (!isRequired && (standaloneUpscaler || (role === 'mmproj' && !chat)
      || (role === 'rulehead' && capability !== 'classification'))) continue;
    fields.set(role, { role, required: isRequired, supported: true });
  }
  // Retain inherited roles even if this target recipe cannot consume them. The
  // editor shows these values so omission is always an explicit user decision.
  for (const [role, value] of Object.entries(inherited)) {
    if (role !== 'main' && value.trim() && !fields.has(role)) {
      fields.set(role, { role, required: false, supported: false });
    }
  }
  return [...fields.values()];
}

export function collectCompanionCheckpoints(
  fields: readonly CompanionCheckpointField[], draft: Readonly<Record<string, string>>,
  formatError?: (kind: 'unsupported' | 'missing', roles: string) => string,
): Record<string, string> {
  const value = (role: string) => Object.prototype.hasOwnProperty.call(draft, role) ? draft[role].trim() : '';
  const supported = new Set(fields.filter(field => field.supported).map(field => field.role));
  // Fail closed even if a populated role is missing from the field list.
  const unsupported = Object.keys(draft).filter(role => value(role) && !supported.has(role));
  if (unsupported.length) {
    const roles = unsupported.join(', ');
    throw new Error(formatError?.('unsupported', roles) ??
      `Selected recipe does not support checkpoint roles: ${roles}. Choose another recipe or clear those fields.`);
  }
  const missing = fields.filter(field => field.required && !value(field.role)).map(field => field.role);
  if (missing.length) {
    const roles = missing.join(', ');
    throw new Error(formatError?.('missing', roles) ?? `Missing required checkpoint roles: ${roles}.`);
  }
  return Object.fromEntries(fields.filter(field => field.supported && value(field.role))
    .map(field => [field.role, value(field.role)]));
}

// Only compare explicit, understood artifact origins. An upload or a model in
// an extra models directory may have its own placement/ownership semantics.
export function variantSource(model: ModelInfo): VariantSource | null {
  const source = String(model.source ?? '').trim().toLowerCase();
  const registry = String(model.registry_source ?? '').trim().toLowerCase();
  if (source === 'local_path') return source;
  if (source && source !== 'huggingface' && source !== 'modelscope') return null;
  if (source && registry && source !== registry) return null;
  const resolved = source || registry;
  return resolved === 'huggingface' || resolved === 'modelscope' ? resolved : null;
}

function checkpointRoles(model: ModelInfo): Record<string, string> | null {
  const roles: Record<string, string> = Object.create(null);
  const checkpoints = model.checkpoints;
  if (checkpoints != null) {
    if (typeof checkpoints !== 'object' || Array.isArray(checkpoints)) return null;
    for (const [role, checkpoint] of Object.entries(checkpoints)) {
      if (typeof checkpoint !== 'string' || !checkpoint.trim()) return null;
      roles[role] = checkpoint.trim();
    }
  }
  for (const [role, checkpoint] of [['main', model.checkpoint], ['mmproj', model.mmproj]] as const) {
    if (checkpoint == null || checkpoint === '') continue;
    if (typeof checkpoint !== 'string' || !checkpoint.trim()) return null;
    if (roles[role] && roles[role] !== checkpoint.trim()) return null;
    roles[role] = checkpoint.trim();
  }
  return roles.main ? roles : null;
}

export function modelCompanionCheckpoints(model: ModelInfo): Record<string, string> {
  return Object.fromEntries(Object.entries(checkpointRoles(model) ?? {}).filter(([role]) => role !== 'main'));
}

// This is an identity check, NOT a claim that two engines are compatible.
// Quantization, all companion roles, source and capability must agree exactly.
export function engineVariantKey(model: ModelInfo): string | null {
  const recipe = variantRecipe(model);
  if (!variantModelId(model) || !recipe || isCollectionRecipe(recipe) || isOnDemandModelInfo(model)) return null;
  const source = variantSource(model);
  const roles = checkpointRoles(model);
  const capability = capabilityFromModelInfo(model);
  if (!source || !roles || capability === 'unknown') return null;
  return JSON.stringify([source, capability, Object.entries(roles).sort(([a], [b]) => a.localeCompare(b))]);
}

// Only open the form when every source checkpoint can be represented. Never
// silently drop unrepresentable artifacts on older servers.
export function canAddEngineVariant(model: ModelInfo, systemInfo: Record<string, unknown> | null = null): boolean {
  if (!engineVariantKey(model)) return false;
  const roles = checkpointRoles(model)!;
  const supported = new Set(companionCheckpointFields(variantRecipe(model), capabilityFromModelInfo(model), systemInfo)
    .map(field => field.role));
  return Object.keys(roles).every(role => role === 'main' || supported.has(role));
}

export type EngineVariantGroups = ReadonlyMap<string, readonly ModelInfo[]>;

export function engineVariantGroups(models: readonly ModelInfo[]): EngineVariantGroups {
  const buckets = new Map<string, ModelInfo[]>();
  for (const model of models) {
    const key = engineVariantKey(model);
    if (key === null) continue;
    const bucket = buckets.get(key);
    if (bucket) bucket.push(model);
    else buckets.set(key, [model]);
  }
  const result = new Map<string, readonly ModelInfo[]>();
  for (const bucket of buckets.values()) {
    // Public IDs may omit user. for registered models. The custom label is
    // not authoritative: catalog entries may carry it too.
    const custom = bucket.filter(model => model.user_registered === true
      || (model.user_registered === undefined && variantModelId(model).toLowerCase().startsWith('user.')));
    const catalogCount = bucket.length - custom.length;
    // A single catalog entry is an unambiguous relative of these customs.
    // With multiple catalog entries, there is no authoritative parent: keep
    // each catalog entry independent and group only the custom registrations.
    const members = catalogCount === 1 ? bucket : custom;
    if (new Set(members.map(variantRecipe)).size < 2) continue;
    for (const model of members) result.set(variantModelId(model), members);
  }
  return result;
}

// Layout only. Call within each already filtered and sorted status section.
// Keep every registration as an independent row with its original actions;
// never elect a representative, which would implicitly prefer one engine.
// Groups retain the position of their first member and internal row order.
export function groupEngineVariantRows<T extends { model: ModelInfo }>(
  rows: readonly T[], groups: EngineVariantGroups,
): T[][] {
  const clusters: T[][] = [];
  const byGroup = new Map<readonly ModelInfo[], T[]>();
  for (const row of rows) {
    const group = groups.get(variantModelId(row.model));
    const existing = group && byGroup.get(group);
    if (existing) {
      existing.push(row);
    } else {
      const cluster = [row];
      clusters.push(cluster);
      if (group) byGroup.set(group, cluster);
    }
  }
  return clusters;
}

// Registration already uses the user.* namespace and accepts replacement.
// Do not intentionally shadow any existing ID when creating a new variant.
export function variantNameTaken(name: string, models: readonly ModelInfo[]): boolean {
  const key = (id: string) => id.trim().toLowerCase().replace(/^(user|builtin|extra)\./, '');
  return models.some(model => key(variantModelId(model)) === key(name));
}
