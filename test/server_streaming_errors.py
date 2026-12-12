"""
Streaming error termination tests for Lemonade Server.

Verifies that streaming responses terminate cleanly (sink.done() called) on
all code paths, preventing "incomplete chunked read" errors on the client.

Usage:
    python server_streaming_errors.py
    python server_streaming_errors.py --cli-binary /path/to/lemonade
"""

import json
import time

import requests

from utils.server_base import ServerTestBase, model_recipe_options, run_server_tests
from utils.test_models import (
    PORT,
    ENDPOINT_TEST_MODEL,
    TIMEOUT_DEFAULT,
    TIMEOUT_MODEL_OPERATION,
)

# The overflow tests pin the model to a context their prompt cannot fit in;
# with nothing saved, ctx_size is sized from available memory and can exceed it.
OVERFLOW_CTX_SIZE = 2048
OVERFLOW_PROMPT = "The quick brown fox jumps over the lazy dog. " * 600  # ~6 000 tokens


class StreamingErrorTests(ServerTestBase):
    """Tests that streaming responses terminate cleanly on all code paths."""

    def _post_streaming(
        self, model_name, messages=None, tools=None, timeout=TIMEOUT_DEFAULT
    ):
        """Send a streaming chat/completions request and return the raw response."""
        if messages is None:
            messages = [{"role": "user", "content": "Say hello."}]

        payload = {
            "model": model_name,
            "messages": messages,
            "stream": True,
            "max_tokens": 20,
        }
        if tools is not None:
            payload["tools"] = tools

        return requests.post(
            f"http://localhost:{PORT}/api/v1/chat/completions",
            json=payload,
            stream=True,
            timeout=timeout,
        )

    def _consume_stream(self, response):
        """Consume all SSE lines; fails the test on ChunkedEncodingError or ConnectionError."""
        lines = []
        try:
            for raw in response.iter_lines():
                if raw:
                    lines.append(raw.decode("utf-8") if isinstance(raw, bytes) else raw)
        except (
            requests.exceptions.ChunkedEncodingError,
            requests.exceptions.ConnectionError,
        ) as exc:
            self.fail(f"Stream not properly terminated (sink.done() missing?): {exc}")
        return lines

    def _running_models(self):
        response = requests.get(
            f"http://localhost:{PORT}/api/ps",
            timeout=TIMEOUT_DEFAULT,
        )
        response.raise_for_status()
        return response.json().get("models", [])

    def _wait_for_no_running_models(self, timeout=15):
        """Return True once the server reports no running models.

        These tests are about streaming error termination. If a previous suite
        left an in-flight backend request wedged, /api/v1/unload can return
        before /api/ps is empty. Treat that as an unsatisfied precondition so we
        do not turn one Ollama timeout into a second misleading failure here.
        """
        deadline = time.time() + timeout
        last_models = []
        last_error = None

        while time.time() < deadline:
            try:
                models = self._running_models()
                if not models:
                    return True
                last_models = models
                last_error = None
            except requests.RequestException as exc:
                last_error = str(exc)
            time.sleep(1)

        if last_error:
            print(f"Warning: could not verify empty model state: {last_error}")
        else:
            print(
                "Warning: models still running after unload: "
                f"{str(last_models)[:1000]}"
            )
        return False

    def _ensure_test_model_loaded(self, attempts=3):
        """Load ENDPOINT_TEST_MODEL with bounded retry for transient setup failures.

        These tests are about streaming response termination, not /load reliability.
        A transient 5xx during setup gets a clean retry; persistent failures still
        fail the test with the response status/body for diagnosis.
        """
        last_status = None
        last_body = ""

        for attempt in range(1, attempts + 1):
            if attempt > 1:
                time.sleep(2 * attempt)

                # On retries, recover from a potentially bad setup state before
                # loading again. The first attempt intentionally avoids /unload
                # so an already-loaded model can remain a cheap /load no-op.
                try:
                    requests.post(
                        f"http://localhost:{PORT}/api/v1/unload",
                        json={},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except requests.RequestException as exc:
                    print(
                        f"Warning: unload before load retry attempt {attempt} "
                        f"failed: {exc}"
                    )

            load_resp = requests.post(
                f"http://localhost:{PORT}/api/v1/load",
                json={"model_name": ENDPOINT_TEST_MODEL},
                timeout=TIMEOUT_MODEL_OPERATION,
            )

            if load_resp.status_code in [200, 409]:
                return

            last_status = load_resp.status_code
            last_body = load_resp.text[:1000]

            if load_resp.status_code >= 500 and attempt < attempts:
                print(
                    f"Transient /load setup failure for {ENDPOINT_TEST_MODEL}: "
                    f"status={load_resp.status_code}, attempt={attempt}/{attempts}. "
                    "Retrying after unload recovery..."
                )
                continue

            break

        self.fail(
            f"Failed to load {ENDPOINT_TEST_MODEL} for streaming-error test setup "
            f"after {attempts} attempt(s). Last status={last_status}, body={last_body}"
        )

    def test_001_nonexistent_model_stream_terminates_cleanly(self):
        """Streaming request for a model not in the catalog terminates cleanly."""
        response = self._post_streaming("NonExistentModel-XYZ-DoesNotExist-12345")
        lines = self._consume_stream(response)
        print(f"[OK] Non-existent model: stream closed cleanly ({len(lines)} line(s))")

    def test_002_invalid_model_name_stream_terminates_cleanly(self):
        """Streaming request with a malformed model name terminates cleanly."""
        response = self._post_streaming("org/repo:invalid-tag-does-not-exist")
        lines = self._consume_stream(response)
        print(
            f"[OK] Malformed model name: stream closed cleanly ({len(lines)} line(s))"
        )

    def test_003_streaming_after_unload_terminates_cleanly(self):
        """Streaming request after unloading all models terminates cleanly."""
        unload_resp = requests.post(
            f"http://localhost:{PORT}/api/v1/unload",
            json={},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertIn(unload_resp.status_code, [200, 422])

        if not self._wait_for_no_running_models():
            self.skipTest(
                "Skipping post-unload streaming check because the shared server "
                "still reports a busy model from a previous suite. The unload "
                "precondition for this streaming-termination test is not met."
            )

        response = self._post_streaming("NotLoadedModel-After-Unload-XYZ")
        lines = self._consume_stream(response)
        self.assertFalse(
            self._running_models(), "unknown-model stream loaded a backend"
        )
        print(f"[OK] Post-unload: stream closed cleanly ({len(lines)} line(s))")

    def test_004_streaming_context_overflow_terminates_cleanly(self):
        """Context-overflow prompt causes backend non-200; stream must still terminate.

        This directly reproduces the original bug: the router starts a chunked
        HTTP response, llama.cpp returns 400 (prompt exceeds n_ctx), and without
        the fix sink.done() is never called, leaving the stream open.
        """
        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=OVERFLOW_CTX_SIZE):
            self._ensure_test_model_loaded()

            response = self._post_streaming(
                ENDPOINT_TEST_MODEL,
                messages=[{"role": "user", "content": OVERFLOW_PROMPT}],
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            lines = self._consume_stream(response)

        print(f"[OK] Context overflow: stream closed cleanly ({len(lines)} line(s))")

    def test_004a_context_overflow_error_is_sse_framed(self):
        """Backend non-200 during a stream reaches the client as an SSE event.

        An SSE parser drops any line that is not a recognized field, so an
        error body written without framing is invisible to every OpenAI-style
        client even though its bytes are on the wire.
        """
        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=OVERFLOW_CTX_SIZE):
            self._ensure_test_model_loaded()

            response = self._post_streaming(
                ENDPOINT_TEST_MODEL,
                messages=[{"role": "user", "content": OVERFLOW_PROMPT}],
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            lines = self._consume_stream(response)

        sse_fields = ("data:", "event:", "id:", "retry:", ":")
        unframed = [line for line in lines if not line.startswith(sse_fields)]
        self.assertEqual(unframed, [], f"Lines no SSE parser will read: {unframed[:5]}")

        errors = []
        for line in lines:
            if not line.startswith("data:"):
                continue
            payload = line.split(":", 1)[1].strip()
            if payload == "[DONE]":
                continue
            try:
                parsed = json.loads(payload)
            except ValueError:
                continue
            if isinstance(parsed, dict) and isinstance(parsed.get("error"), dict):
                errors.append(parsed["error"])

        self.assertTrue(errors, f"No error event in stream. Lines: {lines[:10]}")

        self.assertNotEqual(errors[0].get("type"), "backend_error", errors[0])
        self.assertIn("context", errors[0].get("message", "").lower(), errors[0])
        print(
            f"[OK] Context overflow: error event framed ({errors[0]['message'][:80]})"
        )

    def test_005_streaming_with_many_tools_terminates_cleanly(self):
        """Streaming with 15 tools terminates cleanly (original bug report scenario)."""
        self._ensure_test_model_loaded()

        many_tools = [
            {
                "type": "function",
                "function": {
                    "name": f"tool_{i:02d}_action",
                    "description": f"Tool {i} that performs operation {i} on the target system.",
                    "parameters": {
                        "type": "object",
                        "properties": {
                            "input": {
                                "type": "string",
                                "description": f"Input for tool {i}.",
                            },
                            "count": {
                                "type": "integer",
                                "description": f"Repeat count for tool {i}.",
                            },
                            "dry_run": {
                                "type": "boolean",
                                "description": "Simulate without executing.",
                            },
                        },
                        "required": ["input"],
                    },
                },
            }
            for i in range(15)
        ]

        response = self._post_streaming(
            ENDPOINT_TEST_MODEL,
            messages=[{"role": "user", "content": "List the available tools by name."}],
            tools=many_tools,
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        lines = self._consume_stream(response)
        print(f"[OK] 15 tools: stream closed cleanly ({len(lines)} line(s))")

    def test_006_successful_stream_includes_done_marker(self):
        """Successful streaming response includes [DONE] and terminates cleanly."""
        self._ensure_test_model_loaded()

        response = self._post_streaming(
            ENDPOINT_TEST_MODEL,
            messages=[{"role": "user", "content": "Say exactly: hello"}],
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        lines = self._consume_stream(response)

        self.assertTrue(
            any("[DONE]" in line for line in lines),
            f"[DONE] marker not found in stream. Lines: {lines[:10]}",
        )
        print(
            f"[OK] Happy path: [DONE] received, stream closed cleanly ({len(lines)} line(s))"
        )


if __name__ == "__main__":
    run_server_tests(StreamingErrorTests, "STREAMING ERROR TERMINATION TESTS")
