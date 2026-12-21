# Router Policies (`collection.router`)

The Lemonade **Router** selects a model per request from a policy you author. The
policy is a `collection.router` collection (a sibling of `collection.omni`).
Pointing the OpenAI `model` field at the collection's name triggers the routing
engine — there is no `/v1/route` endpoint and no `"auto"` model. Rules are
evaluated top-to-bottom, **first match wins**, and any request that matches
nothing **falls open** to `default_model`.

The engine does pure model selection and emits a decision trace. It contains no
policy-domain logic (no "PII", no "block"); anything domain-specific is expressed
on top via each rule's `outputs` pass-through bag and the request `metadata`.

## Policy shape

```json
{
  "version": "1",
  "model_name": "user.My-Router",
  "recipe": "collection.router",
  "components": ["Small-GGUF", "Big-GGUF"],
  "routing": {
    "candidates": ["Small-GGUF", "Big-GGUF"],
    "default_model": "Small-GGUF",
    "rules": [
      {
        "id": "sensitive-stays-local",
        "match": { "metadata": { "key": "consent", "equals": "denied" } },
        "route_to": "Small-GGUF",
        "outputs": { "reason": "privacy" }
      },
      {
        "id": "coding-or-long-to-big",
        "match": {
          "any": [
            { "keywords_any": ["def ", "function", "stack trace"] },
            { "min_chars": 4000 }
          ]
        },
        "route_to": "Big-GGUF"
      }
    ]
  }
}
```

| Field | Required | Notes |
|-------|----------|-------|
| `version` | yes | Must be `"1"`. |
| `recipe` | yes | Must be `"collection.router"`. |
| `components` | yes | Registered model names this policy may use. Each must already be pulled/registered (or a cloud model that has been discovered — see below). |
| `routing.candidates` | yes | The models the router may pick. Each is a `components` member. |
| `routing.default_model` | yes | Fallback when no rule matches. Must be one of `candidates`. |
| `routing.rules` | yes* | Ordered; first match wins. (*a policy provides **either** `routing.rules` **or** a `routing.router` block — see [LLM-as-router](#llm-as-router-routingrouter).) |
| `routing.classifiers` | no | Model-backed classifier definitions referenced by `classifier` / `semantic_similarity` conditions. |

A **rule** is `{ id, match, route_to, outputs? }`. `route_to` must be one of
`candidates`. `outputs` is an arbitrary object copied verbatim into the decision
(the engine never interprets it).

## Conditions

A `match` is a match-expression. Combine with the logical operators `any` (OR),
`all` (AND), and `not`; a leaf object with several keys is an implicit `all`.
The order in which the keys of such a leaf are evaluated is not specified, so
its entries in the decision trace may change between versions. The children of
an explicit `all` or `any` run in list order.

**Deterministic (no model needed):**

| Condition | Meaning |
|-----------|---------|
| `keywords_any` / `keywords_all` | Case-insensitive substring match over the input. |
| `regex` | ECMAScript regex over the input. |
| `min_chars` / `max_chars` | Input length in UTF-8 bytes. |
| `min_total_chars` / `max_total_chars` | Length of **all** text in the request, in UTF-8 bytes. |
| `min_turns` / `max_turns` | Conversation depth (**whole-conversation scope**, like `total_chars` — not just the latest turn like `chars`) — count of `role:"user"` turns in `messages`/`input`. |
| `has_tools` / `has_images` | Boolean - request carries a non-empty `tools` array / image content parts. |
| `metadata` | `{ key, equals \| any \| exists \| gte \| lte }` over the request's OpenAI `metadata`. `gte`/`lte` parse the value as a number — useful for a harness-precomputed signal like a tool-error streak (see [trajectory-signal routing](#trajectory-signal-routing) below). |

The text conditions above - `keywords_any` / `keywords_all`, `regex`, and the
`chars` pair - see only the **routing input**: the last user message (or the
`prompt` / `input` text). `total_chars` instead sums every text part the
request carries - all roles of a chat `messages` array, all items of a
Responses `input` array - so a rule can select on conversation size rather
than the size of the latest turn:

```json
{ "id": "long-conversation", "match": { "min_total_chars": 60000 }, "route_to": "cloud-model" }
```

That rule fires on a long history even when the final message is `"go on"`,
which `min_chars` would see as 5 bytes. Bounds are inclusive and counted in
bytes; images and audio contribute nothing. Sizing a bound against a context
window, estimate ~4 bytes per token.

**Model-backed:**

| Type | Meaning |
|------|---------|
| `semantic_similarity` | Cosine similarity of the input against labelled `reference_phrases`, via an embedding model. |
| `classifier` | A `{label: score}` classifier — an encoder model via the `onnxruntime` backend (`/v1/classify`), or any model as an LLM-as-classifier via chat. |
| `zero_shot` | Scores the input against the `labels` **you** declare, sent with each request. Supports two kinds of zero-shot model: an LFM2 prompt router that reads the labels and the text together in a single pass, on the `onnxruntime` backend, and a llama.cpp decision model (`systemone` label). No LLM fallback. |
| `systemone` | One typed question (`choice`, `noul`, or `score`) with your own instructions, answered by a llama.cpp decision model through `/v1/systemone`. Its labels are the question's options. |
| `llm` | An LLM picks exactly one of the declared `labels` for the request (with a rationale); the chosen label scores `1.0`, the rest `0`. You supply the `model` and a `prompt` describing when to choose each label. |
| `cost` | Deterministic, no model needed despite living in this table: ranks the declared `labels` by cost (`cost_input_per_million + cost_output_per_million`) and reports the cheapest as the winning label (`1.0`). No `model`/`prompt`. See [Cost-based routing](#cost-based-routing-routingroutertype-cost_select). |

A classifier condition is a band test: `{ "classifier": "<id>", "label": "<name>",
"min_score": 0.5, "max_score": 1.0 }` (omitting both bounds defaults to
`min_score: 0.5`).

Each model-backed condition references an entry defined in `routing.classifiers`,
and every entry's `model` must be one of `components`:

```json
"routing": {
  "classifiers": [
    {
      "id": "topic",
      "type": "semantic_similarity",
      "model": "nomic-embed-text-v1-GGUF",
      "reference_phrases": {
        "coding": ["write a function", "fix this bug", "refactor this code"]
      }
    },
    {
      "id": "phishing",
      "type": "classifier",
      "model": "Phishing-Email-Detection-ONNX",
      "labels": ["LABEL_0", "LABEL_1", "LABEL_2", "LABEL_3"],
      "default_label": "LABEL_1"
    },
    {
      "id": "risk",
      "type": "llm",
      "model": "Qwen3-1.7B-GGUF",
      "prompt": "Classify the request's risk for tool execution. Reply with exactly one label: SAFE or RISKY.",
      "labels": ["SAFE", "RISKY"],
      "default_label": "SAFE",
      "on_error": "match_false"
    }
  ],
  "rules": [
    { "id": "coding-to-big",  "match": { "classifier": "topic",    "label": "coding",  "min_score": 0.6 }, "route_to": "Big-GGUF" },
    { "id": "phishing-local", "match": { "classifier": "phishing", "label": "LABEL_1", "min_score": 0.5 }, "route_to": "Small-GGUF" },
    {
      "id": "risky-tool-calls-stay-local",
      "match": {
        "all": [
          { "classifier": "risk", "label": "RISKY", "min_score": 0.5 },
          { "has_tools": true }
        ]
      },
      "route_to": "Small-GGUF",
      "outputs": { "reason": "llm-judged-risky" }
    }
  ]
}
```

- `semantic_similarity` scores each concept as the max cosine similarity of the
  input against that concept's `reference_phrases` (needs an embedding model).
- `classifier` uses the model's `{label: score}` output; declare its `labels`
  (an onnxruntime encoder serves `/v1/classify`, else it runs as an
  LLM-as-classifier via chat).
- `zero_shot` sends your `labels` to the model on every request: the model has
  no per-label head to read them off, so the label list is an input to the graph.
  Lemonade ships
  [`LFM2.5-Encoder-350M-Prompt-Router-ONNX`](https://huggingface.co/lemonade-sdk/LFM2.5-Encoder-350M-Prompt-Router-ONNX)
  for it. Its model must carry the `zero-shot` label or be a llama.cpp decision
  model, and a `classifier`'s model must be neither: each kind of model refuses the other's request, so
  registration refuses either mismatch.

  Every classifier's `labels` are checked at registration: unique, not blank,
  and free of control characters because a label the backend would reject
  turns every request into an `on_error` fallback. **How many** labels a
  zero-shot model accepts, and how long each may be, is not checked here: both
  derive from that model's token window and are tunable per model, so the model
  enforces them and names the numbers in its error.
- `systemone`: the `model` must be a llama.cpp decision model (labels
  `classification` and `systemone`), checked when the policy is registered. An
  ONNX classifier is refused, and so is a downloaded GGUF whose decision type the
  bundled llama.cpp cannot load.
- `llm` shows the request to an LLM and asks it to choose one of `labels` (the
  chosen label scores `1.0`). Because it produces a plain label, it's a
  **composable signal** — combine it with any other condition, as in
  `risky-tool-calls-stay-local` above. The engine wraps your `prompt` with the
  request context and the label set, so the prompt just needs to say when to pick
  each label; a malformed reply fails open to `default_model`.

  A `type: "llm"` classifier's judge never sees `has_tools`/`has_images`
  (#2789) — not even when a sibling condition composes the deterministic leaf
  in the *same* rule, as `risky-tool-calls-stay-local` does above; exposing
  them there would feed the judge the very signal the rule already checks
  deterministically, biasing the label from their mere presence. Write
  `prompt` with an explicit criterion instead (as `risk` does above: "risk
  for tool execution", not just "risk"), and compose the `has_tools`/
  `has_images` leaf alongside the classifier when a request feature should
  affect routing, exactly as shown above.

> A `type: "llm"` classifier and the [`routing.router`](#llm-as-router-routingrouter)
> block are the two LLM forms. `routing.router` picks the final candidate itself
> and replaces rules entirely (it's shorthand for a single `llm` classifier whose
> labels are the candidate models); a `type: "llm"` classifier only produces a
> label that rules combine with any other condition.
>
> The same split exists for cost: a `type: "cost"` classifier and
> [`routing.router.type: "cost_select"`](#cost-based-routing-routingroutertype-cost_select)
> are the two cost forms. `cost_select` is shorthand for a single `cost`
> classifier whose labels are the candidates; a standalone `type: "cost"`
> classifier just produces a label — every label must name a unique member of
> `routing.candidates`, and you can combine it with other conditions, e.g.
> "route to the cheapest candidate, but only when the request carries no tools."

### Truncated input (`on_truncation`)

The model-backed types, `classifier`, `zero_shot` and `systemone`, read a token
window. When the input overflows it, the backend cuts the text (never the
labels) and reports the cut, and each type loses a different part:

| Type | The cut keeps | What disappears |
|---|---|---|
| `zero_shot` on ort-server | the head and the tail, with `\n...\n` between | the middle |
| `classifier` | the head, plus the final separator | **the end** |
| `systemone`, and `zero_shot` on a decision model | depends on the decision type, below | |

A score computed from cut text is still a *success*, so `on_error` never sees
it. `on_truncation` decides what the cut means:

| Value | Behaviour |
|---|---|
| `score` (default) | Use the scores anyway. Fine for topic routing. |
| `fail` | Treat the cut as an evaluation failure, so `on_error` applies. |

`fail` also needs a backend that reports its cuts. ort-server does from 0.4.0.
An older ort-server cuts without saying so, and lemond warns when it loads one.
Against it, every evaluation under `fail` counts as a failure, so `on_error`
applies. `score` is unaffected. Most llama.cpp decision models, Laya and
Julia-1 among them, and FastFlowLM's d3 models refuse a text that is too long,
so they report `false`. `lfm2-d1-omni`, and `h2o-lightning` for a text over
32,000 bytes, can cut it without saying so, so they report nothing and `fail`
fails closed.

`LFM2.5-Encoder-350M-Prompt-Router-ONNX` has a default 2,048-token window, so a text
longer than about 8,000 characters is cut. To raise it, pass
`--onnxruntime-args "--max-length 4096"`; memory grows with the square of the
window.

An encoder decision model (Laya, Julia-1, the `vllm-d3` models) reads at most
4,096 tokens per input by default, whatever its context size, and refuses a
longer one. To raise it, pass `--llamacpp-args "-b 8192 -ub 8192"`.

The other types never read a token window and refuse the option. A `classifier`
backed by a chat LLM refuses it too: a chat model reports no cut, so `fail`
could never fire.

For a privacy rule, where a missed entity is a leak rather than a wrong model,
pair `fail` with `on_error: match_true`. That forces the condition true and
**fires the rule**, which protects the request only when all three hold:

1. The rule routes to a **local** model. A rule that fires into a cloud model
   sends the whole uncut prompt there.
2. The engine reaches the rule **before** any cloud rule. Rules are read in
   order and the first match wins, so a cloud rule placed above this one takes
   the request first and the guard never runs.
3. The personal data is in the **routing input**. The classifier reads only the
   last user message, so data in an earlier turn is never scored.

The example shows how the two settings combine, not a PII detector to deploy.
`LFM2.5-Encoder-350M-Prompt-Router-ONNX` is a prompt router: it has not been
validated for PII, and its scores depend on how the labels are worded. For a
real privacy rule, use a classifier trained and evaluated for PII; the same
`on_truncation` and `on_error` settings apply to it.

```json
"classifiers": [
  { "id": "pii", "type": "zero_shot", "model": "LFM2.5-Encoder-350M-Prompt-Router-ONNX",
    "labels": ["contains personal identifiable information", "general question"],
    "on_truncation": "fail", "on_error": "match_true" },
  { "id": "topic", "type": "zero_shot", "model": "LFM2.5-Encoder-350M-Prompt-Router-ONNX",
    "labels": ["code", "general"] }
],
"rules": [
  { "id": "pii-to-local",
    "match": { "classifier": "pii", "label": "contains personal identifiable information", "min_score": 0.5 },
    "route_to": "LocalLLM" },
  { "id": "code-to-cloud",
    "match": { "classifier": "topic", "label": "code" },
    "route_to": "CloudLLM" }
]
```

## Trajectory-signal routing

`min_turns`/`max_turns` and `metadata`'s `gte`/`lte` comparators exist to
route on *how a conversation is going*, not just the current request's text
— e.g. escalate to a bigger model once a coding agent has stalled or hit
repeated tool errors.

`min_turns`/`max_turns` are native: the engine counts `role:"user"` turns in
`messages`/`input` itself, no caller work required. They count user messages,
not agent steps. Assistant tool calls and `tool` results are not counted, so
an agent loop that runs many steps from one user message stays at one turn. To
route on agent steps, have the harness count them and send the count in
`metadata`, as below.

Anything harness-specific — a tool-call error streak, "no edits in the last N
turns", a result-pattern match — is intentionally **not** parsed by the
engine itself. Different agent harnesses format tool results differently and
name their own tools differently (there's no universal "error" field on an
OpenAI tool-result message), and baking harness assumptions into the router
would make it not-generic. Instead, the calling harness — which already
knows its own tool/error conventions — computes the signal itself and sends
it in `metadata` as a decimal string. Metadata values must be strings; a JSON
number is ignored, so a `gte` rule on it never matches:

```json
{
  "messages": [...],
  "metadata": { "agent_steps": "6", "tool_error_streak": "3" }
}
```

```json
"routing": {
  "rules": [
    {
      "id": "escalate-after-stalls",
      "match": {
        "all": [
          { "metadata": { "key": "agent_steps", "gte": 4 } },
          { "metadata": { "key": "tool_error_streak", "gte": 2 } }
        ]
      },
      "route_to": "Big-GGUF"
    }
  ]
}
```

A missing or non-numeric `metadata` value never satisfies `gte`/`lte` (same
"absent counts as no match" posture as `equals`/`any`).

A single `metadata` leaf allows exactly one comparator, so a numeric range
needs **two** leaves under `all` rather than `{"gte": 1, "lte": 5}` on one:

```json
{ "all": [
  { "metadata": { "key": "tool_error_streak", "gte": 1 } },
  { "metadata": { "key": "tool_error_streak", "lte": 5 } }
] }
```

## Registering and invoking

Register the policy like any collection — `POST /v1/pull` with the policy JSON:

```bash
curl -X POST http://localhost:13305/api/v1/pull \
     -H "Content-Type: application/json" \
     --data-binary @my-router.json
```

Then call it by name with a normal client:

```python
from openai import OpenAI
client = OpenAI(base_url="http://localhost:13305/api/v1", api_key="lemonade")
client.chat.completions.create(model="user.My-Router", messages=[...])
```

## Testing a policy before registering it

[`POST /v1/routing/validate`](../api/router.md#post-v1routingvalidate) evaluates a
policy document against a prompt and returns the decision plus its full trace,
without registering the policy or dispatching the user request to the selected
candidate. Component names are accepted without resolving against the model
registry, so a policy can be iterated on before its candidates are downloaded.
The endpoint performs structural policy validation, but it does not run the
registry-backed model-capability checks that registration performs. Model-backed
routing conditions can still invoke classifier, embedding, or LLM helper models
while the decision is evaluated.

```bash
curl -X POST http://localhost:13305/api/v1/routing/validate \
     -H "Content-Type: application/json" \
     -d '{"policy": {...}, "prompt": "please write a def to reverse a list"}'
```

## The decision on the response

Every routed response carries the header **`x-lemonade-route`** — the matched rule
id, or `default`. Add `"route_trace": true` to the request body and the response
also carries an **`x_lemonade_route`** object:

```json
{
  "route_to": "Big-GGUF",
  "matched_rule": "coding-or-long-to-big",
  "default_used": false,
  "outputs": {},
  "trace": [
    { "condition": "metadata", "result": false },
    { "condition": "keywords_any", "result": true }
  ]
}
```

`route_to` is the candidate that actually answered. For streaming responses the
same object is attached to the first SSE event as `x_lemonade_route`.

A failing **`classifier`**, **`zero_shot`** or **`systemone`** condition adds an **`error`** string
to its own trace entry, naming the reason the backend gave. Without it a failed
condition and one that simply scored below its threshold both read as
`"result": false`, and `on_error` hides which of the two happened.

A **`classifier`**, **`zero_shot`** or **`systemone`** entry also carries
**`truncated`**: `true` when the backend cut the input text to fit its token
window before scoring, `false` when it scored the whole input. A model never
cuts its labels, a label pooled from half its tokens would score something the
model only partly read: ort-server and a `laya` decision model refuse a label,
an option or a question too long to read whole. The key is absent when the
backend does not report cuts (ort-server before 0.4.0, or a chat LLM), so its
absence means "unknown".

## Cloud candidates

A candidate may be a cloud model — the router derives the route category from the
candidate's recipe, so a `recipe: "cloud"` component is dispatched to its
provider. Because cloud models are only discovered after a provider is installed
and authenticated, **install/auth the provider before registering the
collection**, or the component won't resolve:

```bash
export LEMONADE_FIREWORKS_API_KEY=fw-XXXX
lemonade cloud install fireworks --base-url https://api.fireworks.ai/inference/v1
lemonade list | grep fireworks     # e.g. fireworks.kimi-k2p5
```

Then list `fireworks.<id>` in `components`/`candidates` next to a local model. A
`consent: denied` request can be kept on the local candidate while heavy work
routes to the cloud one — the split is entirely policy-driven.

See `examples/router/` for runnable local and local+cloud demos, and
`test/server_router.py` for the end-to-end tests.

The `classifier` condition runs a real encoder classifier: a model of type
`ModelType::CLASSIFICATION` (the `onnxruntime` backend, `/v1/classify`) is called
directly; any other model backing a `classifier` is used as an LLM-as-classifier
via chat. The classifier's model must be able to serve one of those paths, and
that capability is checked when the collection is registered.

The `zero_shot` condition runs the same backend, but only
`ModelType::CLASSIFICATION` satisfies it, a chat model cannot score a label
list it is handed at request time, so there is no fallback to substitute.

The `systemone` condition calls `/v1/systemone` on a llama.cpp decision model,
which deploys as `ModelType::CLASSIFICATION`. llama-server builds the prompt from
the template in the GGUF. Lemonade sends the question as the policy wrote it.
The option order changes the scores, and a stored policy sorts object keys, so
a `choice` question's `criteria` must be an array:
`["billing", {"shipping": "where an order is"}]`.

## LLM-as-router (`routing.router`)

Instead of authoring rules, you can hand the decision to a small LLM. Provide a
`routing.router` block **in place of** `routing.rules` / `routing.classifiers`:

```json
"routing": {
  "candidates": ["Qwen3-8B-GGUF", "Qwen3.5-35B-A3B-GGUF"],
  "default_model": "Qwen3-8B-GGUF",
  "router": {
    "type": "llm",
    "model": "Qwen3-1.7B-GGUF",
    "prompt": "Route the request. Use Qwen3-8B-GGUF for everyday questions; use Qwen3.5-35B-A3B-GGUF for hard reasoning, coding, or long context."
  }
}
```

The router `model` must be one of `components`. At request time the engine asks it
to pick a candidate, and that desugars into the same first-match engine and
`Decision`/trace as the rule form. `routing.router.type` must be `"llm"`, and the
block is **mutually exclusive** with `routing.rules` and `routing.classifiers`.

Unlike a `type: "llm"` classifier (which never receives `has_tools`/
`has_images`, see above), the router always does: it's the sole decision
mechanism here, so `prompt` can rely on them directly — e.g. "use Vision-GGUF
when the request includes images."

## Cost-based routing (`routing.router.type: "cost_select"`)

Instead of an LLM or hand-written rules, you can route automatically to
whichever candidate is cheapest. Provide a `routing.router` block with no
`model`/`prompt`:

```json
"routing": {
  "candidates": ["Cheap-GGUF", "Mid-GGUF", "cloud.expensive"],
  "default_model": "Mid-GGUF",
  "router": {
    "type": "cost_select"
  }
}
```

At request time the engine ranks every candidate by `cost_input_per_million +
cost_output_per_million` — the same per-million prices behind
`outputs.estimated_cost` — and routes to the cheapest. A candidate whose
model entry sets `cost_tier: "free"` always scores as the cheapest,
regardless of any per-million fields — this is how a free local model wins
against a priced cloud one. The exception is a cloud model the provider
prices: the provider's price wins, and the entry's `cost_tier` is ignored. Cloud models get their prices from the provider
(see the [cloud guide](../guide/configuration/cloud.md)). A local model gets
them from its own entry: pass the fields to `/v1/pull` when you register it,
or write them in `user_models.json`, which is read at startup (see
[Cost metadata](../guide/configuration/custom-models.md#cost-metadata)).
`recipe_options.json` does not carry them, and built-in models have none.
Cost selection is deterministic: no helper model, no `model`/`prompt`
fields, and it desugars into the same first-match engine and `Decision`/trace
as every other router form. The chosen candidate's own cost is still
surfaced on `outputs.estimated_cost` exactly as it would be for a rule- or
LLM-chosen `route_to` — cost reporting and cost selection compose.

A candidate that's neither `cost_tier: "free"` nor resolves both per-million
prices (any local model registered without them), or reports a negative/non-finite/overflowing price,
is excluded from ranking. Each candidate is one price lookup per request,
so the cost classifiers of a policy list at most 64 labels together, and
`cost_select` takes at most 64 candidates. If **no** candidate in the list has usable cost
data, the router falls open to `default_model` — the same fail-open contract
as the `"llm"` router when it can't use a reply.
`routing.router.type` must be `"llm"` or `"cost_select"`, and the block
remains **mutually exclusive** with `routing.rules` and
`routing.classifiers`.

`cost_select` ranks by price only. It does not look at `has_images`,
`has_tools` or any other request feature, and since the block cannot be
combined with `routing.rules`, a policy cannot add a guard in front of it.
List only candidates that can serve every request the collection receives:
if some requests carry images, every candidate must accept images.

## Request Cancellation & Connection Robustness

When an OpenAI-compatible HTTP client disconnects or times out mid-request:
1. **Socket Progress Interception**: `utils::HttpClient` progress callbacks (`CURLOPT_XFERINFOFUNCTION`) monitor client socket liveness during prefill and generation for both streaming and non-streaming requests.
2. **Upstream Transfer Abort**: Detecting client disconnect immediately aborts the active upstream HTTP transfer to the backend, enabling the backend process to reclaim execution slots without re-entering `Router` mutex scopes.
3. **Isolated Disconnect Handling**: Non-streaming client disconnects return a clean HTTP 400 "Request cancelled by client" response (`ErrorType::INVALID_REQUEST`); streaming disconnects end the SSE stream. Neither triggers a nuclear model reload nor disrupts concurrent clients.

This guarantee currently covers the OpenAI-compatible non-streaming endpoints (`chat/completions`, `completions`, `responses`). Non-streaming paths through the Anthropic/Ollama/MCP gateways and streaming Omni (which runs inside the SSE content-provider after the handler scope ends) are not yet covered.
