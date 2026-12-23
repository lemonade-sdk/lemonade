# Routing engine schemas (Lemonade Router)

Frozen JSON Schemas for the generic routing engine. The engine does **pure model
selection** (boolean rules over classifiers, first-match-wins, fail-open to
`default_model`); trust-specific concerns (verdicts, block, audit, consent) are
layered on top via the `outputs` pass-through bag, request `metadata`, and the
decision `trace` — never in the engine.

| Schema | Describes |
|--------|-----------|
| `route_policy.schema.json` | The `routing` block embedded in a `collection.router` collection JSON. Invoked like `collection.omni`: point the OpenAI `model` field at the collection name. |
| `request.schema.json` | The request-side extension fields on the OpenAI chat body: `metadata` (string-valued routing inputs) and the optional `route_trace`. Validates only those fields (`additionalProperties: true`); no `version` (rides on the stock OpenAI request). |
| `decision.schema.json` | The `x_lemonade_route` decision object attached additively to the chat response. |

`route_policy.schema.json` is generated. Do not edit it by hand. Each classifier
type and each condition family holds its own part of the schema, next to its
code in `src/cpp/server/routing/`; `routing/policy_schema.cpp` holds the rest.
After a change there, build and run `test_routing_policy_schema --write`, then
`python test/test_schema_lock.py --update`. `RoutingPolicySchemaTest` fails when
the committed file and the generated text differ.

## Versioning

Both schemas carry a **required** root `version` field — these files define
version `"1"`. It is required (not optional) because the format is greenfield:
declaring it from the first policy avoids a breaking "add it later" migration and
lets a server branch cleanly on shape instead of guessing when the field is
absent. A server validates a document against the schema matching its major
version and rejects an unknown major with a clear message rather than a confusing
per-key error. The policy `version` is author-declared; the decision `version` is
always emitted by the engine.

Evolution rule:
- **Additive, backward-compatible data** (new keys in the open `outputs` bag or
  request `metadata`) needs no version bump — those seams are unconstrained.
- **New vocabulary** (a new condition op, classifier `type`, or decision field)
  is a deliberate schema edit; a compatible addition stays within major `1`, a
  breaking change ships a new major and a new schema file.

## Compatibility & frozen semantics

**Hard rule: a future server must never break a policy authored against an
earlier major.** This holds structurally — old policies keep validating against a
newer (superset) schema, and `additionalProperties: false` only constrains the
forward direction (an old server rejecting a *newer* policy), which `version`
handles cleanly.

Two operating principles keep it true:

1. **Never redefine a shipped field — only add.** A v1 field's meaning is
   immutable. New behavior arrives as a *new* field / op / classifier `type`
   (which old policies don't use), never as a reinterpretation of an existing
   one. The `classifier.type` enum already reserves future preset names for this
   reason.
2. **Never delete or edit a shipped major's schema + parser.** Evolution is
   additive: ship `vN+1` schemas and per-major load-time shims that upgrade older
   documents to the latest internal form; retain every prior major's schema so
   its policies still validate and route.

These are enforced mechanically, not just by convention:

- `schema-lock.json` + `test/test_schema_lock.py` pin a canonical hash of each
  schema. A **released** major is immutable — any change fails CI (ship a new
  major instead). An **unreleased** major may change, but only with a refreshed
  lock in the same diff (`python test/test_schema_lock.py --update`), so every
  schema edit is a visible, reviewed change rather than silent drift. (v1 stays
  `released: false` through implementation — the design is signed off, but the
  schema can still be refined with a reviewed lock refresh until the engine
  ships. Flip to `true` at product release, when real policies exist in the wild
  and immutability actually protects users.)
- `test/test_routing_fixtures.py` keeps the schemas self-valid and the example
  fixtures conformant.
- A committed conformance corpus (golden policy → expected `Decision`) under
  `test/conformance/routing/<schema_major>/` guards *behavioral* stability: a
  runner replays each case through the real engine and asserts the emitted
  `Decision` equals the recorded one, field for field. It holds the engine to the
  expectations committed alongside it; making those expectations immutable across
  versions needs the corpus freeze, which is still follow-up work. See that
  directory's `README.md`.

Lemonade executes a policy identically regardless of version — the only behavioral
drift for model-backed classifiers (semantic_similarity / classifier / llm) comes
from the **backend engine or the model**, not from lemonade. To keep that drift
from silently flipping a route, the engine-owned semantics below are **frozen for
v1** (pinned in the schema field descriptions):

| Semantic | Frozen v1 definition |
|----------|----------------------|
| `keywords_any` / `keywords_all` | case-insensitive **substring** over input text (case-insensitivity is an **ASCII-only fold**, locale-independent); each array is non-empty with non-empty items |
| `regex` | **ECMAScript** dialect (`std::regex`), case-sensitive; pattern must be non-empty; patterns with a nested unbounded quantifier (`(X+)+` — catastrophic backtracking) are rejected at policy load |
| `min_score` / `max_score` | **inclusive** band (`>=` / `<=`); default `min_score: 0.5` when neither bound is given |
| `min_chars` / `max_chars` | input length in **UTF-8 bytes** (not code points) |
| `min_total_chars` / `max_total_chars` | length of **all text content in the request** in **UTF-8 bytes** — chat `messages` summed over every role, a legacy `prompt` (equal to `chars`), or a Responses `input` array summed over all items; non-text parts contribute nothing |
| `min_turns` / `max_turns` | conversation depth: count of `role:"user"` turns in `messages`/`input`; harness-agnostic (pure message count) |
| `metadata` | reads a request `metadata` key; **case-sensitive** comparison, value decoded into a comma-split, trimmed **token set** (`equals` raw exact / `any` set-intersection / `exists` presence). `gte`/`lte` parse the value as a number instead. A missing, empty, or **whitespace-only** value counts as absent (matches only `exists:false`, and never satisfies `gte`/`lte`); a non-numeric value likewise never satisfies `gte`/`lte` |
| multi-key leaf object | interpreted as implicit **`all`**; e.g. `{"keywords_any":[...],"max_chars":1000}` means both leaves must match |
| `on_error` (omitted) | default **`match_false`** (fail-open) |
| `on_truncation` (omitted) | default **`score`**. A score computed from input the backend cut to fit its token window is a *success*, so `on_error` never sees it. `fail` turns the cut into an evaluation failure, and `on_error` then applies. Accepted on the model-backed types, `classifier` and `zero_shot`; both read a token window they can overflow. Registration also refuses it on a `classifier` whose model is a chat LLM, which reports no cut. Under `fail`, a backend that does not report cuts (ort-server before 0.4.0) also fails. The trace's `truncated` is `true`, `false`, or absent for unknown. |
| `routing.router` desugaring | `type: "llm"` expands to one `llm` classifier + identity rules; `type: "cost_select"` expands to one `cost` classifier + identity rules. Both are deterministic and behavior-equivalent across versions |
| `cost` classifier tie-break / no-data fallback | ties resolve to the first-listed candidate; if no candidate has usable cost data, the classifier reports no winning label (not the `on_error` path) and the engine falls through to `default_model`. "Tie" is bit-exact IEEE equality on the summed score, not an epsilon compare — `0.1+0.2` and `0.15+0.15` are not a tie, so two prices an author considers equal resolve by their floating-point sum, not necessarily by listing order |

**Exception: the `cost` classifier's ranking *metric* is not frozen.** Unlike
every semantic above (including its own tie-break and no-data fallback, which
are), `cost_input_per_million + cost_output_per_million` — with an explicit
`cost_tier: "free"` short-circuiting to the cheapest score regardless of
per-million fields — is provisional: the planned token-weighted ranking
follow-up is expected to change it without a major-version bump. A candidate
resolving neither `cost_tier: "free"` nor both per-million fields, or a
negative/NaN/non-finite/overflowing price, is unranked (treated as no data)
under the current metric.

Anything fancier (token/BM25 keyword matching, a different regex engine,
token-based length) ships as a new, separately named op — never by changing one
of the above.

## Authoring levels (example fixtures)

Lean local-form examples — `components` reference already-registered models by
name; the full `models[]` manifest is only needed for Hugging Face
redistribution. Fixtures live in `test/cpp/fixtures/routing/`:

| Fixture | Level | Mechanism |
|---------|-------|-----------|
| `l0a_llm_router.json` | L0(a) | `routing.router` LLM-as-router (desugars to one `llm` classifier + identity rules) |
| `l0b_cost_select.json` | L0(b) | `routing.router` cost-as-router (desugars to one `cost` classifier + identity rules; see "Cost reporting" below) |
| `l1_keywords.json` | L1 | Deterministic `keywords_any` / `regex` / `min_chars` |
| `l1_metadata.json` | L1 | Deterministic `metadata` match on caller-supplied routing inputs (`task_class` / `consent`) |
| `l2_semantic.json` | L2 | `semantic_similarity` classifier (embeddings + cosine) |
| `l3_classifier.json` | L3 | Model-backed `classifier` (PII / jailbreak) |
| `decision_example.json` | — | A `Decision` + `trace` |

Levels **compose** — one policy may mix a router, classifiers, and deterministic
conditions across its rules.

## Cost reporting (`outputs.estimated_cost`)

After the engine resolves `route_to` (matched rule or `default_model`), it looks
up cost metadata for that candidate via `CostServices` and, when any field is
present, merges it into the decision as `outputs.estimated_cost`:

```json
"estimated_cost": {
  "cost_tier": "medium",
  "cost_input_per_million": 3.0,
  "cost_output_per_million": 15.0,
  "latency_ms_hint": 40.0
}
```

All keys are optional. This is **illustrative, not a billing figure** — the same
caveat as the per-million fields on `/v1/models`.

**Where the numbers come from**

| Field | Source |
|-------|--------|
| `cost_input_per_million` / `cost_output_per_million` | Typed `ModelInfo` fields when `>= 0` (cloud auto-discovery already populates these); otherwise the same keys in `ModelInfo::extras` for hand-authored entries |
| `cost_tier` | `extras` only (`"free"` \| `"low"` \| `"medium"` \| `"high"`) |
| `latency_ms_hint` | `extras` only (the author's estimate, in milliseconds) |

A user model carries these fields on its own entry: pass e.g.
`"cost_tier": "free"` or `"cost_input_per_million": 3.0` to `/v1/pull`, or
write them in `user_models.json`, which is read at startup. Built-in models
in `server_models.json` carry none.

**Phase B — automated cheapest-candidate selection.** `routing.router.type:
"cost_select"` (see the levels table above and `l0b_cost_select.json`) picks
route_to automatically: it desugars into a deterministic `cost` classifier that
ranks every candidate by the same `cost_input_per_million +
cost_output_per_million` sum shown above — or `cost_tier: "free"` as an
outright cheapest, so a free local model can actually win the ranking — and
routes to the cheapest. The chosen candidate's own cost is still reported via
`outputs.estimated_cost` exactly as for any other route_to — Phase A's
reporting and Phase B's selection compose, they don't replace each other. The
tie-break (first-listed candidate wins) and the no-data fallback (falls
through to `default_model`) are frozen v1 behavior alongside the other
semantics in the table above; the ranking metric itself is provisional (see
the exception noted under that table) pending the token-weighted ranking
follow-up.

Phase C (spend/budget tracking) remains deferred.

## Contract surface

The C++ types/interfaces these schemas back live in
`src/cpp/include/lemon/routing_policy.h`. Validation:

- **Schema validation** — `python test/test_routing_fixtures.py` (uses `jsonschema`).
- **Contract / cross-field invariants** — `test/cpp/test_routing_policy_contract.cpp`
  (CTest target `RoutingPolicyContractTest`): default_model and every
  `route_to` must be a candidate; classifier condition refs must resolve.
- **Behavioral back-compat** — `test/cpp/test_routing_conformance_corpus.cpp`
  (CTest target `RoutingConformanceCorpusTest`): replays the golden corpus under
  `test/conformance/routing/` and asserts each emitted `Decision` equals its
  recorded expectation. Deterministic cases only today — model-backed
  classifiers (`llm`, `cost`, `semantic_similarity`, `classifier`) have no
  stub-injection harness yet, so `l0a_router`, `l0b_cost_router`, `l2_semantic`,
  and `l3_classifier` corpus groups all remain unadded; see
  `test/conformance/routing/README.md`.
- **`llm` / `cost` router classifiers** — `test/cpp/test_routing_policy_llm_router.cpp`
  and `test/cpp/test_routing_policy_cost_router.cpp` (CTest targets
  `RoutingPolicyLlmRouterTest` / `RoutingPolicyCostRouterTest`): classifier-level,
  parser-desugar-level, and end-to-end coverage against a fake
  `ClassifierServices` / `CostServices`.
