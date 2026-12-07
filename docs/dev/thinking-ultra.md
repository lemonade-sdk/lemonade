# Thinking Ultra (experimental)

Ultra is an explicit, per-request reasoning mode. A single loaded llama.cpp or
Loom model supplies the main coordinator and 1–3 concurrent independent workers.
It does not load a second model, add persistent conversation roles, or fall back
to sequential execution. The user chooses the maximum concurrent workers, not a
mandatory number of delegations. Workers may be reused after joining.

## Setup

In the model configuration, set **Thinking Ultra subagents** to 1, 2 or 3 and
reload. In Chat, select the opt-in Thinking Ultra entry in Lemon-Tools, then
choose Ultra in the Thinking menu. Set the worker count to 0 and reload to
remove the extra capacity. Ordinary requests remain ordinary requests, including
on a model provisioned for Ultra. Ultra never auto-loads a different model.

Use the existing load API, e.g.:

```json
{"model_name":"YOUR_MODEL","ultra_subagents":3}
```

For llama.cpp, `ctx_size` means **per slot** in Ultra mode. A fixed 32768-token
context with 3 subagents requests 131072 total KV tokens and 4 slots. Automatic
context tuning divides the existing total budget among the slots. The effective
per-slot capacity is visible in load settings. Remove conflicting custom
`--parallel`, `--kv-unified` and related flags. The loader checks actual slot
count and capacity before accepting the model.

Loom uses a temporary card-referencing deployment with `rows` and `max_sessions`
set to 1 + the configured worker count. It retains the card's original preset,
logical context capacity, and model weights; its elastic KV backing is shared
across independent sessions. Explicit fixed-pool custom flags are incompatible.
The user's configured memory limit is preserved. The combined live context must
fit physical backing; no claim is made that every worker can simultaneously
fill the bundle's maximum context. See the [Loom SDK deployment contract](https://github.com/ROCm/hrx-system/blob/v0.2.0/loom/docs/src/serving/model-documents.md).

## Interfaces

REST: add `"x_lemonade_thinking":"ultra"` to an ordinary chat completion request
with an explicitly loaded model. Streaming and non-streaming are supported.
Public MCP: `lemonade_think_ultra` takes `model`, `messages`, and optional sampling
parameters. It returns the final result and aggregate usage when available.
Configure the model first using `lemonade_load_model` with
`options: {"ultra_subagents":3}` (and `ctx_size` for llama.cpp if required).

The main model sees only the short role descriptions and private tools
`ultra_delegate` (batch of role/task pairs) and `ultra_join` (any/all and optional
finalize). Workers have a server-side fixed specialist system prompt, the
original context, and their assignment. Workers cannot recurse, execute external
client tools, or edit files. Main-model external tool calls use the ordinary
client protocol in the final phase. Private calls and reports never enter the
client's executable tool transcript. The client can return external tool
results in a later turn; the next Ultra turn is an independent run.

Roles: planner, coder, reviewer, debugger, solver, analyst, investigator, critic,
explorer. The model decides the division of work. A separate control-only
initial dispatch uses the same model with native thinking disabled, solely to
choose focused assignments early. Its text is never a user answer; if it does
not delegate, the full-thinking coordinator takes over. Every substantive
coordinator and worker inference retains native thinking and caller limits.
After each successful dispatch the coordinator receives a tool-disabled work
phase while workers remain active, rather than immediately blocking on join.
It then receives the first available reports and may integrate them, reuse
completed slots or request remaining dependencies. No worker is cancelled
merely because another worker finishes; finalization still joins outstanding
reports. Models retain discretion over whether to delegate and which roles to
use. Ultra does not invent an unsupported backend reasoning effort.

The server leases the loaded model while a run is active. Other models are not
reserved. Normal inference on the leased model receives a busy error, and
reload is refused until the run unwinds. Disconnect cancellation propagates to
all private requests. MCP cancellation notifications are not yet integrated;
HTTP disconnect is the cancellation path. No scheduler token/time budget is
introduced; explicit generation limits remain respected.

SSE `x_lemonade_ultra` lifecycle metadata exposes worker starts, completions,
failures and finalization. Standard `usage` aggregates all calls if measured;
`x_lemonade_ultra.final_usage` is the final main generation's usage, not the sum
of all contexts. Missing usage remains missing; partial sample counters are
provided. `max_inflight_workers` counts admitted asynchronous jobs, not proof
of GPU execution overlap. Main reasoning and output are streamed natively in
the final phase; direct answers without explicit finalization are replayed from
a complete private response. Private generations also use native SSE internally
so a fixed non-streaming HTTP wall-time deadline cannot interrupt a progressing
worker. The ordinary upstream-silence timeout, connection and backend watchdog,
and disconnect cancellation remain in effect. Private reasoning and tool
arguments are assembled internally, never forwarded as private deltas to the
client. Generation completion events can contain first/last output arrival
milliseconds and counts of output chunks, not estimated tokens.

## Validation

Build `lemond` and `test_ultra_thinking`; run CTest `UltraThinkingTest` and
`npm run test:mcp-runtime` in `src/app`. Regenerate API, MCP and backend reference
docs using the repository generators before opening a PR.

Run the opt-in live test on each actual backend, with no other workload active:

```bash
python test/server_ultra_live.py --model YOUR_MODEL --subagents 3 --setup --mcp
```

It checks concurrent output arrival (not just simultaneous HTTP submissions),
worker lifecycle events and final answer, and optionally the MCP path. The probe
is an external interleaving test, not a device kernel trace. Benchmark 1 vs 2–4
streams separately with representative prompts and equal total output budgets;
throughput gains depend on memory, batching and model architecture. The live test
never reloads the model unless explicitly asked with `--setup`.
