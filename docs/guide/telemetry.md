# Telemetry Guide

Lemonade provides a unified, zero-dependency OpenTelemetry (OTLP) telemetry subsystem designed to trace inference requests and export metrics. This allows developers, prompt engineers, and system administrators to monitor token usage, latencies, request context, and scheduler performance.

---

## Architecture & Concepts

Lemonade exports trace spans directly to any OpenTelemetry-compatible collector or application performance monitor (APM) using the OTLP wire protocol.

```mermaid
graph TD
    Client[Application Client] -->|Inference Requests| Lemonade[Lemonade Server]
    Lemonade -->|OTLP Traces / JSON or Protobuf| Collector[OTel Collector / SaaS APM]
    Collector -->|Visualization / Analysis| UI[Arize Phoenix / Datadog / Honeycomb]
```

### Supported Semantic Conventions

Lemonade supports two co-existing trace formats:

1. **OpenInference (`openinference.*`)**:
   - A convention designed specifically for LLM and agentic application tracing.
   - Deeply integrated into AI evaluation suites (e.g., **Arize Phoenix**, **Langfuse**).
   - Captures rich LLM attributes (such as token counts, prompt inputs, completion outputs, and raw thinking blocks).
2. **OpenTelemetry GenAI (`gen_ai.*`)**:
   - The official, vendor-neutral standard defined by the OpenTelemetry community.
   - Supported by mainstream APM backends (e.g., **Honeycomb**, **Datadog**, **Grafana**).
   - Captures standardized attributes (such as system type, request model, and input/output token usage).

You can enable one or both formats. When both are enabled, Lemonade packs attributes for both conventions into a **single pass** and exports them in a **single network payload** to eliminate network overhead.

---

## Integration Guides

### 1. Local LLM Observability with Arize Phoenix

[Arize Phoenix](https://phoenix.arize.com/) is an open-source AI observability platform that runs locally. It allows you to visualize and evaluate your LLM inputs, outputs, latencies, and token counts.

Follow these step-by-step instructions to set up Arize Phoenix and connect it to Lemonade.

#### Step 1: Start Arize Phoenix

You can run Arize Phoenix using either **Docker** or **Podman**. Choose one of the commands below to launch the container in the background (detached mode):

**Using Docker:**
```bash
docker run -d --name phoenix \
  -p 6006:6006 -p 4317:4317 \
  docker.io/arizephoenix/phoenix:latest
```

**Using Podman:**
```bash
podman run -d --name phoenix \
  -p 6006:6006 -p 4317:4317 \
  docker.io/arizephoenix/phoenix:latest
```

> [!NOTE]
> **Understanding Port Mappings:**
> * **Port `6006`**: Serves the Web UI and acts as the OTLP/HTTP traces ingestion endpoint (accepting HTTP protobuf payloads at `/v1/traces`).
> * **Port `4317`**: Used for gRPC OTLP ingestion. This port expects HTTP/2 traffic and will fail with protocol errors if standard HTTP/1.1 requests are sent to it.
> * **Port `4318`**: This is the standard OTel default port for HTTP ingest in other systems, but **Arize Phoenix does not use it**. Ensure your endpoint points to port `6006`.

#### Step 2: Verify Arize Phoenix is Ready

Since the container is launched in the background (detached mode), you must verify that the service is running before testing.

* **Via Browser**: Open your web browser and navigate to [http://localhost:6006](http://localhost:6006). Verify that the Arize Phoenix user interface loads successfully.
* **Via CLI**: Run the following loop in your terminal to block until the `/readyz` readiness endpoint returns success:
  ```bash
  until curl -fsS http://localhost:6006/readyz > /dev/null; do
    sleep 1
  done
  ```

#### Step 3: Configure Lemonade Telemetry

With Arize Phoenix running, configure Lemonade to send traces to the local Phoenix endpoint. You can configure this using the CLI or by modifying your configuration file directly.

##### Option A: Configuration via Lemonade CLI (Recommended)
Run the following command to enable telemetry, set the endpoint, configure the OTLP protocol format, choose the `openinference` semantics, and set an optional project-routing header:
```bash
lemonade config set telemetry.enabled=true \
                    telemetry.otlp.endpoint=http://localhost:6006/v1/traces \
                    telemetry.otlp.protocol=http/protobuf \
                    telemetry.otlp.semantics='["openinference"]' \
                    telemetry.otlp.headers='{"x-project-name":"lemonade"}'
```

##### Option B: Configuration via `config.json`
Alternatively, edit the `telemetry` block in your `config.json` file inside the Lemonade config directory.

> [!IMPORTANT]
> Manually modifying `config.json` requires a restart of the Lemonade server to apply the changes. See the [Configuration Guide](./configuration/README.md#configjson) to find the location of the `config.json` file on your operating system.

```json
{
  "telemetry": {
    "enabled": true,
    "otlp": {
      "endpoint": "http://localhost:6006/v1/traces",
      "protocol": "http/protobuf",
      "semantics": ["openinference"],
      "headers": {
        "x-project-name": "lemonade"
      }
    }
  }
}
```

#### Step 4: Send a Test Request

To verify that telemetry is working correctly, send a test chat completion request to your running Lemonade server:

```bash
curl http://localhost:13305/api/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "your-model-name",
    "messages": [
      {"role": "user", "content": "Hello, Lemonade! This is a test request for telemetry."}
    ]
  }'
```

#### Step 5: Flush Traces Immediately (Optional)

To optimize network performance, Lemonade buffers traces in memory and flushes them periodically. If you want to see your test request in the UI immediately without waiting, send a manual flush command:

```bash
curl -X POST http://localhost:13305/internal/telemetry/flush
```

#### Step 6: View Traces in the UI

1. Open your web browser and navigate to: [http://localhost:6006](http://localhost:6006).
2. Click on the **Projects** tab.
3. Select the project name you configured (e.g., `lemonade`).
4. You should see your test request listed with detailed metrics showing prompt tokens, response tokens, latency, and execution parameters.

---

### 2. Cloud Observability (SaaS APM)

If you use a cloud-hosted observability provider (such as Honeycomb, Datadog, or New Relic), you can configure Lemonade to stream trace data directly over HTTPS without running local collectors.

#### Example: Direct-to-Honeycomb

To send trace details to Honeycomb (using `otel_genai` semantics):

```bash
lemonade config set telemetry.enabled=true \
                    telemetry.otlp.endpoint=https://api.honeycomb.io/v1/traces \
                    telemetry.otlp.semantics='["otel_genai"]' \
                    telemetry.otlp.headers='{"x-honeycomb-team": "YOUR_API_KEY"}'
```

---

## Configuration Settings Reference

Telemetry settings are configured under the `telemetry` block in your `config.json` file, or managed dynamically via the Lemonade CLI/API.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `telemetry.enabled` | boolean | `false` | Enables or disables telemetry tracing. |
| `telemetry.hide_inputs` | boolean | `false` | Redacts raw prompt inputs from trace attributes to protect user privacy. |
| `telemetry.hide_outputs` | boolean | `false` | Redacts assistant output text from trace attributes. |
| `telemetry.hide_thinking` | boolean | `false` | Redacts internal reasoning/thinking blocks from trace attributes. |
| `telemetry.trust_incoming_trace_context` | boolean | `false` | When `true`, honors caller-supplied W3C `traceparent` headers to link inference spans to the caller's distributed trace. |
| `telemetry.max_queue_capacity` | int | `1000` | Target memory buffer capacity for queued spans. When full, oldest spans are evicted first (FIFO). |
| `telemetry.max_attribute_length` | int | `4096` | Maximum allowed length in bytes for trace span attributes (e.g. prompt text, completion text). Longer attributes are truncated to this limit. |
| `telemetry.otlp.endpoint` | string | `"http://localhost:4318/v1/traces"` | The OTLP HTTP receiver endpoint URL. |
| `telemetry.otlp.protocol` | string | `"http/protobuf"` | The encoding protocol: `"http/protobuf"` or `"http/json"`. |
| `telemetry.otlp.semantics` | array | `["openinference", "otel_genai"]` | Enabled trace conventions. Supported: `"openinference"`, `"otel_genai"`. |
| `telemetry.otlp.headers` | object | `{}` | Custom HTTP headers sent with trace exports (e.g., API keys, project names). Keys must be valid HTTP field tokens (RFC 9110: ASCII letters, digits, and allowed punctuation; no spaces or colons) and cannot be empty or override well-known headers (`Content-Type`, `Content-Length`). Values must be valid HTTP field values (no control characters such as CR, LF, NUL, or DEL). Leading and trailing spaces/tabs are trimmed; duplicate keys (case-insensitive, after trimming) are rejected. Updates and explicit `config.json` values replace (rather than merge with) existing and distro/default headers, and setting `{}` clears them; configurations that previously relied on inheriting headers from distro defaults must include any default headers they still want to send. |
| `telemetry.otlp.max_retries` | int | `0` | Maximum export retry attempts for transient server errors (0 to disable retries). |
| `telemetry.otlp.retry_backoff_base_s` | double | `5.0` | Base exponential backoff delay in seconds for retries. |
| `telemetry.otlp.send_batch_size` | int | `100` | Target number of spans to dispatch in a single HTTP request batch. |
| `telemetry.otlp.batch_timeout_s` | double | `1.0` | Maximum buffer timeout in seconds before exporting a partial batch. |
| `telemetry.session.headers.id` | array / string | `[]` | Optional list of custom HTTP request headers to extract session IDs from (e.g. `["x-corp-session"]`). |
| `telemetry.session.headers.client` | array / string | `[]` | Optional list of custom HTTP request headers to identify the client (e.g. `["x-corp-client"]`). |

---

## Local Usage Log

For machines without a collector, Lemonade can append one JSON line per LLM request (chat, completions, responses, embeddings, reranking, and the Anthropic, Ollama, and MCP gateways) to a local file. It is independent of `telemetry.enabled`.

```bash
lemonade config set telemetry.usage_log.enabled=true
```

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `telemetry.usage_log.enabled` | boolean | `false` | Turns the usage log on. |
| `telemetry.usage_log.path` | string | `""` | Directory for the files. Empty means `<config dir>/usage/`. |
| `telemetry.usage_log.content` | string | `"none"` | `"none"` logs counts only. `"full"` also logs prompts (`input`) and responses (`output`). `input` is cut to `telemetry.max_attribute_length` bytes; `output` is kept whole. |
| `telemetry.usage_log.max_size_mb` | int | `100` | Total disk cap. Oldest days are deleted first. `-1` for unlimited. |
| `telemetry.usage_log.max_days` | int | `90` | Days older than this are deleted. `-1` for unlimited. |

There is one file per day, named `usage-YYYY-MM-DD.jsonl` (UTC). Records are only ever appended. The one exception is recovery after a failed write or crash (below), which can trim a broken last line, so use a log shipper that tolerates a file shrinking at its end. A record is about 400 bytes, so the default 100 MB cap holds roughly 260,000 requests. The cap deletes whole days, oldest first, and never the newest day, so a single very busy day can exceed it. `max_days` applies to every file, including the newest, and is checked when the server starts and at least hourly after that, even when no requests arrive. While `enabled` is `false`, nothing is deleted.

On Linux and macOS, when Lemonade creates the log directory, only your user can read it, since records can hold prompts. A directory that already exists keeps its permissions. Log files are always made readable by your user only, including ones that already exist. Lemonade only writes to a log file that is a regular file owned by the user running the server. It does not write through a symbolic link or to a file with more than one hard link; when it finds one, the log pauses as it does after a failed write. On Windows, each log file gets its own access list that grants only the user running the server, so it does not inherit access from a shared folder, and Lemonade does not write through symbolic links or junctions.

```json
{"ts":"2026-09-29T18:35:45.241Z","host":"WS-ENG-041","lemonade_version":"11.8.1","request":"chat.completions","model":"Qwen3-0.6B-GGUF","backend":"llamacpp","device":"gpu","stream":true,"status":"ok","duration_ms":132,"ttft_ms":14,"tokens_per_second":92.4,"input_tokens":20,"output_tokens":27,"cached_tokens":3,"tokens_reported":true,"tokens_estimated":false,"session_id":"team-a/laptop-7","client_ip":"127.0.0.1"}
```

| Field | Meaning |
|-------|---------|
| `status` | `ok`, `error`, or `aborted` (client disconnected). |
| `ttft_ms` | Time to first token. `null` when not measurable, e.g. non-streaming cloud requests. |
| `tokens_per_second` | Decode speed (prefill excluded). `null` when not reported. |
| `input_tokens` | All prompt tokens, including `cached_tokens`. |
| `tokens_reported` | `false` when the backend returned no counts. Counts it did not report are `null`, not `0`; an aborted record still carries the estimated `output_tokens` (see `tokens_estimated`). |
| `tokens_estimated` | `true` when the client disconnected mid-stream; `output_tokens` is the number of chunks relayed before the disconnect. |
| `host` | The machine running Lemonade, even for remote clients. |
| `input`, `output` | Only with `content: "full"`. `input` is the request's messages or prompt as JSON text. Past `telemetry.max_attribute_length` bytes (default 4096) it is cut and ends with `... [TRUNCATED]`; raise that setting to keep longer prompts. `output` is the full response text; tool calls are not included. `telemetry.hide_inputs`, `hide_outputs` and `hide_thinking` apply here too: hidden text is written as `[REDACTED]`, and hidden thinking is removed from `output`. |
| `session_id`, `client_ip` | Filled when available. Session IDs come from the headers described in [Session Tracking](#session-tracking--client-identification). |

Records are written by a background thread, so a slow disk never delays a request. If writing falls behind (more than 10,000 records or about 64 MB of queued prompts and responses), records are dropped and a `{"dropped": N}` line is written once it catches up. Text that is not valid UTF-8 is written with replacement characters. If a write fails (disk full, directory removed), the log logs a warning and drops records for 5 minutes, then tries again; `failed` in `/health` is `true` meanwhile. A fixed `path` or freed disk is picked up on that retry. If the current day's file is deleted while the server runs, the next record recreates it. If a failed write or a crash left half a record at the end of a file, it is removed when the log reopens that file. A complete last record that only lacks its newline is kept, as is a last line too large to check (over 64 MiB).

`GET /api/v1/health` reports the log's state under `telemetry.usage_log`. To total output tokens for a month:

```bash
cat usage-2026-09-*.jsonl | jq -s 'map(.output_tokens // 0) | add'
```

---

## Dynamic Control via CLI & API

You can toggle telemetry and modify settings dynamically while the server is running without restarting.

### Via Lemonade CLI

Use the Lemonade CLI configuration commands to update settings on the fly:

```bash
# Enable telemetry
lemonade telemetry on

# Disable telemetry
lemonade telemetry off

# View current configuration
lemonade config

# Configure telemetry options
lemonade config set telemetry.enabled=true
lemonade config set telemetry.otlp.semantics='["openinference"]'
lemonade config set telemetry.otlp.headers='{"x-project-name":"lemonade"}'
```

> [!NOTE]
> When configuring options that require JSON arrays (such as `telemetry.otlp.semantics`) or JSON objects (such as `telemetry.otlp.headers`) via the CLI, wrap the values in single quotes (e.g. `'["openinference"]'`) so your shell does not interpret or expand the bracket `[]` or brace `{}` characters.

### Via Configuration API

You can update the internal configuration by sending a POST request to the [`/internal/set`](../api/internal.md#post-internalset) endpoint:

```bash
# Enable telemetry and select only OpenTelemetry GenAI semantics
curl -X POST http://localhost:13305/internal/set \
  -H "Content-Type: application/json" \
  -d '{
    "telemetry": {
      "enabled": true,
      "otlp": {
        "semantics": ["otel_genai"]
      }
    }
  }'
```

### Forcing a Flush

Because spans are buffered in memory to optimize networking, you can force-flush the telemetry queue at any time to export queued traces immediately:

```bash
curl -X POST http://localhost:13305/internal/telemetry/flush
```

---

## Distributed Tracing (W3C Trace Context)

By default, each inference request starts its own root trace. If your calling application is already instrumented (for example, a multi-agent orchestrator or a backend service), you can configure Lemonade to join the caller's trace. This links the entire multi-step workflow into a single trace tree.

To opt in, set `telemetry.trust_incoming_trace_context` to `true`. When enabled, Lemonade looks for a standard [W3C `traceparent`](https://www.w3.org/TR/trace-context/) header on incoming HTTP requests. The inference request span will adopt the trace ID and parent span ID from that header.

If the header is missing, invalid, or the setting is disabled, Lemonade defaults to creating a new root span.

```bash
# Enable distributed tracing via CLI
lemonade config set telemetry.enabled=true \
                    telemetry.trust_incoming_trace_context=true
```

### Example Request with Trace Parent

Here is how an instrumented caller supplies the `traceparent` header to Lemonade:

```bash
curl http://localhost:13305/api/v1/chat/completions \
  -H "Content-Type: application/json" \
  -H "traceparent: 00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01" \
  -d '{
    "model": "your-model-name",
    "messages": [
      {"role": "user", "content": "Hello, Lemonade!"}
    ]
  }'
```

> [!WARNING]
> Only enable `telemetry.trust_incoming_trace_context` if you trust the callers on your network. Enabling this setting allows client-supplied headers to modify the structure of your trace parentage.

---

## Session Tracking & Client Identification

Lemonade automatically captures session identifiers to group multi-turn conversations in telemetry traces (`session.id` and `gen_ai.conversation.id`).

### Resolution Precedence

1. **Request Body**: An explicit `"session_id"` in the JSON request payload always takes highest precedence.
2. **Configured Custom Headers**: If no body `session_id` is supplied, Lemonade checks custom headers configured in `telemetry.session.headers.id` (e.g. `["x-custom-session"]`).
3. **Well-Known HTTP Headers**: If neither is present, Lemonade automatically checks built-in well-known session headers in priority order:
   - `x-opencode-session` (OpenCode)
   - `x-session-id` (Claude Code / general agents)
   - `x-client-session-id` (OpenAI / Lemonade clients)
   - `mcp-session-id` (Model Context Protocol gateway)
   - `x-conversation-id`
   - `session-id`
4. **No Session**: If no session identifier is found, the span is recorded without a session attribute.

### Client Namespacing

If an incoming request includes a configured custom client header (`telemetry.session.headers.client`) or a well-known client header (such as `x-opencode-client`, `x-client-id`, or `x-client-name`), Lemonade automatically prefixes the session ID as `<client>/<session>` (for example, `vscode/sess-abc123`). This avoids session collisions when multiple IDE extensions or agent tools share a single Lemonade server.

### Configuring Custom Headers

If your client or proxy uses proprietary headers not included in the built-in list:

```bash
# Configure custom session ID header(s)
lemonade config set telemetry.session.headers.id='["x-corp-session", "x-team-session"]'
lemonade config set telemetry.session.headers.id="x-corp-session"

# Configure custom client identification header(s)
lemonade config set telemetry.session.headers.client="x-corp-client"
```

---

## Privacy & Redaction

By default, Lemonade captures prompts, completions, and internal reasoning/thinking steps in trace span attributes to allow full evaluation and debugging.

If you are running in a privacy-sensitive or production environment, you can redact these textual payloads from outgoing telemetry data:

```bash
# Redact inputs, outputs, and thinking steps
lemonade config set telemetry.hide_inputs=true \
                    telemetry.hide_outputs=true \
                    telemetry.hide_thinking=true
```

When redacted, metadata such as token counts, latency, model names, and HTTP status codes are still exported, but the actual text content is replaced with `[REDACTED]` values.
