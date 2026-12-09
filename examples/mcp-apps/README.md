# Experimental client-side MCP Apps integration

The GUI owns external HTTP MCP connections; no outbound MCP hosting is added to `lemond`. External provider credentials and sandbox pairing keys are kept in memory only. Only selected tool descriptions, arguments and model-visible results go to inference. App HTML, binary resources and top-level tool-result `_meta` are excluded from model context and persistent chat history.

## Try the local demo

Run both processes on the **GUI computer**, not the inference server. Substitute the exact secure browser GUI origin (for example the frontend development server):

```sh
python3 tools/mcp-apps-sandbox.py --host-origin http://127.0.0.1:9123
python3 examples/mcp-apps/demo_server.py --host-origin http://127.0.0.1:9123
```

In Settings → MCP gateway, connect `http://127.0.0.1:3000/mcp`, enable MCP Apps for the provider and paste the 64-character pairing key printed by the sandbox process. Select the external tool in Chat and ask the model to show the document. Approve the tool call. Once the response completes, click **Open MCP App** and **Download PDF**, then confirm the download. Disconnecting the provider closes its views and revokes its tools. Reconnection requires fresh selection and a fresh pairing key if the sandbox has restarted.

## Security and scope

- External HTTP tools are available to both renderers, independently of inference-server admin credentials. MCP App rendering is enabled only in secure browser contexts. Desktop/Tauri rendering is deliberately disabled in this increment; its CSP and native permissions are unchanged.
- The optional local sandbox proxy is a separately started, trusted process, bound to loopback with an exact GUI-origin allowlist. It must prove possession of its startup key with HMAC-SHA256 over a fresh challenge before the GUI hands it app data. The key is not sent to the proxy by the GUI, nor to the MCP provider or inference server.
- The outer iframe uses the separate proxy origin; the inner iframe has an opaque origin and allows scripts only. The HTTP CSP restricts ordinary resource loading, fetch, forms and nested network frames. Sender windows and origins are checked; reserved proxy messages cannot be forwarded by apps. These browser mechanisms are not an OS sandbox, do not guarantee isolation from every browser side channel (including WebRTC), and do not protect against a compromised local process or malicious provider. A provider can include sensitive information in model-visible results; the GUI cannot infer which fields are confidential. Connect only trusted providers and a trusted local proxy. Never grant untrusted apps unrelated conversation data or credentials.
- Each model or app tool call requires approval of its full arguments in a scrollable modal; oversized arguments fail closed. App-originated calls are restricted to the same connected provider and app-visible tools. PDF downloads require a separate confirmation; data is size- and signature-checked, not malware-scanned. No arbitrary resource reads from apps, open links, model context updates, native operations or permission grants.
- Session-only external connections support HTTPS or loopback HTTP; browser CORS, local-network and mixed-content policies still apply. The small dependency-free transport implements a bounded subset of the 2025 session and 2026-07-28 stateless revisions. Modern tools requiring custom argument headers are skipped. No subscriptions, OAuth, stdio, sampling, interactive elicitation or automatic tool retries. This is not a full implementation of the official MCP SDK.
- MCP Apps support self-contained HTML resources, initialization, final tool input/result, sizing, same-provider approved tool calls, and inline embedded PDF downloads. External assets, arbitrary MIME downloads, and automatic Mermaid rendering of ordinary Markdown fences are out of scope.

## Tests

From `src/app`:

```sh
npm run typecheck
npm run test:runtime
npx playwright test tests/mcp-apps-sandbox.spec.ts --project=functional
```

Run the full browser GUI suite, Debian web build and desktop tool smoke tests before merging. The sandbox browser test exercises real response headers and attempts cross-origin access, spoofing and ordinary network loads including iframe navigation. Passing isolated protocol tests is not a substitute for real browser isolation tests.
