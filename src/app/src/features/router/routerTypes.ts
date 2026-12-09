import type { ModelInfo } from '../../api';

export const ROUTER_RECIPE = 'collection.router' as const;
export const ROUTER_SCHEMA_VERSION = '1' as const;
export const SAFE_ROUTER_ID = /^[A-Za-z0-9._-]+$/;
export const MAX_ROUTER_TREE_DEPTH = 64;

export type RouterClassifierType = 'classifier' | 'semantic_similarity' | 'llm';
export type RouterOnError = 'match_true' | 'match_false';
export type RouterRoutingMode = 'rules' | 'llm';
export type RouterGroupOperator = 'all' | 'any' | 'not';
export type RouterLeafType =
  | 'keywords_any'
  | 'keywords_all'
  | 'regex'
  | 'min_chars'
  | 'max_chars'
  | 'has_tools'
  | 'has_images'
  | 'classifier'
  | 'metadata';
export type RouterMetadataComparator = 'equals' | 'any' | 'exists';

export interface RouterClassifier {
  id: string;
  type: RouterClassifierType;
  model: string;
  prompt: string;
  labels: string[];
  defaultLabel?: string;
  referencePhrases: Record<string, string[]>;
  onError: RouterOnError;
}

export interface RouterLlmRouter {
  model: string;
  prompt: string;
}

export interface RouterLeafNode {
  id: string;
  kind: 'leaf';
  type: RouterLeafType;
  textValue?: string;
  numberValue?: number;
  booleanValue?: boolean;
  classifierId?: string;
  label?: string;
  minScore?: number;
  maxScore?: number;
  metadataKey?: string;
  metadataComparator?: RouterMetadataComparator;
  metadataValues?: string;
}

export interface RouterGroupNode {
  id: string;
  kind: 'group';
  operator: RouterGroupOperator;
  children: RouterNode[];
}

export type RouterNode = RouterLeafNode | RouterGroupNode;

export interface RouterRule {
  id: string;
  routeTo: string;
  condition: RouterNode;
  outputsText?: string;
}

export interface RouterDraft {
  modelName?: string;
  name: string;
  candidates: string[];
  defaultModel: string;
  mode: RouterRoutingMode;
  llmRouter: RouterLlmRouter;
  classifiers: RouterClassifier[];
  rules: RouterRule[];
}

export interface RouterPullRequest {
  version: typeof ROUTER_SCHEMA_VERSION;
  model_name: string;
  recipe: typeof ROUTER_RECIPE;
  components: string[];
  routing: {
    candidates: string[];
    default_model: string;
    router?: {
      type: 'llm';
      model: string;
      prompt: string;
    };
    classifiers?: Array<Record<string, unknown>>;
    rules?: Array<Record<string, unknown>>;
  };
}

let generatedId = 0;
export function createRouterNodeId(prefix = 'node'): string {
  generatedId += 1;
  return `${prefix}-${Date.now().toString(36)}-${generatedId.toString(36)}`;
}

export function normalizeRouterModelName(value: string): string {
  const raw = String(value || '').trim().replace(/^user\./i, '');
  const slug = raw
    .replace(/[^A-Za-z0-9._-]+/g, '-')
    .replace(/-+/g, '-')
    .replace(/^[-.]+|[-.]+$/g, '')
    .slice(0, 72);
  return `user.${slug || 'router'}`;
}

export function routerDisplayName(modelName: string): string {
  return String(modelName || '').replace(/^user\./i, '');
}

export function createRouterLeaf(type: RouterLeafType = 'keywords_any'): RouterLeafNode {
  const base: RouterLeafNode = { id: createRouterNodeId('leaf'), kind: 'leaf', type };
  switch (type) {
    case 'keywords_any':
    case 'keywords_all':
    case 'regex':
      base.textValue = '';
      break;
    case 'min_chars':
      base.numberValue = 500;
      break;
    case 'max_chars':
      base.numberValue = 2000;
      break;
    case 'has_tools':
    case 'has_images':
      base.booleanValue = true;
      break;
    case 'classifier':
      base.classifierId = '';
      base.minScore = 0.5;
      break;
    case 'metadata':
      base.metadataKey = '';
      base.metadataComparator = 'equals';
      base.metadataValues = '';
      break;
  }
  return base;
}

const SINGLETON_ROUTER_LEAF_TYPES = new Set<RouterLeafType>([
  'keywords_any',
  'keywords_all',
  'min_chars',
  'max_chars',
  'has_tools',
  'has_images',
]);

/**
 * Identity for direct-child conditions that are semantically redundant when
 * repeated inside one gate. Regex, classifier, and metadata leaves are
 * intentionally not singletons: two regexes, two different classifier bands,
 * or multiple metadata predicates can express distinct constraints that cannot
 * be merged losslessly into one leaf.
 */
export function routerConditionIdentity(node: RouterNode): string | null {
  if (node.kind !== 'leaf' || !SINGLETON_ROUTER_LEAF_TYPES.has(node.type)) return null;
  return node.type;
}

export function createRouterGroup(operator: RouterGroupOperator = 'all'): RouterGroupNode {
  return {
    id: createRouterNodeId('group'),
    kind: 'group',
    operator,
    children: operator === 'not'
      ? [createRouterLeaf()]
      : [createRouterLeaf(), createRouterLeaf('has_tools')],
  };
}

export function createRouterRule(index = 0, routeTo = ''): RouterRule {
  return {
    id: `rule-${index + 1}`,
    routeTo,
    condition: createRouterLeaf(),
    outputsText: '',
  };
}

export function createRouterClassifier(index = 0, type: RouterClassifierType = 'classifier'): RouterClassifier {
  return {
    id: `classifier-${index + 1}`,
    type,
    model: '',
    prompt: '',
    labels: type === 'semantic_similarity' ? [] : type === 'llm' ? ['match', 'other'] : ['match'],
    defaultLabel: type === 'semantic_similarity' ? undefined : type === 'llm' ? 'other' : 'match',
    referencePhrases: type === 'semantic_similarity' ? { concept: ['example phrase'] } : {},
    onError: 'match_false',
  };
}

export function createEmptyRouterDraft(): RouterDraft {
  return {
    name: '',
    candidates: [],
    defaultModel: '',
    mode: 'rules',
    llmRouter: { model: '', prompt: '' },
    classifiers: [],
    rules: [createRouterRule(0)],
  };
}

function splitList(value: unknown): string[] {
  if (Array.isArray(value)) return value.map(item => String(item).trim()).filter(Boolean);
  // A comma is valid data in server-side keywords/metadata values, so list-valued
  // rule fields use one item per line in the editor.
  return String(value ?? '').split(/\r?\n/).map(item => item.trim()).filter(Boolean);
}

function routerNodeHasMeaningfulProgress(node: RouterNode): boolean {
  if (node.kind === 'group') return true;
  if (node.type !== 'keywords_any') return true;
  return splitList(node.textValue).length > 0;
}

export function routerDraftHasRulesProgress(draft: RouterDraft): boolean {
  if (draft.classifiers.length > 0) return true;
  if (draft.rules.length === 0) return false;
  if (draft.rules.length > 1) return true;

  const rule = draft.rules[0];
  return rule.id !== 'rule-1'
    || rule.routeTo !== draft.defaultModel
    || Boolean(rule.outputsText?.trim())
    || routerNodeHasMeaningfulProgress(rule.condition);
}

export function routerDraftHasLlmProgress(draft: RouterDraft): boolean {
  return Boolean(draft.llmRouter.model.trim() || draft.llmRouter.prompt.trim());
}

/**
 * Add or remove a routing candidate while keeping the dependent default/rule
 * destinations valid. UI affordances (checkboxes, connection-row trash
 * buttons, future pickers) should all use this transition rather than editing
 * the candidate array independently.
 */
export function toggleRouterDraftCandidate(draft: RouterDraft, modelName: string): RouterDraft {
  const exists = draft.candidates.includes(modelName);
  const candidates = exists
    ? draft.candidates.filter(candidate => candidate !== modelName)
    : [...draft.candidates, modelName];
  const defaultModel = candidates.includes(draft.defaultModel)
    ? draft.defaultModel
    : (candidates[0] || '');
  const rules = draft.rules.map(rule => ({
    ...rule,
    routeTo: candidates.includes(rule.routeTo) ? rule.routeTo : defaultModel,
  }));
  return { ...draft, candidates, defaultModel, rules };
}

export function switchRouterDraftMode(draft: RouterDraft, mode: RouterRoutingMode): RouterDraft {
  if (mode === draft.mode) return draft;
  if (mode === 'llm') {
    return { ...draft, mode: 'llm', rules: [], classifiers: [] };
  }
  return {
    ...draft,
    mode: 'rules',
    llmRouter: { model: '', prompt: '' },
    classifiers: [],
    rules: [createRouterRule(0, draft.defaultModel)],
  };
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return !!value && typeof value === 'object' && !Array.isArray(value);
}

export function classifierLabels(classifier: RouterClassifier | undefined): string[] {
  if (!classifier) return [];
  const labels = classifier.type === 'semantic_similarity'
    ? Object.keys(classifier.referencePhrases)
    : classifier.labels;
  return labels.map(label => label.trim()).filter(Boolean);
}

export function renameClassifierReference(node: RouterNode, previousId: string, nextId: string): RouterNode {
  if (node.kind === 'leaf') {
    return node.type === 'classifier' && node.classifierId === previousId
      ? { ...node, classifierId: nextId }
      : node;
  }
  return { ...node, children: node.children.map(child => renameClassifierReference(child, previousId, nextId)) };
}

export function renameClassifierLabelReference(
  node: RouterNode,
  classifierId: string,
  previousLabel: string,
  nextLabel: string,
): RouterNode {
  if (node.kind === 'leaf') {
    return node.type === 'classifier' && node.classifierId === classifierId && node.label === previousLabel
      ? { ...node, label: nextLabel }
      : node;
  }
  return {
    ...node,
    children: node.children.map(child => renameClassifierLabelReference(child, classifierId, previousLabel, nextLabel)),
  };
}

export function routerNodeReferencesClassifier(node: RouterNode, classifierId: string): boolean {
  if (node.kind === 'leaf') return node.type === 'classifier' && node.classifierId === classifierId;
  return node.children.some(child => routerNodeReferencesClassifier(child, classifierId));
}

function routerNodeComparable(node: RouterNode): unknown {
  if (node.kind === 'leaf') {
    const { id: _id, ...rest } = node;
    return rest;
  }
  return {
    kind: node.kind,
    operator: node.operator,
    children: node.children.map(routerNodeComparable),
  };
}

/** Stable dirty-state fingerprint that intentionally ignores generated graph IDs. */
export function routerDraftFingerprint(draft: RouterDraft): string {
  return JSON.stringify({
    modelName: draft.modelName || '',
    name: draft.name,
    candidates: draft.candidates,
    defaultModel: draft.defaultModel,
    mode: draft.mode,
    llmRouter: draft.llmRouter,
    classifiers: draft.classifiers,
    rules: draft.rules.map(rule => ({
      id: rule.id,
      routeTo: rule.routeTo,
      outputsText: rule.outputsText || '',
      condition: routerNodeComparable(rule.condition),
    })),
  });
}

export function normalizeRouterNode(node: RouterNode): RouterNode {
  if (node.kind === 'leaf') return node;
  const children = node.children.map(normalizeRouterNode).filter(Boolean);
  if (node.operator === 'not') {
    return { ...node, children: children.slice(0, 1).length ? children.slice(0, 1) : [createRouterLeaf()] };
  }
  if (children.length === 0) return createRouterLeaf();
  // Preserve authored AND/OR nesting. The server accepts nonempty singleton gates,
  // and flattening them can change rule identity or create duplicate siblings.
  return { ...node, children };
}

function nodeToMatchExpression(node: RouterNode): Record<string, unknown> {
  if (node.kind === 'group') {
    // Preserve valid singleton ALL/ANY groups during serialization. Collapsing a
    // singleton here can promote its child into the parent gate and create a
    // duplicate singleton condition that the editor/server correctly rejects on
    // the next import. The draft has already been validated, so groups are safe
    // to serialize exactly as authored.
    if (node.operator === 'not') {
      return { not: nodeToMatchExpression(node.children[0]) };
    }
    return { [node.operator]: node.children.map(nodeToMatchExpression) };
  }

  switch (node.type) {
    case 'keywords_any': return { keywords_any: splitList(node.textValue) };
    case 'keywords_all': return { keywords_all: splitList(node.textValue) };
    case 'regex': return { regex: String(node.textValue ?? '') };
    case 'min_chars': return { min_chars: Number(node.numberValue) };
    case 'max_chars': return { max_chars: Number(node.numberValue) };
    case 'has_tools': return { has_tools: node.booleanValue !== false };
    case 'has_images': return { has_images: node.booleanValue !== false };
    case 'classifier': {
      const result: Record<string, unknown> = { classifier: String(node.classifierId || '') };
      if (node.label) result.label = node.label;
      if (node.minScore !== undefined) result.min_score = node.minScore;
      if (node.maxScore !== undefined) result.max_score = node.maxScore;
      return result;
    }
    case 'metadata': {
      const comparator = node.metadataComparator || 'equals';
      const metadata: Record<string, unknown> = { key: String(node.metadataKey || '') };
      if (comparator === 'exists') metadata.exists = node.booleanValue !== false;
      else if (comparator === 'any') metadata.any = splitList(node.metadataValues);
      else metadata.equals = String(node.metadataValues ?? '');
      return { metadata };
    }
  }
}

function nestedUnboundedQuantifier(pattern: string): boolean {
  // Mirror the server's load-time ReDoS safeguard: reject an unbounded
  // quantifier applied to a group that already contains an unbounded
  // quantifier. This includes wrapper groups and {m,} forms while ignoring
  // escaped metacharacters and character classes.
  const stack: Array<{ hasUnbounded: boolean }> = [];
  let previousClosedGroup = false;
  let closedGroupUnbounded = false;

  for (let index = 0; index < pattern.length; index += 1) {
    const char = pattern[index];
    if (char === '\\') {
      index += 1;
      previousClosedGroup = false;
      continue;
    }
    if (char === '[') {
      index += 1;
      if (index < pattern.length && pattern[index] === '^') index += 1;
      if (index < pattern.length && pattern[index] === ']') index += 1;
      while (index < pattern.length && pattern[index] !== ']') {
        if (pattern[index] === '\\') index += 1;
        index += 1;
      }
      previousClosedGroup = false;
      continue;
    }
    if (char === '(') {
      stack.push({ hasUnbounded: false });
      previousClosedGroup = false;
      continue;
    }
    if (char === ')') {
      closedGroupUnbounded = stack.length > 0 && stack[stack.length - 1].hasUnbounded;
      if (stack.length > 0) stack.pop();
      if (closedGroupUnbounded && stack.length > 0) stack[stack.length - 1].hasUnbounded = true;
      previousClosedGroup = true;
      continue;
    }

    let unbounded = char === '*' || char === '+';
    if (char === '{') {
      let cursor = index + 1;
      let inner = '';
      while (cursor < pattern.length && pattern[cursor] !== '}') {
        inner += pattern[cursor];
        cursor += 1;
      }
      const comma = inner.indexOf(',');
      if (comma >= 0 && comma + 1 >= inner.length) unbounded = true;
      index = cursor;
    }

    if (unbounded) {
      if (previousClosedGroup && closedGroupUnbounded) return true;
      if (stack.length > 0) stack[stack.length - 1].hasUnbounded = true;
    }
    previousClosedGroup = false;
  }
  return false;
}

/** Validation runs in a pure module, so the locale arrives as an argument.
    The identity default keeps non-UI callers on the English wording. */
export type RouterTranslate = (key: string, values?: Record<string, string | number>) => string;

const identityTranslate: RouterTranslate = (key, values) => (
  values
    ? key.replace(/\{(\w+)\}/g, (_, name: string) => String(values[name] ?? `{${name}}`))
    : key
);

function validateNode(
  node: RouterNode,
  classifiers: RouterClassifier[],
  path: string,
  depth: number,
  errors: string[],
  t: RouterTranslate = identityTranslate,
): void {
  if (depth > MAX_ROUTER_TREE_DEPTH) {
    errors.push(`${path}: ${t('nesting exceeds {max} levels.', { max: MAX_ROUTER_TREE_DEPTH })}`);
    return;
  }
  if (node.kind === 'group') {
    if (node.operator === 'not' && node.children.length !== 1) errors.push(`${path}: ${t('NOT requires exactly one condition.')}`);
    if ((node.operator === 'all' || node.operator === 'any') && node.children.length === 0) errors.push(`${path}: ${t('{gate} gate requires at least one condition.', { gate: node.operator.toUpperCase() })}`);

    const directConditions = new Set<string>();
    node.children.forEach((child, index) => {
      const identity = routerConditionIdentity(child);
      if (identity && directConditions.has(identity)) {
        errors.push(`${path}: ${t('duplicate {identity} conditions are not allowed in the same gate.', { identity: identity.replace(':', ' ') })}`);
      }
      if (identity) directConditions.add(identity);
      validateNode(child, classifiers, `${path}.${node.operator}[${index}]`, depth + 1, errors, t);
    });
    return;
  }

  const text = String(node.textValue ?? '');
  if ((node.type === 'keywords_any' || node.type === 'keywords_all') && splitList(node.textValue).length === 0) {
    errors.push(`${path}: ${t('add at least one keyword.')}`);
  }
  if (node.type === 'regex') {
    if (!text) errors.push(`${path}: ${t('regex cannot be empty.')}`);
    else {
      try { new RegExp(text); } catch { errors.push(`${path}: ${t('regex is invalid.')}`); }
      if (nestedUnboundedQuantifier(text)) errors.push(`${path}: ${t('regex contains a nested unbounded quantifier rejected by the server.')}`);
    }
  }
  if (node.type === 'min_chars' || node.type === 'max_chars') {
    const value = Number(node.numberValue);
    if (!Number.isInteger(value) || value < 0) errors.push(`${path}: ${t('UTF-8 byte bound must be a non-negative integer.')}`);
  }
  if (node.type === 'classifier') {
    const classifier = classifiers.find(item => item.id === node.classifierId);
    if (!classifier) {
      errors.push(`${path}: ${t('select a declared classifier.')}`);
      return;
    }
    const labels = classifierLabels(classifier);
    if (node.label && (labels.length === 0 || !labels.includes(node.label))) {
      errors.push(`${path}: ${t('label "{label}" is not declared by classifier "{id}".', { label: String(node.label), id: classifier.id })}`);
    }
    if (!node.label && labels.length > 0 && !classifier.defaultLabel) {
      errors.push(`${path}: ${t('select a label or configure a default label on classifier "{id}".', { id: classifier.id })}`);
    }
    if (node.minScore !== undefined && (!Number.isFinite(node.minScore) || node.minScore < 0 || node.minScore > 1)) {
      errors.push(`${path}: ${t('min score must be in [0, 1].')}`);
    }
    if (node.maxScore !== undefined && (!Number.isFinite(node.maxScore) || node.maxScore < 0 || node.maxScore > 1)) {
      errors.push(`${path}: ${t('max score must be in [0, 1].')}`);
    }
    if (node.minScore !== undefined && node.maxScore !== undefined && node.minScore > node.maxScore) {
      errors.push(`${path}: ${t('min score cannot exceed max score.')}`);
    }
  }
  if (node.type === 'metadata') {
    if (!String(node.metadataKey ?? '').length) errors.push(`${path}: ${t('metadata key is required.')}`);
    if ((node.metadataComparator || 'equals') === 'any' && splitList(node.metadataValues).length === 0) {
      errors.push(`${path}: ${t('metadata "any" requires at least one value.')}`);
    }
  }
}

export function validateRouterDraft(draft: RouterDraft, t: RouterTranslate = identityTranslate): string[] {
  const errors: string[] = [];
  const mode: RouterRoutingMode = draft.mode === 'llm' ? 'llm' : 'rules';
  if (!draft.name.trim() && !draft.modelName?.trim()) errors.push(t('Router name is required.'));
  if (draft.candidates.length === 0) errors.push(t('Select at least one candidate model.'));
  const candidateSet = new Set<string>();
  draft.candidates.forEach((candidate, index) => {
    const value = candidate;
    if (!value.length) errors.push(t('Candidate {n} is empty.', { n: index + 1 }));
    if (candidateSet.has(value)) errors.push(t('Candidate "{value}" is duplicated.', { value }));
    candidateSet.add(value);
  });
  if (!draft.defaultModel || !candidateSet.has(draft.defaultModel)) errors.push(t('Default model must be one of the selected candidates.'));

  if (mode === 'llm') {
    if (!String(draft.llmRouter?.model || '').trim()) errors.push(t('Natural-language router: model is required.'));
    if (!String(draft.llmRouter?.prompt || '').trim()) errors.push(t('Natural-language router: routing instruction is required.'));
    return errors;
  }

  const classifierIds = new Set<string>();
  draft.classifiers.forEach((classifier, index) => {
    const prefix = t('Classifier {n}', { n: index + 1 });
    if (!classifier.id.length) errors.push(`${prefix}: ${t('ID is required.')}`);
    if (classifierIds.has(classifier.id)) errors.push(`${prefix}: ${t('duplicate ID "{id}".', { id: classifier.id })}`);
    classifierIds.add(classifier.id);
    if (!classifier.model.trim()) errors.push(`${prefix}: ${t('model is required.')}`);
    if (classifier.type === 'classifier' || classifier.type === 'llm') {
      const labels = classifier.labels.map(label => label.trim()).filter(Boolean);
      if (classifier.type === 'llm' && labels.length === 0) errors.push(`${prefix}: ${t('add at least one output label.')}`);
      if (new Set(labels).size !== labels.length) errors.push(`${prefix}: ${t('labels must be unique after trimming whitespace.')}`);
      const defaultLabel = classifier.defaultLabel?.trim();
      if (defaultLabel && !labels.includes(defaultLabel)) errors.push(`${prefix}: ${t('default label must be declared in labels.')}`);
      if (classifier.type === 'llm' && !classifier.prompt.trim()) errors.push(`${prefix}: ${t('prompt is required for an LLM classifier.')}`);
    } else {
      const concepts = Object.entries(classifier.referencePhrases);
      if (concepts.length === 0) errors.push(`${prefix}: ${t('add at least one semantic concept.')}`);
      const normalizedConcepts: string[] = [];
      for (const [concept, phrases] of concepts) {
        const normalizedConcept = concept.trim();
        if (!normalizedConcept) errors.push(`${prefix}: ${t('concept names cannot be empty.')}`);
        else normalizedConcepts.push(normalizedConcept);
        if (!phrases.map(item => item.trim()).filter(Boolean).length) errors.push(`${prefix}: ${t('concept "{concept}" needs at least one phrase.', { concept })}`);
      }
      if (new Set(normalizedConcepts).size !== normalizedConcepts.length) errors.push(`${prefix}: ${t('concept names must be unique after trimming whitespace.')}`);
      const defaultLabel = classifier.defaultLabel?.trim();
      if (defaultLabel && !normalizedConcepts.includes(defaultLabel)) errors.push(`${prefix}: ${t('default label must be one of the concept names.')}`);
    }
  });

  if (draft.rules.length === 0) errors.push(t('Add at least one routing rule.'));
  const ruleIds = new Set<string>();
  draft.rules.forEach((rule, index) => {
    const prefix = t('Rule {n}', { n: index + 1 });
    if (!rule.id.trim()) errors.push(`${prefix}: ${t('ID is required.')}`);
    if (!SAFE_ROUTER_ID.test(rule.id)) errors.push(`${prefix}: ${t('ID may contain only letters, numbers, dot, underscore, and hyphen.')}`);
    if (ruleIds.has(rule.id)) errors.push(`${prefix}: ${t('duplicate ID "{id}".', { id: rule.id })}`);
    ruleIds.add(rule.id);
    if (!candidateSet.has(rule.routeTo)) errors.push(`${prefix}: ${t('route target must be a selected candidate.')}`);
    if (rule.outputsText?.trim()) {
      try {
        const parsed = JSON.parse(rule.outputsText);
        if (!isRecord(parsed)) errors.push(`${prefix}: ${t('outputs JSON must be an object.')}`);
      } catch { errors.push(`${prefix}: ${t('outputs JSON is invalid.')}`); }
    }
    validateNode(rule.condition, draft.classifiers, prefix, 0, errors, t);
  });
  return errors;
}

export function buildRouterPullRequest(draft: RouterDraft): RouterPullRequest {
  const errors = validateRouterDraft(draft);
  if (errors.length) throw new Error(errors.slice(0, 6).join(' '));

  const components = new Set(draft.candidates);
  const mode: RouterRoutingMode = draft.mode === 'llm' ? 'llm' : 'rules';
  if (mode === 'llm') {
    const routerModel = draft.llmRouter.model;
    components.add(routerModel);
    return {
      version: ROUTER_SCHEMA_VERSION,
      model_name: draft.modelName || normalizeRouterModelName(draft.name),
      recipe: ROUTER_RECIPE,
      components: [...components].filter(Boolean),
      routing: {
        candidates: [...draft.candidates],
        default_model: draft.defaultModel,
        router: {
          type: 'llm',
          model: routerModel,
          prompt: draft.llmRouter.prompt,
        },
      },
    };
  }

  draft.classifiers.forEach(classifier => components.add(classifier.model));
  const classifiers = draft.classifiers.map(classifier => {
    const result: Record<string, unknown> = {
      id: classifier.id,
      type: classifier.type,
      model: classifier.model,
      on_error: classifier.onError,
    };
    if (classifier.type === 'classifier' || classifier.type === 'llm') {
      const labels = [...new Set(classifier.labels.map(label => label.trim()).filter(Boolean))];
      if (labels.length) result.labels = labels;
      if (classifier.type === 'llm') result.prompt = classifier.prompt;
    } else {
      result.reference_phrases = Object.fromEntries(
        Object.entries(classifier.referencePhrases)
          .map(([concept, phrases]) => [concept.trim(), [...new Set(phrases.map(phrase => phrase.trim()).filter(Boolean))]])
          .filter(([concept, phrases]) => Boolean(concept) && (phrases as string[]).length > 0),
      );
    }
    const defaultLabel = classifier.defaultLabel?.trim();
    if (defaultLabel) result.default_label = defaultLabel;
    return result;
  });
  const rules = draft.rules.map(rule => {
    const result: Record<string, unknown> = {
      id: rule.id,
      match: nodeToMatchExpression(rule.condition),
      route_to: rule.routeTo,
    };
    if (rule.outputsText?.trim()) result.outputs = JSON.parse(rule.outputsText);
    return result;
  });
  const routing: RouterPullRequest['routing'] = {
    candidates: [...draft.candidates],
    default_model: draft.defaultModel,
    rules,
  };
  if (classifiers.length) routing.classifiers = classifiers;
  return {
    version: ROUTER_SCHEMA_VERSION,
    model_name: draft.modelName || normalizeRouterModelName(draft.name),
    recipe: ROUTER_RECIPE,
    components: [...components].filter(Boolean),
    routing,
  };
}

function parseMatchExpression(expr: unknown, depth = 0): RouterNode {
  if (depth > MAX_ROUTER_TREE_DEPTH) throw new Error(`Rule match nesting exceeds ${MAX_ROUTER_TREE_DEPTH} levels.`);
  if (!isRecord(expr)) throw new Error('Rule match must be an object.');

  const logicalKeys = (['all', 'any', 'not'] as const).filter(key => key in expr);
  if (logicalKeys.length > 1) {
    throw new Error('Rule match must contain only one logical operator.');
  }
  if (logicalKeys.length === 1) {
    if (Object.keys(expr).length !== 1) {
      throw new Error('Rule match cannot mix logical operators with leaf conditions.');
    }
    const logicalKey = logicalKeys[0];
    if (logicalKey === 'not') {
      if (!isRecord(expr.not)) throw new Error('Rule match "not" must be an object.');
      return { id: createRouterNodeId('group'), kind: 'group', operator: 'not', children: [parseMatchExpression(expr.not, depth + 1)] };
    }
    const rawChildren = expr[logicalKey];
    if (!Array.isArray(rawChildren) || rawChildren.length === 0) {
      throw new Error(`Rule match "${logicalKey}" must be a non-empty array.`);
    }
    return {
      id: createRouterNodeId('group'),
      kind: 'group',
      operator: logicalKey,
      children: rawChildren.map(child => parseMatchExpression(child, depth + 1)),
    };
  }

  const children: RouterNode[] = [];
  const consumed = new Set<string>();

  const parseStringArray = (key: 'keywords_any' | 'keywords_all'): string[] => {
    const value = expr[key];
    if (!Array.isArray(value) || value.length === 0) {
      throw new Error(`Rule match "${key}" must be a non-empty array.`);
    }
    if (value.some(item => typeof item !== 'string' || item.length === 0)) {
      throw new Error(`Rule match "${key}" items must be non-empty strings.`);
    }
    if ((value as string[]).some(item => item !== item.trim())) {
      throw new Error(`Rule match "${key}" items cannot have leading or trailing whitespace in the Lemonade App.`);
    }
    return value as string[];
  };

  if ('keywords_any' in expr) {
    children.push({ ...createRouterLeaf('keywords_any'), textValue: parseStringArray('keywords_any').join('\n') });
    consumed.add('keywords_any');
  }
  if ('keywords_all' in expr) {
    children.push({ ...createRouterLeaf('keywords_all'), textValue: parseStringArray('keywords_all').join('\n') });
    consumed.add('keywords_all');
  }
  if ('regex' in expr) {
    if (typeof expr.regex !== 'string' || !expr.regex.length) throw new Error('Rule match "regex" must be a non-empty string.');
    children.push({ ...createRouterLeaf('regex'), textValue: expr.regex });
    consumed.add('regex');
  }
  if ('min_chars' in expr) {
    if (typeof expr.min_chars !== 'number' || !Number.isInteger(expr.min_chars) || expr.min_chars < 0) throw new Error('Rule match "min_chars" must be a non-negative integer.');
    children.push({ ...createRouterLeaf('min_chars'), numberValue: expr.min_chars });
    consumed.add('min_chars');
  }
  if ('max_chars' in expr) {
    if (typeof expr.max_chars !== 'number' || !Number.isInteger(expr.max_chars) || expr.max_chars < 0) throw new Error('Rule match "max_chars" must be a non-negative integer.');
    children.push({ ...createRouterLeaf('max_chars'), numberValue: expr.max_chars });
    consumed.add('max_chars');
  }
  if ('has_tools' in expr) {
    if (typeof expr.has_tools !== 'boolean') throw new Error('Rule match "has_tools" must be a boolean.');
    children.push({ ...createRouterLeaf('has_tools'), booleanValue: expr.has_tools });
    consumed.add('has_tools');
  }
  if ('has_images' in expr) {
    if (typeof expr.has_images !== 'boolean') throw new Error('Rule match "has_images" must be a boolean.');
    children.push({ ...createRouterLeaf('has_images'), booleanValue: expr.has_images });
    consumed.add('has_images');
  }
  if ('classifier' in expr) {
    if (typeof expr.classifier !== 'string' || !expr.classifier.length) throw new Error('Rule match "classifier" must be a non-empty string.');
    if ('label' in expr && (typeof expr.label !== 'string' || !expr.label.length)) throw new Error('Rule match "label" must be a non-empty string.');
    if ('min_score' in expr && typeof expr.min_score !== 'number') throw new Error('Rule match "min_score" must be a number.');
    if ('max_score' in expr && typeof expr.max_score !== 'number') throw new Error('Rule match "max_score" must be a number.');
    children.push({
      ...createRouterLeaf('classifier'),
      classifierId: expr.classifier,
      label: typeof expr.label === 'string' ? expr.label : undefined,
      minScore: typeof expr.min_score === 'number' ? expr.min_score : undefined,
      maxScore: typeof expr.max_score === 'number' ? expr.max_score : undefined,
    });
    consumed.add('classifier');
    if ('label' in expr) consumed.add('label');
    if ('min_score' in expr) consumed.add('min_score');
    if ('max_score' in expr) consumed.add('max_score');
  } else if ('label' in expr || 'min_score' in expr || 'max_score' in expr) {
    throw new Error('Rule match classifier label/score fields require a "classifier" condition.');
  }
  if ('metadata' in expr) {
    if (!isRecord(expr.metadata)) throw new Error('Rule match "metadata" must be an object.');
    const metadata = expr.metadata;
    const allowedMetadataKeys = new Set(['key', 'equals', 'any', 'exists']);
    const unsupportedMetadata = Object.keys(metadata).filter(key => !allowedMetadataKeys.has(key));
    if (unsupportedMetadata.length > 0) {
      throw new Error(`Unsupported metadata field${unsupportedMetadata.length > 1 ? 's' : ''}: ${unsupportedMetadata.join(', ')}.`);
    }
    if (typeof metadata.key !== 'string' || !metadata.key.length) {
      throw new Error('Rule match metadata requires a non-empty string "key".');
    }
    const comparators = (['equals', 'any', 'exists'] as const).filter(key => key in metadata);
    if (comparators.length !== 1) {
      throw new Error('Rule match metadata requires exactly one comparator: equals, any, or exists.');
    }
    const comparator = comparators[0];
    if (comparator === 'equals' && typeof metadata.equals !== 'string') {
      throw new Error('Rule match metadata "equals" must be a string.');
    }
    if (comparator === 'any') {
      if (!Array.isArray(metadata.any) || metadata.any.length === 0) {
        throw new Error('Rule match metadata "any" must be a non-empty array.');
      }
      if (metadata.any.some(item => typeof item !== 'string' || item.length === 0)) {
        throw new Error('Rule match metadata "any" items must be non-empty strings.');
      }
      if ((metadata.any as string[]).some(item => item !== item.trim())) {
        throw new Error('Rule match metadata "any" items cannot have leading or trailing whitespace in the Lemonade App.');
      }
    }
    if (comparator === 'exists' && typeof metadata.exists !== 'boolean') {
      throw new Error('Rule match metadata "exists" must be a boolean.');
    }
    children.push({
      ...createRouterLeaf('metadata'),
      metadataKey: metadata.key,
      metadataComparator: comparator,
      metadataValues: comparator === 'any'
        ? (metadata.any as string[]).join('\n')
        : comparator === 'equals' ? metadata.equals as string : '',
      booleanValue: comparator === 'exists' ? metadata.exists as boolean : undefined,
    });
    consumed.add('metadata');
  }

  const unsupported = Object.keys(expr).filter(key => !consumed.has(key));
  if (unsupported.length > 0) {
    throw new Error(`Unsupported rule condition field${unsupported.length > 1 ? 's' : ''}: ${unsupported.join(', ')}.`);
  }
  if (children.length === 0) throw new Error('Unsupported or empty rule condition.');
  if (children.length === 1) return children[0];
  return { id: createRouterNodeId('group'), kind: 'group', operator: 'all', children };
}

function rejectUnknownKeys(value: Record<string, unknown>, allowed: readonly string[], context: string): void {
  const allowedSet = new Set(allowed);
  const unknown = Object.keys(value).filter(key => !allowedSet.has(key));
  if (unknown.length) {
    throw new Error(`${context} contains unsupported field${unknown.length > 1 ? 's' : ''}: ${unknown.join(', ')}.`);
  }
}

function requireString(value: unknown, context: string): string {
  if (typeof value !== 'string' || value.length === 0) throw new Error(`${context} must be a non-empty string.`);
  return value;
}

function requireStringArray(value: unknown, context: string, allowEmpty = false): string[] {
  if (!Array.isArray(value) || (!allowEmpty && value.length === 0)) {
    throw new Error(`${context} must be ${allowEmpty ? 'an array' : 'a non-empty array'}.`);
  }
  if (value.some(item => typeof item !== 'string' || item.length === 0)) {
    throw new Error(`${context} items must be non-empty strings.`);
  }
  return value as string[];
}

function parseClassifier(value: unknown, index: number): RouterClassifier {
  if (!isRecord(value)) throw new Error(`Classifier ${index + 1} must be an object.`);
  rejectUnknownKeys(value, ['id', 'type', 'model', 'prompt', 'labels', 'default_label', 'reference_phrases', 'on_error'], `Classifier ${index + 1}`);
  const id = requireString(value.id, `Classifier ${index + 1} ID`);
  const type = requireString(value.type, `Classifier ${index + 1} type`);
  if (type !== 'classifier' && type !== 'semantic_similarity' && type !== 'llm') {
    throw new Error(`Unsupported classifier type "${type}". The Lemonade App can safely edit classifier, semantic_similarity, and llm classifiers only.`);
  }
  const model = requireString(value.model, `Classifier ${index + 1} model`);
  if ('on_error' in value && value.on_error !== 'match_true' && value.on_error !== 'match_false') {
    throw new Error(`Classifier ${index + 1} on_error must be "match_true" or "match_false".`);
  }

  const referencePhrases: Record<string, string[]> = {};
  if (type === 'semantic_similarity') {
    if ('labels' in value) throw new Error(`Classifier ${index + 1}: semantic_similarity cannot contain labels.`);
    if ('prompt' in value) throw new Error(`Classifier ${index + 1}: semantic_similarity prompt is not editable in the Lemonade App.`);
    if (!isRecord(value.reference_phrases) || Object.keys(value.reference_phrases).length === 0) {
      throw new Error(`Classifier ${index + 1}: semantic_similarity requires non-empty reference_phrases.`);
    }
    for (const [label, phrases] of Object.entries(value.reference_phrases)) {
      if (!label.length) throw new Error(`Classifier ${index + 1}: semantic concept names cannot be empty.`);
      if (label !== label.trim()) throw new Error(`Classifier ${index + 1}: semantic concept names cannot have leading or trailing whitespace in the Lemonade App.`);
      const parsedPhrases = requireStringArray(phrases, `Classifier ${index + 1} concept "${label}"`);
      if (parsedPhrases.some(phrase => phrase !== phrase.trim())) {
        throw new Error(`Classifier ${index + 1} concept "${label}" phrases cannot have leading or trailing whitespace in the Lemonade App.`);
      }
      referencePhrases[label] = parsedPhrases;
    }
  } else {
    if ('reference_phrases' in value) throw new Error(`Classifier ${index + 1}: ${type} reference_phrases are not editable in the Lemonade App.`);
    if (type === 'classifier' && 'prompt' in value) {
      throw new Error(`Classifier ${index + 1}: prompt on a classifier would be lost by the Lemonade App; import is rejected to avoid a lossy save.`);
    }
  }

  const labels = 'labels' in value ? requireStringArray(value.labels, `Classifier ${index + 1} labels`, type === 'classifier') : [];
  if (labels.some(label => label !== label.trim())) {
    throw new Error(`Classifier ${index + 1} labels cannot have leading or trailing whitespace in the Lemonade App.`);
  }
  if (type === 'llm' && labels.length === 0) throw new Error(`Classifier ${index + 1}: LLM classifiers require at least one label.`);
  const prompt = type === 'llm' ? requireString(value.prompt, `Classifier ${index + 1} prompt`) : '';
  const defaultLabel = typeof value.default_label === 'string' ? value.default_label : undefined;
  if ('default_label' in value && !defaultLabel) throw new Error(`Classifier ${index + 1} default_label must be a non-empty string.`);
  if (defaultLabel && defaultLabel !== defaultLabel.trim()) {
    throw new Error(`Classifier ${index + 1} default_label cannot have leading or trailing whitespace in the Lemonade App.`);
  }

  return {
    id,
    type,
    model,
    prompt,
    labels,
    defaultLabel,
    referencePhrases,
    onError: value.on_error === 'match_true' ? 'match_true' : 'match_false',
  };
}

export function parseRouterPayload(payload: unknown): RouterDraft {
  const root = isRecord(payload) ? payload : null;
  if (!root) throw new Error('Router JSON must be an object.');
  rejectUnknownKeys(root, ['version', 'model_name', 'recipe', 'components', 'models', 'routing', 'do_not_upgrade'], 'Router JSON');
  if ('do_not_upgrade' in root && typeof root.do_not_upgrade !== 'boolean') throw new Error('Router do_not_upgrade must be a boolean.');
  if (root.recipe !== ROUTER_RECIPE) throw new Error(`Expected recipe "${ROUTER_RECIPE}".`);
  if (root.version !== ROUTER_SCHEMA_VERSION) throw new Error(`Only router schema version ${ROUTER_SCHEMA_VERSION} as a string is supported.`);
  if ('model_name' in root && typeof root.model_name !== 'string') throw new Error('Router model_name must be a string.');
  if ('models' in root) {
    if (!Array.isArray(root.models)) throw new Error('Router models must be an array when present.');
    if (root.models.length > 0) throw new Error('Embedded models are not editable in the Lemonade App; import is rejected to avoid a lossy save.');
  }
  const declaredComponents = 'components' in root
    ? requireStringArray(root.components, 'Router components')
    : [];

  const routing = isRecord(root.routing) ? root.routing : null;
  if (!routing) throw new Error('Router JSON is missing routing.');
  rejectUnknownKeys(routing, ['candidates', 'default_model', 'router', 'classifiers', 'rules'], 'Routing block');
  const candidates = requireStringArray(routing.candidates, 'routing.candidates');
  const defaultModel = requireString(routing.default_model, 'routing.default_model');

  if ('router' in routing && !isRecord(routing.router)) {
    throw new Error('Natural-language router must be an object.');
  }
  const routerSpec = isRecord(routing.router) ? routing.router : null;
  if (routerSpec) {
    rejectUnknownKeys(routerSpec, ['type', 'model', 'prompt'], 'Natural-language router');
    if ('rules' in routing || 'classifiers' in routing) {
      throw new Error('Natural-language routing cannot be combined with rules or classifiers.');
    }
    if (routerSpec.type !== 'llm') throw new Error('Natural-language router type must be "llm".');
  }

  if (!routerSpec && !Array.isArray(routing.rules)) throw new Error('routing.rules must be an array.');
  if (!routerSpec && 'classifiers' in routing && !Array.isArray(routing.classifiers)) throw new Error('routing.classifiers must be an array.');
  const classifiers = routerSpec
    ? []
    : (Array.isArray(routing.classifiers) ? routing.classifiers : []).map(parseClassifier);
  const rulesRaw = routerSpec ? [] : routing.rules as unknown[];
  const rules = rulesRaw.map((item, index): RouterRule => {
    if (!isRecord(item)) throw new Error(`Rule ${index + 1} must be an object.`);
    rejectUnknownKeys(item, ['id', 'match', 'route_to', 'outputs'], `Rule ${index + 1}`);
    const id = requireString(item.id, `Rule ${index + 1} ID`);
    const routeTo = requireString(item.route_to, `Rule ${index + 1} route_to`);
    if (!('match' in item)) throw new Error(`Rule ${index + 1} is missing match.`);
    if ('outputs' in item && !isRecord(item.outputs)) throw new Error(`Rule ${index + 1} outputs must be an object.`);
    return {
      id,
      routeTo,
      condition: parseMatchExpression(item.match),
      outputsText: isRecord(item.outputs) ? JSON.stringify(item.outputs, null, 2) : '',
    };
  });

  const modelName = typeof root.model_name === 'string' ? root.model_name : undefined;
  const llmRouter = routerSpec
    ? {
        model: requireString(routerSpec.model, 'Natural-language router model'),
        prompt: requireString(routerSpec.prompt, 'Natural-language router prompt'),
      }
    : { model: '', prompt: '' };
  const draft: RouterDraft = {
    modelName,
    name: routerDisplayName(modelName || 'router'),
    candidates,
    defaultModel,
    mode: routerSpec ? 'llm' : 'rules',
    llmRouter,
    classifiers,
    rules: routerSpec ? [createRouterRule(0, defaultModel)] : rules,
  };
  const errors = validateRouterDraft(draft);
  if (errors.length) throw new Error(errors.slice(0, 6).join(' '));

  if (declaredComponents.length > 0) {
    const expected = new Set<string>(draft.candidates);
    if (draft.mode === 'llm') expected.add(draft.llmRouter.model);
    else draft.classifiers.forEach(classifier => expected.add(classifier.model));
    const declared = new Set(declaredComponents);
    const extra = [...declared].filter(component => !expected.has(component));
    const missing = [...expected].filter(component => !declared.has(component));
    if (extra.length || missing.length) {
      throw new Error(`Router components do not match editable routing dependencies${extra.length ? `; extra: ${extra.join(', ')}` : ''}${missing.length ? `; missing: ${missing.join(', ')}` : ''}.`);
    }
  }
  return draft;
}

// Only server model objects carry `object: "model"`; collection manifest entries do not.
function mirrorsRegisteredComponents(embedded: unknown, components: unknown[]): boolean {
  if (!Array.isArray(embedded)) return false;
  const declared = new Set(components.filter((name): name is string => typeof name === 'string'));
  return embedded.every(entry => isRecord(entry)
    && entry.object === 'model'
    && typeof entry.id === 'string'
    && declared.has(entry.id));
}

function policyModelReferences(routing: unknown): Set<string> {
  const names = new Set<string>();
  if (!isRecord(routing)) return names;
  if (Array.isArray(routing.candidates)) {
    routing.candidates.forEach(name => { if (typeof name === 'string') names.add(name); });
  }
  if (Array.isArray(routing.classifiers)) {
    routing.classifiers.forEach(classifier => {
      if (isRecord(classifier) && typeof classifier.model === 'string') names.add(classifier.model);
    });
  }
  if (isRecord(routing.router) && typeof routing.router.model === 'string') names.add(routing.router.model);
  return names;
}

function reconcileUnregisteredUserComponents(components: unknown[], embedded: unknown, routing: unknown): unknown[] {
  const registered = new Set(Array.isArray(embedded)
    ? embedded.filter(isRecord).map(entry => entry.id).filter((id): id is string => typeof id === 'string')
    : []);
  const referenced = policyModelReferences(routing);
  return components.map(component => {
    if (typeof component !== 'string' || !component.startsWith('user.') || registered.has(component)) return component;
    const bare = component.slice('user.'.length);
    return referenced.has(bare) && !components.includes(bare) ? bare : component;
  });
}

export function routerDraftFromModelInfo(model: ModelInfo): RouterDraft {
  const payload: Record<string, unknown> = {
    version: (model as any).version ?? ROUTER_SCHEMA_VERSION,
    model_name: String((model as any).model_name || model.name || model.id || ''),
    recipe: String((model as any).recipe || ''),
    components: [],
    routing: (model as any).routing,
  };
  const embedded = (model as any).models;
  if (Array.isArray((model as any).components)) {
    payload.components = reconcileUnregisteredUserComponents((model as any).components, embedded, payload.routing);
  }
  // The server echoes every registered component's model object in `models`. Those
  // definitions already live on the server, so a save that references them by name
  // loses nothing. Anything else is kept so the strict round-trip guard still rejects it.
  if (embedded !== undefined && !mirrorsRegisteredComponents(embedded, payload.components as unknown[])) {
    payload.models = embedded;
  }
  return parseRouterPayload(payload);
}
