"""Regression tests for the test helpers that wait out a throttled model registry.

A stub HTTP server replays lemond's /api/v1/pull responses; time.sleep is
recorded instead of slept, so no lemond is needed and the suite runs in seconds.
"""

import json
import os
import subprocess
import sys
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from unittest import mock

# server_cli2 imports `utils.server_base`; the tests must share that module object
# because the throttle budget is module-level state.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import server_cli2  # noqa: E402
from utils import server_base  # noqa: E402

THROTTLE_MESSAGE = (
    "Hugging Face API returned status 429 for unsloth/gemma-3-270m-it-GGUF"
)


def throttled(retry_after):
    body = {
        "error": THROTTLE_MESSAGE,
        "code": "registry_unavailable",
        "upstream_status_code": 429,
    }
    return 503, {"Retry-After": str(retry_after)}, json.dumps(body)


def sse(event, data):
    body = f"event: {event}\ndata: {json.dumps(data, sort_keys=True)}\n\n"
    return 200, {"Content-Type": "text/event-stream"}, body


OK = (200, {}, json.dumps({"status": "success"}))
GENERIC_500 = (500, {}, json.dumps({"error": "disk full"}))
SSE_THROTTLED = sse(
    "error",
    {"error": THROTTLE_MESSAGE, "code": "registry_unavailable", "retry_after": 30},
)
SSE_COMPLETE = sse("complete", {"status": "ok"})


class _StubHandler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", "0")))
        self.server.request_count += 1
        if self.server.replies:
            status, headers, body = self.server.replies.pop(0)
        else:
            status, headers, body = 418, {}, "stub has no reply queued"
        data = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        for name, value in headers.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(data)


class RegistryThrottleRetryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.stub = ThreadingHTTPServer(("127.0.0.1", 0), _StubHandler)
        cls.port = cls.stub.server_address[1]
        cls.url = f"http://127.0.0.1:{cls.port}/api/v1/pull"
        threading.Thread(target=cls.stub.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.stub.shutdown()
        cls.stub.server_close()

    def setUp(self):
        self.stub.replies = []
        self.stub.request_count = 0
        self.sleeps = []
        for patcher in (
            mock.patch.object(server_base.time, "sleep", self.sleeps.append),
            mock.patch.object(server_base, "_registry_throttle_waited", 0),
            mock.patch("builtins.print"),
        ):
            patcher.start()
            self.addCleanup(patcher.stop)

    def post_pull(self):
        return server_base.post_pull_with_registry_retry(
            self.url, {"model_name": "Tiny-Test-Model-GGUF"}
        )

    def stream_pull(self):
        server_base.pull_model_with_retry("Tiny-Test-Model-GGUF", port=self.port)

    def test_registry_unavailable_503_is_retried_until_success(self):
        self.stub.replies = [throttled(30), throttled(30), OK]
        response = self.post_pull()
        self.assertEqual(response.status_code, 200)
        self.assertEqual(self.stub.request_count, 3)
        self.assertEqual(self.sleeps, [30, 30])

    def test_generic_500_is_returned_without_retry(self):
        self.stub.replies = [GENERIC_500, OK]
        response = self.post_pull()
        self.assertEqual(response.status_code, 500)
        self.assertEqual(self.stub.request_count, 1)
        self.assertEqual(self.sleeps, [])

    def test_503_without_registry_code_is_returned_without_retry(self):
        self.stub.replies = [(503, {}, json.dumps({"error": "busy"})), OK]
        response = self.post_pull()
        self.assertEqual(response.status_code, 503)
        self.assertEqual(self.stub.request_count, 1)
        self.assertEqual(self.sleeps, [])

    def test_persistent_throttle_stops_at_the_budget(self):
        self.stub.replies = [throttled(30)] * 20
        response = self.post_pull()
        self.assertEqual(response.status_code, 503)
        self.assertEqual(sum(self.sleeps), server_base.REGISTRY_THROTTLE_BUDGET_SECONDS)
        self.assertEqual(self.stub.request_count, len(self.sleeps) + 1)

    def test_budget_is_shared_across_pulls_and_helpers(self):
        budget = server_base.REGISTRY_THROTTLE_BUDGET_SECONDS
        self.stub.replies = [throttled(200), throttled(200), OK, throttled(200)]
        self.assertEqual(self.post_pull().status_code, 200)
        self.assertEqual(self.sleeps, [200, budget - 200])

        self.assertEqual(self.post_pull().status_code, 503)
        self.assertEqual(self.stub.request_count, 4)

        self.stub.replies = [SSE_THROTTLED, SSE_COMPLETE]
        with self.assertRaises(AssertionError):
            self.stream_pull()
        self.assertEqual(self.stub.request_count, 5)
        self.assertEqual(sum(self.sleeps), budget)

    def test_streaming_pull_waits_on_the_shared_budget(self):
        self.stub.replies = [SSE_THROTTLED, SSE_THROTTLED, SSE_COMPLETE]
        self.stream_pull()
        self.assertEqual(self.stub.request_count, 3)
        self.assertEqual(self.sleeps, [30, 30])
        self.assertEqual(
            server_base.registry_throttle_budget_left(),
            server_base.REGISTRY_THROTTLE_BUDGET_SECONDS - 60,
        )

    def test_cli_pull_waits_on_the_shared_budget(self):
        throttled_cli = subprocess.CompletedProcess(
            [], 1, "", f"Error pulling model: {THROTTLE_MESSAGE}\n"
        )
        pulled = subprocess.CompletedProcess([], 0, "Model pulled successfully", "")
        with mock.patch.object(
            server_cli2,
            "run_cli_command",
            side_effect=[throttled_cli, throttled_cli, pulled],
        ):
            result = server_cli2.run_cli_pull_command_with_retry(["pull", "x"])
        self.assertEqual(result.returncode, 0)
        retry = server_base.REGISTRY_THROTTLE_RETRY_SECONDS
        self.assertEqual(self.sleeps, [retry, retry])
        self.assertEqual(
            server_base.registry_throttle_budget_left(),
            server_base.REGISTRY_THROTTLE_BUDGET_SECONDS - 2 * retry,
        )

    def test_cli_pull_stops_when_the_shared_budget_is_spent(self):
        server_base.take_registry_throttle_delay(
            server_base.REGISTRY_THROTTLE_BUDGET_SECONDS
        )
        throttled_cli = subprocess.CompletedProcess(
            [], 1, "", f"Error pulling model: {THROTTLE_MESSAGE}\n"
        )
        with mock.patch.object(
            server_cli2, "run_cli_command", side_effect=[throttled_cli] * 5
        ) as run:
            result = server_cli2.run_cli_pull_command_with_retry(["pull", "x"])
        self.assertEqual(result.returncode, 1)
        self.assertEqual(run.call_count, 1)
        self.assertEqual(self.sleeps, [])


class ThrottleMessageTests(unittest.TestCase):
    def test_registry_throttle_message(self):
        for text, expected in [
            (THROTTLE_MESSAGE, True),
            ("Hugging Face API returned status 503 for org/repo", True),
            ("Hugging Face API returned status 400 for org/repo", False),
            ("Hugging Face repository not found or not accessible: org/repo", False),
            ("", False),
        ]:
            with self.subTest(text=text):
                self.assertEqual(
                    server_base.is_registry_throttle_message(text), expected
                )

    def test_cli_transient_failure_classifier(self):
        for stderr, expected in [
            (f"Error pulling model: {THROTTLE_MESSAGE}", True),
            ("Error pulling model: Hugging Face API returned status 400 for x", False),
            ("Error pulling model: Hugging Face repository not found: x", False),
        ]:
            with self.subTest(stderr=stderr):
                result = subprocess.CompletedProcess([], 1, "", stderr)
                self.assertEqual(
                    server_cli2._is_transient_cli_pull_failure(result), expected
                )


if __name__ == "__main__":
    unittest.main()
