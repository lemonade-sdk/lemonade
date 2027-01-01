"""
Inference-agnostic endpoint tests for Lemonade Server.

Requires a Lemonade server to already be running on port 13305.
This test module does not start the server, and its inherited
`--cli-binary` argument is not used here.

Tests endpoints that don't require specific inference backends:
- /health
- /models
- /pull (including streaming mode)
- /delete
- /load (including save_options and recipe_options.json)
- /unload
- /system-info
- /stats
- /live

Usage:
    python server_endpoints.py
"""

import contextlib
import errno
import json
import os
import platform
import socket
import subprocess
import time
import unittest
import shutil
import tempfile
import uuid
import requests
from openai import NotFoundError
from prometheus_client.parser import text_string_to_metric_families

from utils.server_base import (
    ServerTestBase,
    run_server_tests,
    OpenAI,
    pull_model_with_retry,
    post_pull_with_registry_retry,
    _auth_headers,
)
from utils.test_models import (
    PORT,
    DELETE_TEST_MODEL,
    ENDPOINT_TEST_MODEL,
    MULTI_MODEL_QUATERNARY,
    MULTI_MODEL_TERTIARY,
    get_default_lemond_binary,
    SHARED_REPO_MODEL_A_NAME,
    SHARED_REPO_MODEL_A_CHECKPOINT,
    SHARED_REPO_MODEL_B_NAME,
    SHARED_REPO_MODEL_B_CHECKPOINT,
    TIMEOUT_MODEL_OPERATION,
    TIMEOUT_DEFAULT,
    USER_MODEL_MAIN_CHECKPOINT,
    USER_MODEL_NAME,
    USER_MODEL_TE_CHECKPOINT,
    USER_MODEL_VAE_CHECKPOINT,
    get_hf_cache_dir,
    get_hf_cache_dir_candidates,
)


def _resolve_lemond_binary():
    """Locate the lemond daemon binary for the duplicate-port test.

    Prefers the binary built alongside this checkout; falls back to whatever is
    on PATH. Returns None if neither exists so the test can skip cleanly rather
    than fail on a machine without a built daemon.
    """
    candidate = get_default_lemond_binary()
    if candidate and os.path.exists(candidate):
        return candidate
    return shutil.which("lemond")


def _pick_free_port():
    """Return an unused TCP port assigned by the OS on the IPv4 loopback.

    Binding to port 0 lets the kernel pick a free port; we read it back and
    close the socket immediately. Both lemond instances in the duplicate-port
    test target this port, which is independent of the suite's server on PORT.
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def _lemond_health_ok(port, headers):
    """True if lemond answers a 200 on /api/v1/health at the given port."""
    try:
        response = requests.get(
            f"http://localhost:{port}/api/v1/health",
            headers=headers,
            timeout=2,
        )
        return response.status_code == 200
    except requests.RequestException:
        return False


@contextlib.contextmanager
def _running_lemond(config=None, cache_prefix="lemond_test_", extra_env=None):
    """Spawn lemond on a free port with the given config.json body.

    Skips the calling test when no daemon binary is available. Yields
    (proc, port, headers, log_path) and terminates the daemon plus removes
    its cache directory on exit.
    """
    lemond_binary = _resolve_lemond_binary()
    if not lemond_binary:
        raise unittest.SkipTest("lemond binary not found (build it or add it to PATH)")

    headers = {}
    api_key = os.environ.get("LEMONADE_API_KEY")
    if api_key:
        headers["Authorization"] = f"Bearer {api_key}"

    port = _pick_free_port()
    cache_dir = tempfile.mkdtemp(prefix=cache_prefix)
    log_path = os.path.join(cache_dir, "lemond.log")
    with open(os.path.join(cache_dir, "config.json"), "w", encoding="utf-8") as f:
        json.dump({"config_version": 2, **(config or {})}, f)

    spawn_env = os.environ.copy()
    if extra_env:
        spawn_env.update(extra_env)

    proc = None
    try:
        with open(log_path, "w", encoding="utf-8") as log:
            proc = subprocess.Popen(
                [lemond_binary, cache_dir, "--port", str(port), "--no-broadcast"],
                stdout=log,
                stderr=subprocess.STDOUT,
                env=spawn_env,
            )
        yield proc, port, headers, log_path
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                _print_log_tail(log_path, "lemond did not exit within 10s of terminate")
                proc.kill()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    print(f"WARNING: lemond (pid {proc.pid}) not reaped 10s after kill")
        shutil.rmtree(cache_dir, ignore_errors=True)


def _print_log_tail(log_path, reason, lines=40):
    print(f"WARNING: {reason}; last {lines} lines of {log_path}:")
    try:
        with open(log_path, encoding="utf-8", errors="replace") as f:
            for line in f.readlines()[-lines:]:
                print(f"    {line.rstrip()}")
    except OSError as e:
        print(f"    (could not read log: {e})")


def _wait_until_healthy(proc, port, headers, timeout_s=60):
    """Poll /api/v1/health until lemond answers or the deadline expires."""
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        if _lemond_health_ok(port, headers):
            return True
        time.sleep(1)
    return False


class EndpointTests(ServerTestBase):
    """Tests for inference-agnostic endpoints."""

    # Track if model has been pulled (persists across tests)
    _model_pulled = False

    @classmethod
    def setUpClass(cls):
        """Set up class - verify server and ensure test model is pulled."""
        super().setUpClass()

        # Ensure the test model is pulled once for all tests
        cls._ensure_model_pulled()

    @classmethod
    def _ensure_model_pulled(cls):
        """Ensure the test model is pulled (only does work once)."""
        if cls._model_pulled:
            return

        print(f"\n[SETUP] Ensuring {ENDPOINT_TEST_MODEL} is pulled...")
        pull_model_with_retry(ENDPOINT_TEST_MODEL)
        print(f"[SETUP] {ENDPOINT_TEST_MODEL} is ready")
        cls._model_pulled = True

    def setUp(self):
        """Set up each test."""
        super().setUp()

    def _get_loaded_model_info(self, model_name):
        """Return loaded model info from /health for a model, or None."""
        health = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT).json()
        for model in health.get("all_models_loaded", []):
            if model["model_name"] == model_name:
                return model
        return None

    def _assert_loaded_model_pid(self, model_info):
        """Assert /health exposes a usable wrapped backend process ID."""
        self.assertIsNotNone(model_info, "Model should appear in /health")
        self.assertIn("pid", model_info)
        self.assertIsInstance(model_info["pid"], int)
        self.assertGreater(model_info["pid"], 0)

    def _assert_loaded_model_launch_command(self, model_info):
        """Assert /health exposes the command the wrapped backend was started with."""
        self.assertIsNotNone(model_info, "Model should appear in /health")
        self.assertIn("launch_command", model_info)
        command = model_info["launch_command"]
        self.assertIsInstance(command, list)
        self.assertGreater(len(command), 1)
        self.assertTrue(all(isinstance(part, str) for part in command))
        self.assertTrue(command[0], "Executable belongs at index 0")

        # The backend is started with a resolved on-disk path, so the checkpoint
        # file name has to appear somewhere in the arguments.
        checkpoint_file = model_info.get("checkpoint", "").split(":")[-1]
        if checkpoint_file:
            self.assertTrue(
                any(checkpoint_file in part for part in command),
                f"Checkpoint {checkpoint_file} missing from {command}",
            )

    def _parse_prometheus_text(self, body):
        """Validate Prometheus text format and return sample labels by metric name."""
        samples = {}
        for family in text_string_to_metric_families(body):
            self.assertTrue(family.name, "Metric family name should not be empty")
            self.assertTrue(family.documentation is not None)
            self.assertTrue(family.type, f"{family.name} should have a metric type")
            for sample in family.samples:
                float(sample.value)
                samples.setdefault(sample.name, []).append(sample.labels)

        return samples

    def test_000_endpoints_registered(self):
        """Verify all expected endpoints are registered on both v0 and v1."""
        valid_endpoints = [
            "chat/completions",
            "completions",
            "embeddings",
            "models",
            "models/check-updates",
            "responses",
            "pull",
            "registry/search",
            "pull/variants",
            "routing/validate",
            "delete",
            "load",
            "unload",
            "health",
            "stats",
            "system-info",
            "rerank",
            "reranking",
            "reranker",
            "audio/transcriptions",
            "images/generations",
            "install",
            "uninstall",
        ]

        session = requests.Session()

        # Ensure 404 for non-existent endpoint
        url = f"http://localhost:{PORT}/api/v0/nonexistent"
        response = session.head(url, timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 404)

        # Check that all endpoints are properly registered on both v0 and v1
        for endpoint in valid_endpoints:
            for version in ["v0", "v1"]:
                url = f"http://localhost:{PORT}/api/{version}/{endpoint}"
                response = session.head(url, timeout=TIMEOUT_DEFAULT)
                self.assertNotEqual(
                    response.status_code,
                    404,
                    f"Endpoint {endpoint} is not registered on {version}",
                )

        # POST-only routes should be probed with their actual method. httplib does
        # not synthesize HEAD responses for POST handlers.
        for endpoint in ["models/register"]:
            for version in ["v0", "v1"]:
                url = f"http://localhost:{PORT}/api/{version}/{endpoint}"
                response = session.post(url, json={}, timeout=TIMEOUT_DEFAULT)
                self.assertNotEqual(
                    response.status_code,
                    404,
                    f"POST endpoint {endpoint} is not registered on {version}",
                )

        session.close()

    def test_000a_register_model_definition_without_pull(self):
        """Register a user model definition without downloading its checkpoint."""
        canonical_name = f"user.RegisterEndpoint-{uuid.uuid4().hex[:8]}"
        checkpoint = "example/register-endpoint-test:Q4_K_M"
        try:
            response = requests.post(
                f"{self.base_url}/models/register",
                json={
                    "model_name": canonical_name,
                    "recipe": "llamacpp",
                    "checkpoint": checkpoint,
                    "labels": ["test-register-endpoint"],
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)

            body = response.json()
            self.assertEqual(body.get("status"), "success")
            self.assertEqual(body.get("canonical_model_name"), canonical_name)
            public_name = body.get("model_name")
            self.assertIsInstance(public_name, str)
            self.assertTrue(public_name)
            registered = body.get("model")
            self.assertIsInstance(registered, dict, f"echo of the row: {body}")
            self.assertEqual(registered.get("checkpoint"), checkpoint)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200, models_response.text)
            entry = next(
                (
                    model
                    for model in models_response.json()["data"]
                    if model["id"] == public_name
                ),
                None,
            )
            self.assertIsNotNone(entry, f"{public_name} missing from /models")
            self.assertEqual(entry.get("checkpoint"), checkpoint)
            self.assertEqual(entry.get("recipe"), "llamacpp")
            self.assertFalse(entry.get("downloaded"))
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_000b_register_keeps_cost_metadata(self):
        """Cost fields sent at registration are saved and listed on /models.
        /pull registers through the same path before it downloads."""
        canonical_name = f"user.CostMetadata-{uuid.uuid4().hex[:8]}"
        cost = {
            "cost_tier": "low",
            "cost_input_per_million": 0.25,
            "cost_output_per_million": 1.5,
            "latency_ms_hint": 120,
        }
        try:
            response = requests.post(
                f"{self.base_url}/models/register",
                json={
                    "model_name": canonical_name,
                    "recipe": "llamacpp",
                    "checkpoint": "example/cost-metadata-test:Q4_K_M",
                    **cost,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)
            public_name = response.json()["model_name"]

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200, models_response.text)
            entry = next(
                (
                    model
                    for model in models_response.json()["data"]
                    if model["id"] == public_name
                ),
                None,
            )
            self.assertIsNotNone(entry, f"{public_name} missing from /models")
            for key, value in cost.items():
                self.assertEqual(entry.get(key), value, f"{key} in {entry}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_001_live_endpoint(self):
        """Test the /live endpoint for load balancer health checks."""
        response = requests.get(
            f"http://localhost:{PORT}/live", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        print("[OK] /live endpoint returned 200")

    def test_002_health_endpoint(self):
        """Test the /health endpoint returns valid response with expected fields."""
        response = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        data = response.json()

        # Check required fields per docs/api/lemonade.md
        self.assertIn("status", data)
        self.assertEqual(data["status"], "ok")
        self.assertIn("all_models_loaded", data)
        self.assertIsInstance(data["all_models_loaded"], list)
        self.assertIn("max_models", data)

        # max_models should have llm, embedding, reranking keys
        max_models = data["max_models"]
        self.assertIn("llm", max_models)
        self.assertIn("embedding", max_models)
        self.assertIn("reranking", max_models)

        # telemetry should have enabled, and captures iff enabled is True
        self.assertIn("telemetry", data)
        telemetry = data["telemetry"]
        self.assertIn("enabled", telemetry)
        self.assertIsInstance(telemetry["enabled"], bool)
        if telemetry["enabled"]:
            self.assertIn("captures", telemetry)
            self.assertIsInstance(telemetry["captures"], list)
            for capture in telemetry["captures"]:
                self.assertIn(capture, ["inputs", "outputs", "thinking"])
        else:
            self.assertNotIn("captures", telemetry)

        print(
            f"[OK] /health endpoint response: status={data['status']}, models_loaded={len(data['all_models_loaded'])}"
        )

    def test_002_health_streaming_flags(self):
        """Test is_busy and is_streaming fields in /health response.

        Verifies:
        1. is_busy and is_streaming fields exist for loaded models
        2. Both fields are false when model is idle
        3. is_busy becomes true during inference (background thread polls aggressively)
        4. Both fields reset to false after streaming completes
        """
        import threading

        # Load the model first
        load_resp = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_resp.status_code, 200)

        # Verify is_busy and is_streaming fields exist in health response
        health = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT).json()
        loaded_model = None
        for model in health.get("all_models_loaded", []):
            if model["model_name"] == ENDPOINT_TEST_MODEL:
                loaded_model = model
                break

        self.assertIsNotNone(loaded_model, "Model should be loaded")
        self.assertIn("is_busy", loaded_model, "is_busy field should exist")
        self.assertIn("is_streaming", loaded_model, "is_streaming field should exist")
        self.assertIsInstance(loaded_model["is_busy"], bool)
        self.assertIsInstance(loaded_model["is_streaming"], bool)

        # When idle, both should be false
        self.assertFalse(loaded_model["is_busy"], "Model should not be busy when idle")
        self.assertFalse(
            loaded_model["is_streaming"], "Model should not be streaming when idle"
        )

        print("[OK] is_busy and is_streaming fields exist and are false when idle")

        # Background poller - polls aggressively until stopped
        captured_busy = threading.Event()
        stop_polling = threading.Event()

        def poll_for_busy():
            while not stop_polling.is_set():
                try:
                    h = requests.get(f"{self.base_url}/health", timeout=1).json()
                    for m in h.get("all_models_loaded", []):
                        if m["model_name"] == ENDPOINT_TEST_MODEL and m.get("is_busy"):
                            captured_busy.set()
                            return
                except Exception:
                    pass

        poll_thread = threading.Thread(target=poll_for_busy, daemon=True)
        poll_thread.start()

        # Make a streaming request
        with requests.post(
            f"{self.base_url}/chat/completions",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [
                    {
                        "role": "user",
                        "content": "Write a haiku about mountains, then another about rivers, then another about clouds.",
                    }
                ],
                "stream": True,
                "max_tokens": 150,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        ) as resp:
            self.assertEqual(resp.status_code, 200)
            for _ in resp.iter_lines():
                pass

        stop_polling.set()
        poll_thread.join(timeout=2)

        self.assertTrue(
            captured_busy.is_set(),
            "Expected to capture is_busy=True at least once during streaming",
        )
        print("[OK] Captured is_busy=True during streaming")

        # After completion, verify flags are reset
        time.sleep(0.3)  # Brief wait for state to settle
        health = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT).json()
        for model in health.get("all_models_loaded", []):
            if model["model_name"] == ENDPOINT_TEST_MODEL:
                self.assertFalse(
                    model.get("is_busy", True),
                    "is_busy should be false after request completes",
                )
                self.assertFalse(
                    model.get("is_streaming", True),
                    "is_streaming should be false after request completes",
                )
                break

        print("[OK] is_busy and is_streaming reset to false after request completes")

    def test_002_health_concurrent_streaming(self):
        """Test that concurrent streaming requests complete correctly.

        Verifies that after multiple concurrent streaming requests complete,
        the is_busy and is_streaming flags are correctly reset to false.

        Note: Testing the mid-stream state (is_streaming stays true while
        one request finishes but another continues) is timing-dependent.
        The implementation correctness is ensured by the atomic counter in
        end_backend_request() - we verify the observable end state here.
        """
        import threading
        import queue

        # Load the model
        load_resp = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_resp.status_code, 200)

        results = queue.Queue()

        def streaming_request(name):
            """Make a streaming request."""
            try:
                with requests.post(
                    f"{self.base_url}/chat/completions",
                    json={
                        "model": ENDPOINT_TEST_MODEL,
                        "messages": [
                            {"role": "user", "content": f"Say hi. Request {name}."}
                        ],
                        "stream": True,
                        "max_tokens": 10,
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                    stream=True,
                ) as resp:
                    chunk_count = 0
                    for _ in resp.iter_lines():
                        chunk_count += 1
                    results.put((name, "success", chunk_count))
            except Exception as e:
                results.put((name, "error", str(e)))

        # Start multiple concurrent streaming requests
        threads = []
        for i in range(3):
            t = threading.Thread(target=streaming_request, args=(f"R{i}",), daemon=True)
            threads.append(t)
            t.start()

        # Wait for all to complete
        for t in threads:
            t.join(timeout=60)

        # Verify all requests completed
        completed = []
        while not results.empty():
            completed.append(results.get_nowait())

        self.assertEqual(
            len(completed), 3, f"Expected 3 completed requests, got: {completed}"
        )
        for name, status, _ in completed:
            self.assertEqual(status, "success", f"Request {name} should succeed")

        # After ALL complete, flags should be false
        time.sleep(0.3)
        health = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT).json()
        for model in health.get("all_models_loaded", []):
            if model["model_name"] == ENDPOINT_TEST_MODEL:
                self.assertFalse(
                    model.get("is_streaming", True),
                    "is_streaming should be false after ALL streams complete",
                )
                self.assertFalse(
                    model.get("is_busy", True),
                    "is_busy should be false after ALL requests complete",
                )
                break

        print(
            "[OK] Concurrent streaming: flags reset correctly after all requests complete"
        )

    def test_002a_metrics_endpoint(self):
        """Test root-level /metrics returns Prometheus text and loaded model samples."""
        response = requests.get(
            f"http://localhost:{PORT}/metrics", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        self.assertIn("text/plain", response.headers.get("Content-Type", ""))
        body = response.text
        self.assertIn("# HELP lemonade_server_up", body)
        self.assertIn("# TYPE lemonade_server_up gauge", body)
        self.assertRegex(body, r"(?m)^lemonade_server_up 1(?:\.0+)?$")

        samples = self._parse_prometheus_text(body)
        self.assertIn("lemonade_server_up", samples)
        self.assertIn("lemonade_loaded_models", samples)
        self.assertIn("lemonade_max_loaded_models", samples)

        head_response = requests.head(
            f"http://localhost:{PORT}/metrics", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(head_response.status_code, 200)

        load_response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_response.status_code, 200)

        loaded_response = requests.get(
            f"http://localhost:{PORT}/metrics", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(loaded_response.status_code, 200)
        loaded_samples = self._parse_prometheus_text(loaded_response.text)
        self.assertIn("lemonade_model_info", loaded_samples)
        self.assertTrue(
            any(
                labels.get("model_name") == ENDPOINT_TEST_MODEL
                for labels in loaded_samples["lemonade_model_info"]
            ),
            "Loaded model should be exposed in lemonade_model_info",
        )
        print("[OK] /metrics returned Prometheus text with loaded model samples")

    def test_002b_cache_and_routing_metrics_series(self):
        """Cache-effectiveness and route-stability series exist in /metrics and /stats."""
        response = requests.get(
            f"http://localhost:{PORT}/metrics", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        body = response.text
        self.assertIn("# HELP lemonade_model_cache_tokens ", body)
        self.assertIn("# HELP lemonade_model_cache_tokens_total ", body)

        samples = self._parse_prometheus_text(body)
        for series in (
            "lemonade_cache_tokens_total",
            "lemonade_routing_decisions_total",
            "lemonade_routing_switches_total",
        ):
            self.assertIn(series, samples, f"{series} missing from /metrics")

        stats_response = requests.get(f"{self.base_url}/stats", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(stats_response.status_code, 200)
        stats = stats_response.json()
        for key in (
            "cache_tokens",
            "cache_tokens_total",
            "routing_decisions_total",
            "routing_switches_total",
        ):
            self.assertIn(key, stats, f"{key} missing from /stats")
        print("[OK] cache and routing telemetry series present in /metrics and /stats")

    def test_002c_system_stats_gpu_schema(self):
        """/system-stats reports a well-formed gpus[] with sane per-device values."""
        response = requests.get(
            f"{self.base_url}/system-stats", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()

        self.assertIn("gpus", data)
        self.assertIsInstance(data["gpus"], list)
        self.assertIn("primary_gpu_id", data)

        ids = set()
        for gpu in data["gpus"]:
            for field in ("id", "vendor", "name", "memory_type"):
                self.assertIn(field, gpu)
            self.assertNotIn(gpu["id"], ids, "duplicate GPU id")
            ids.add(gpu["id"])
            self.assertIn(gpu["memory_type"], ("shared", "dedicated", "unknown"))

            pct = gpu.get("gpu_percent")
            if pct is not None:
                self.assertGreaterEqual(pct, 0.0)
                self.assertLessEqual(pct, 100.0)

            total = gpu.get("memory_total_gb")
            used = gpu.get("memory_used_gb")
            if total is not None:
                self.assertGreaterEqual(total, 0.0)
            if used is not None:
                self.assertGreaterEqual(used, 0.0)
            if total is not None and used is not None:
                self.assertLessEqual(used, total + 1e-6)

        if data["gpus"]:
            self.assertIn(data["primary_gpu_id"], ids)

        # On a host that advertises an AMD GPU, system-stats must enumerate it.
        info = requests.get(
            f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT
        ).json()
        amd_available = any(
            dev.get("available") for dev in info.get("devices", {}).get("amd_gpu", [])
        )
        if amd_available:
            self.assertTrue(
                any(gpu["vendor"] == "amd" for gpu in data["gpus"]),
                "AMD GPU advertised in system-info but absent from system-stats",
            )
        print(f"[OK] /system-stats reported {len(data['gpus'])} GPU(s)")

    def test_002d_system_stats_npu_percent(self):
        """/system-stats reports npu_percent as a percentage or null."""
        response = requests.get(
            f"{self.base_url}/system-stats", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()

        self.assertIn("npu_percent", data)
        npu = data["npu_percent"]
        if npu is not None:
            self.assertIsInstance(npu, (int, float))
            self.assertGreaterEqual(npu, 0.0)
            self.assertLessEqual(npu, 100.0)

        # On Windows, AMD GPU load and NPU load come from the same PDH GPU Engine
        # counter, so an AMD GPU reading proves the counter works; with that, an
        # NPU advertised in system-info must be measurable. Without it, null is
        # the documented result. Linux can legitimately be null (an old amdxdna
        # driver, or no access to /dev/accel).
        engine_counter_works = any(
            gpu.get("vendor") == "amd" and gpu.get("gpu_percent") is not None
            for gpu in data.get("gpus", [])
        )
        if platform.system() == "Windows" and engine_counter_works:
            info = requests.get(
                f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT
            ).json()
            npu_info = info.get("devices", {}).get("amd_npu", {})
            if npu_info.get("available"):
                self.assertIsNotNone(
                    npu,
                    "AMD NPU advertised in system-info and the PDH GPU Engine "
                    "counter works, but npu_percent is null",
                )
        print(f"[OK] /system-stats npu_percent={npu}")

    def test_003_models_list(self):
        """Test listing available models via /models endpoint."""
        # Model is already pulled in setUpClass
        response = requests.get(f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertIn("data", data)
        self.assertGreater(
            len(data["data"]),
            0,
            "Models list should not be empty after pulling a model",
        )

        # Verify model structure per docs/api/openai.md
        model = data["data"][0]
        self.assertIn("id", model)
        self.assertIn("object", model)
        self.assertEqual(model["object"], "model")

        # Verify our pulled model is in the list
        model_ids = [m["id"] for m in data["data"]]
        self.assertIn(ENDPOINT_TEST_MODEL, model_ids)

        # checkpoint_status[] and update_available are part of the row contract.
        pulled = next(m for m in data["data"] if m["id"] == ENDPOINT_TEST_MODEL)
        self.assertIsInstance(pulled.get("checkpoint_status"), list)
        self.assertTrue(
            any(
                entry.get("type") == "main"
                and entry.get("present") is True
                and entry.get("required") is True
                for entry in pulled["checkpoint_status"]
            ),
            f"downloaded model reports its main checkpoint: {pulled['checkpoint_status']}",
        )
        # Filesystem paths are opt-in on every listing surface, as they are on
        # /models/{id}/files.
        self.assertFalse(
            any("path" in entry for entry in pulled["checkpoint_status"]),
            f"the default listing discloses paths: {pulled['checkpoint_status']}",
        )
        opted_in = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}?include_paths=true",
            timeout=TIMEOUT_DEFAULT,
        ).json()
        self.assertTrue(
            any(
                entry.get("type") == "main" and entry.get("path")
                for entry in opted_in.get("checkpoint_status", [])
            ),
            f"include_paths=true answers where the checkpoint is: "
            f"{opted_in.get('checkpoint_status')}",
        )
        self.assertIsInstance(pulled.get("update_available"), bool)

        print(f"[OK] /models returned {len(data['data'])} downloaded models")

    def test_004_models_list_show_all(self):
        """Test that show_all=true returns more models than default."""
        # Get only downloaded models (default)
        response_default = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response_default.status_code, 200)
        downloaded_count = len(response_default.json()["data"])

        # Get all models including not-yet-downloaded
        response_all = requests.get(
            f"{self.base_url}/models?show_all=true", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response_all.status_code, 200)
        all_count = len(response_all.json()["data"])

        # show_all should return more models than default (catalog is larger than downloaded)
        self.assertGreater(
            all_count,
            downloaded_count,
            "Catalog should have more models than downloaded",
        )
        print(f"[OK] /models: downloaded={downloaded_count}, catalog={all_count}")

    def test_004a_registry_search_validation(self):
        # Registry search validates locally without contacting a provider.
        missing_query = requests.get(
            f"{self.base_url}/registry/search", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(missing_query.status_code, 400)

        bad_source = requests.get(
            f"{self.base_url}/registry/search",
            params={"query": "qwen", "source": "unknown"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(bad_source.status_code, 400)
        self.assertIn("Unsupported model source", bad_source.text)

        bad_limit = requests.get(
            f"{self.base_url}/registry/search",
            params={"query": "qwen", "source": "modelscope", "limit": 0},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(bad_limit.status_code, 400)
        self.assertIn("limit", bad_limit.text)

        malformed_limit = requests.get(
            f"{self.base_url}/registry/search",
            params={"query": "qwen", "source": "modelscope", "limit": "12x"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(malformed_limit.status_code, 400)
        self.assertIn("limit", malformed_limit.text)

        bad_format = requests.get(
            f"{self.base_url}/registry/search",
            params={"query": "qwen", "source": "modelscope", "format": "safetensors"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(bad_format.status_code, 400)
        self.assertIn("format", bad_format.text)

    def test_005_models_retrieve(self):
        """Test retrieving a specific model by ID with extended fields."""
        client = self.get_openai_client()

        # Get a model from the list first
        models = client.models.list()
        self.assertGreater(len(models.data), 0)

        test_model = models.data[0]
        model = client.models.retrieve(test_model.id)

        self.assertEqual(model.id, test_model.id)

        # Check extended fields per docs/api/openai.md
        self.assertTrue(hasattr(model, "checkpoint") or "checkpoint" in str(model))

        print(f"[OK] Retrieved model: {model.id}")

    def test_006_models_retrieve_not_found(self):
        """Test that retrieving non-existent model returns NotFoundError."""
        client = self.get_openai_client()

        with self.assertRaises(NotFoundError):
            client.models.retrieve("non-existent-model-xyz-123")

        print("[OK] NotFoundError raised for non-existent model")

    def _retrieve_model_json(self, model=ENDPOINT_TEST_MODEL):
        """Fetch one model entry. The OpenAI SDK object does not expose
        context_length, so read the raw JSON."""
        response = requests.get(
            f"{self.base_url}/models/{model}", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200, response.text)
        return response.json()

    def _unload_for_configured_context(self):
        """Unload first: a loaded model reports its own size, which outranks
        the configured value these tests check."""
        requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

    def test_006a_context_length_uses_explicit_ctx_size(self):
        """An explicit per-model ctx_size is what context_length reports."""
        self._snapshot_options()
        self._unload_for_configured_context()
        self._reset_options()

        requests.post(
            self._options_url(), json={"ctx_size": 8192}, timeout=TIMEOUT_DEFAULT
        )

        model = self._retrieve_model_json()
        self.assertEqual(
            model.get("context_length"),
            8192,
            "context_length should match the explicitly saved ctx_size",
        )

        print("[OK] context_length reflects an explicit ctx_size")

    def test_006b_context_length_inherits_global_ctx_size(self):
        """With nothing saved on the model, context_length follows the global."""
        original_ctx_size = requests.get(
            f"{self.internal_url}/config", timeout=TIMEOUT_DEFAULT
        ).json()["ctx_size"]
        self._snapshot_options()
        self.addCleanup(self._set_global_ctx_size, original_ctx_size)

        self._unload_for_configured_context()
        self._reset_options()
        self._set_global_ctx_size(4096)

        model = self._retrieve_model_json()
        self.assertEqual(
            model.get("context_length"),
            4096,
            "context_length should inherit the server-wide ctx_size",
        )

        print("[OK] context_length inherits the global ctx_size")

    def test_006c_context_length_never_reports_a_sentinel(self):
        """ctx_size=-1 means "size automatically" and must never be returned."""
        self._snapshot_options()
        self._unload_for_configured_context()
        self._reset_options()

        requests.post(
            self._options_url(), json={"ctx_size": -1}, timeout=TIMEOUT_DEFAULT
        )

        model = self._retrieve_model_json()
        context_length = model.get("context_length")
        self.assertIsNotNone(
            context_length,
            "context_length should still be present when ctx_size is automatic",
        )
        self.assertGreater(
            context_length,
            0,
            "context_length must never surface the -1 auto sentinel",
        )

        print(
            f"[OK] context_length with automatic ctx_size resolved to {context_length}"
        )

    def test_006d_context_length_agrees_between_list_and_retrieve(self):
        """The list and retrieve endpoints must report the same value."""
        response = requests.get(f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        listed = {m["id"]: m for m in response.json()["data"]}
        self.assertIn(ENDPOINT_TEST_MODEL, listed)

        for model_id, entry in listed.items():
            if "context_length" in entry:
                self.assertGreater(
                    entry["context_length"],
                    0,
                    f"{model_id} reported a non-positive context_length",
                )

        self.assertEqual(
            listed[ENDPOINT_TEST_MODEL].get("context_length"),
            self._retrieve_model_json().get("context_length"),
            "list and retrieve should report the same context_length",
        )

        print("[OK] context_length agrees across /models and /models/{id}")

    def test_006e_context_length_resolves_user_alias(self):
        """An alias and its loaded target must report the same context length."""
        alias_name = "test-context-length-alias"
        loaded_ctx_size = 3072

        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )

        try:
            add_res = requests.post(
                f"{self.internal_url}/aliases",
                json={"alias": alias_name, "target": ENDPOINT_TEST_MODEL},
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(add_res.status_code, 200, add_res.text)

            load_res = requests.post(
                f"{self.base_url}/load",
                json={
                    "model_name": ENDPOINT_TEST_MODEL,
                    "ctx_size": loaded_ctx_size,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(load_res.status_code, 200, load_res.text)

            list_res = requests.get(f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(list_res.status_code, 200, list_res.text)
            listed = {model["id"]: model for model in list_res.json()["data"]}

            self.assertIn(ENDPOINT_TEST_MODEL, listed)
            self.assertIn(alias_name, listed)
            self.assertEqual(
                listed[ENDPOINT_TEST_MODEL].get("context_length"), loaded_ctx_size
            )
            self.assertEqual(
                listed[alias_name].get("context_length"),
                listed[ENDPOINT_TEST_MODEL].get("context_length"),
            )
            self.assertEqual(
                self._retrieve_model_json(alias_name).get("context_length"),
                listed[ENDPOINT_TEST_MODEL].get("context_length"),
            )
        finally:
            delete_res = requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(alias_name)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertIn(delete_res.status_code, (200, 404), delete_res.text)

        print("[OK] context_length resolves user aliases")

    def test_007_pull_model_non_streaming(self):
        """Test pulling/downloading a model (non-streaming mode)."""
        # First delete model if it exists to ensure we're actually testing pull
        delete_response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": DELETE_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        # 200 = deleted, 422 = not found (both are acceptable)
        self.assertIn(delete_response.status_code, [200, 422])

        # Verify model is not in downloaded list
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertNotIn(
            DELETE_TEST_MODEL, model_ids, "Model should be deleted before pull test"
        )

        # Now pull the model
        response = post_pull_with_registry_retry(
            f"{self.base_url}/pull",
            {"model_name": DELETE_TEST_MODEL, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertIn("status", data)
        self.assertEqual(data["status"], "success")

        # Verify model is now in downloaded list
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertIn(
            DELETE_TEST_MODEL, model_ids, "Model should be downloaded after pull"
        )

        print(f"[OK] Pull (non-streaming): model={DELETE_TEST_MODEL}")

    def test_007a_pull_keeps_cost_metadata(self):
        """Cost fields sent with /pull are saved with the model it registers."""
        canonical_name = f"user.CostPull-{uuid.uuid4().hex[:8]}"
        cost = {
            "cost_tier": "medium",
            "cost_input_per_million": 0.5,
            "cost_output_per_million": 2.0,
            "latency_ms_hint": 300,
        }
        try:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "recipe": "llamacpp",
                    "checkpoint": USER_MODEL_TE_CHECKPOINT,
                    "stream": False,
                    **cost,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200, models_response.text)
            entry = next(
                model
                for model in models_response.json()["data"]
                if model["id"] in (canonical_name, canonical_name.removeprefix("user."))
            )
            for key, value in cost.items():
                self.assertEqual(entry.get(key), value, f"{key} in {entry}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_008_pull_model_streaming(self):
        """Test pulling a model with streaming progress events."""
        # First delete model to ensure we're actually testing pull
        delete_response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": DELETE_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertIn(delete_response.status_code, [200, 422])

        # Pull with streaming
        response = requests.post(
            f"{self.base_url}/pull",
            json={"model_name": DELETE_TEST_MODEL, "stream": True},
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        # Parse SSE events
        events_received = []
        complete_received = False

        for line in response.iter_lines():
            if line:
                line_str = line.decode("utf-8")
                if line_str.startswith("event:"):
                    event_type = line_str.split(":", 1)[1].strip()
                    events_received.append(event_type)
                    if event_type == "complete":
                        complete_received = True

        # Should have received progress and complete events
        self.assertTrue(
            complete_received
            or "progress" in events_received
            or len(events_received) > 0,
            f"Expected streaming events, got: {events_received}",
        )

        # Verify model is now in downloaded list
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertIn(
            DELETE_TEST_MODEL,
            model_ids,
            "Model should be downloaded after streaming pull",
        )

        print(f"[OK] Pull (streaming): received events: {set(events_received)}")

    def test_008b_inference_pulls_missing_model(self):
        """Inference on a registered model that is not downloaded pulls it first."""
        delete_response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertIn(delete_response.status_code, [200, 422])

        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        model_ids = [m["id"] for m in models_response.json()["data"]]
        self.assertNotIn(
            ENDPOINT_TEST_MODEL,
            model_ids,
            "Model should be deleted before the inference request",
        )

        response = requests.post(
            f"{self.base_url}/chat/completions",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "hi"}],
                "max_tokens": 5,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assertTrue(response.json()["choices"])

        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        model_ids = [m["id"] for m in models_response.json()["data"]]
        self.assertIn(
            ENDPOINT_TEST_MODEL,
            model_ids,
            "Model should be downloaded after the inference request",
        )

        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )

        print(f"[OK] Inference pulled missing model: {ENDPOINT_TEST_MODEL}")

    def test_009_load_model_basic(self):
        """Test loading a model into memory."""
        # Model is already pulled (setUpClass or previous pull tests)
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertEqual(data["status"], "success")

        # Verify model is loaded via health endpoint and exposes backend PID
        loaded_model = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_model)
        self._assert_loaded_model_launch_command(loaded_model)

        print(f"[OK] Loaded model: {ENDPOINT_TEST_MODEL}")

    def test_010_load_model_with_options(self):
        """Test loading a model with custom options (ctx_size, llamacpp_backend, llamacpp_args)."""
        # Load with custom options (reloads only if options differ from current)
        custom_ctx_size = 2048
        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "ctx_size": custom_ctx_size,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        # Verify options were applied via health endpoint
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        health_data = health_response.json()

        # Find our model in loaded models
        loaded_model = None
        for m in health_data.get("all_models_loaded", []):
            if m["model_name"] == ENDPOINT_TEST_MODEL:
                loaded_model = m
                break

        self.assertIsNotNone(
            loaded_model, f"Model {ENDPOINT_TEST_MODEL} should be loaded"
        )

        # Check recipe_options contains our ctx_size
        recipe_options = loaded_model.get("recipe_options", {})
        if "ctx_size" in recipe_options:
            self.assertEqual(recipe_options["ctx_size"], custom_ctx_size)

        print(f"[OK] Loaded model with ctx_size={custom_ctx_size}")

    def test_010b_load_model_with_no_mmproj(self):
        """--no-mmproj is accepted in llamacpp_args and suppresses --mmproj."""
        self.addCleanup(
            requests.post,
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL, "llamacpp_args": None},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "llamacpp_args": "--no-mmproj",
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        loaded_model = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_launch_command(loaded_model)
        command = loaded_model["launch_command"]
        self.assertIn("--no-mmproj", command)
        self.assertNotIn("--mmproj", command)
        print("[OK] Loaded model with --no-mmproj")

    def test_011_load_model_save_options(self):
        """Test save_options=true saves settings to recipe_options.json."""
        custom_ctx_size = 4096
        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "ctx_size": custom_ctx_size,
                "save_options": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        model_info_response = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(model_info_response.status_code, 200)

        model_info = model_info_response.json()
        self.assertIn("recipe_options", model_info)
        self.assertEqual(
            model_info["recipe_options"].get("ctx_size"),
            custom_ctx_size,
            f"Expected saved ctx_size={custom_ctx_size} in model info recipe_options",
        )
        print(f"[OK] Verified saved ctx_size={custom_ctx_size} via model info")

    def test_012_load_uses_saved_options(self):
        """Test that load reads previously saved options from recipe_options.json."""
        self._snapshot_options()

        # First, save options with a specific ctx_size
        custom_ctx_size = 3072
        requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "ctx_size": custom_ctx_size,
                "save_options": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Unload the model so we can reload it fresh
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )

        # Load again WITHOUT specifying ctx_size - should use saved value from recipe_options.json
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        # Verify via health
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        health_data = health_response.json()

        for m in health_data.get("all_models_loaded", []):
            if m["model_name"] == ENDPOINT_TEST_MODEL:
                recipe_options = m.get("recipe_options", {})
                if "ctx_size" in recipe_options:
                    self.assertEqual(
                        recipe_options["ctx_size"],
                        custom_ctx_size,
                        "Should use saved ctx_size from recipe_options.json",
                    )
                    print(f"[OK] Load used saved ctx_size={custom_ctx_size}")
                break

    def test_012a_load_idempotent_same_options(self):
        """Test that /load is idempotent: loading an already-loaded model with
        the same options is a no-op (no eviction or reload).

        Uses the wrapped backend process ID as the proof signal: a no-op
        /load keeps the same backend process, while an eviction/reload starts
        a different process."""
        # Ensure model is loaded (this may take seconds for the initial load)
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        loaded_before = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_before)

        # Second /load with the same options — should be a no-op
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        loaded_after = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_after)

        self.assertEqual(
            loaded_after["pid"],
            loaded_before["pid"],
            "Idempotent /load should keep the same wrapped backend process",
        )
        print(
            f"[OK] Idempotent /load with same options kept PID "
            f"{loaded_after['pid']}"
        )

    def test_012b_load_reloads_on_option_change(self):
        """Test that /load evicts and reloads when options differ.

        The changed PID proves the wrapped backend process was replaced."""
        # Ensure model is loaded with default options (no ctx_size override)
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        loaded_before = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_before)
        opts_before = loaded_before.get("recipe_options", {})
        self.assertNotEqual(
            opts_before.get("ctx_size"),
            2048,
            "Precondition: model should not already have ctx_size=2048",
        )

        # Load again with different options
        custom_ctx = 2048
        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL, "ctx_size": custom_ctx},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        loaded_after = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_after)
        opts_after = loaded_after.get("recipe_options", {})
        self.assertEqual(
            opts_after.get("ctx_size"),
            custom_ctx,
            "Option-change /load should reload with new options",
        )
        self.assertNotEqual(
            loaded_after["pid"],
            loaded_before["pid"],
            "Option-change /load should replace the wrapped backend process",
        )

        print(
            f"[OK] /load with different options replaced PID "
            f"{loaded_before['pid']} -> {loaded_after['pid']} "
            f"(ctx_size={custom_ctx})"
        )

    def test_012c_load_noop_when_already_loaded_by_inference(self):
        """Regression test for #1603: /load after an inference-triggered
        auto-load should no-op, not evict and reload the model.

        The old code did is_model_loaded() → unload → load as separate
        mutex acquisitions in handle_load, so a /load arriving after
        auto-load completed would always evict and reload (~90s for large
        models). The fix makes this decision atomic inside load_mutex_.

        We make this deterministic by loading via inference first (wait
        for completion), then calling /load. The wrapped backend process ID
        proves whether a reload occurred."""
        # Ensure clean slate
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )

        # Load the model via inference (triggers auto_load_model_if_needed)
        inference_response = requests.post(
            f"{self.base_url}/chat/completions",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "hi"}],
                "max_tokens": 5,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(inference_response.status_code, 200)
        loaded_before = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_before)

        # Now /load the same model — should no-op, not evict+reload
        load_response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load_response.status_code, 200)

        loaded_after = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self._assert_loaded_model_pid(loaded_after)
        self.assertEqual(
            loaded_after["pid"],
            loaded_before["pid"],
            "/load after auto-load should keep the same wrapped backend process",
        )

        print(
            f"[OK] /load after auto-load was a no-op and kept PID "
            f"{loaded_after['pid']}"
        )

    def _options_url(self, model=ENDPOINT_TEST_MODEL):
        return f"{self.base_url}/models/{model}/options"

    def _reset_options(self, model=ENDPOINT_TEST_MODEL):
        """Erase the model's recipe_options.json entry and return the response."""
        return requests.delete(self._options_url(model), timeout=TIMEOUT_DEFAULT)

    def _snapshot_options(self, model=ENDPOINT_TEST_MODEL):
        """Register a cleanup restoring the model's saved options as they are now.

        Saved options outlive the test that wrote them, and outlive this whole
        suite: several suites share one server, so a test that persists an
        option has to put it back.
        """
        saved = requests.get(self._options_url(model), timeout=TIMEOUT_DEFAULT).json()[
            "saved"
        ]
        self.addCleanup(self._restore_options, saved, model)

    def _restore_options(self, saved, model=ENDPOINT_TEST_MODEL):
        self._reset_options(model)
        if saved:
            requests.post(self._options_url(model), json=saved, timeout=TIMEOUT_DEFAULT)

    def _set_global_ctx_size(self, ctx_size):
        """Set the server-wide default context size."""
        response = requests.post(
            f"{self.internal_url}/set",
            json={"ctx_size": ctx_size},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

    def _set_global_llamacpp_args(self, args):
        """Set the server-wide llama.cpp custom arguments."""
        response = requests.post(
            f"{self.internal_url}/set",
            json={"llamacpp_args": args},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

    def test_012la_load_null_transiently_clears_saved_args(self):
        """Explicit null skips a saved *_args value for one load only."""
        self._snapshot_options()
        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self._reset_options()

        response = requests.post(
            self._options_url(),
            json={"llamacpp_args": "--threads 1"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "llamacpp_args": None,
                "save_options": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        loaded = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self.assertIsNotNone(loaded)
        loaded_args = loaded.get("recipe_options", {}).get("llamacpp_args", "")
        self.assertNotIn("--threads 1", loaded_args)

        saved = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()[
            "saved"
        ]
        self.assertEqual(saved.get("llamacpp_args"), "--threads 1")

    def test_012lb_load_null_keeps_other_saved_keys(self):
        """A tombstone masks only its key; unrelated saved settings still apply."""
        self._snapshot_options()
        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self._reset_options()

        response = requests.post(
            self._options_url(),
            json={"llamacpp_args": "--threads 1", "ctx_size": 3072},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

        response = requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL, "llamacpp_args": None},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        loaded = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self.assertIsNotNone(loaded)
        recipe_options = loaded.get("recipe_options", {})
        self.assertNotIn("--threads 1", recipe_options.get("llamacpp_args", ""))
        self.assertEqual(recipe_options.get("ctx_size"), 3072)

        saved = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()[
            "saved"
        ]
        self.assertEqual(saved.get("llamacpp_args"), "--threads 1")
        self.assertEqual(saved.get("ctx_size"), 3072)

    def test_012lc_load_request_args_replace_saved_args_layer(self):
        """Concrete *_args requests replace the saved same-key layer."""
        self._snapshot_options()
        config = requests.get(
            f"{self.internal_url}/config", timeout=TIMEOUT_DEFAULT
        ).json()
        original_global_args = config.get("llamacpp", {}).get("args", "")
        self.addCleanup(self._set_global_llamacpp_args, original_global_args)
        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self._reset_options()
        self._set_global_llamacpp_args("")

        response = requests.post(
            self._options_url(),
            json={
                "llamacpp_args": "--threads 1 --threads-batch 1",
                "merge_args": True,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "llamacpp_args": "--threads 2",
                "merge_args": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        loaded = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self.assertIsNotNone(loaded)
        loaded_args = loaded.get("recipe_options", {}).get("llamacpp_args", "")
        self.assertIn("--threads 2", loaded_args)
        self.assertNotIn("--threads-batch 1", loaded_args)
        self.assertNotIn("--threads 1 ", loaded_args + " ")

        saved = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()[
            "saved"
        ]
        self.assertEqual(
            saved.get("llamacpp_args"),
            "--threads 1 --threads-batch 1",
            "Transient /load must not rewrite the saved args layer",
        )

    def test_012ld_load_ctx_size_minus_one_remains_explicit_auto(self):
        """ctx_size=-1 is a concrete auto value, not a transient tombstone."""
        self._snapshot_options()
        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self._reset_options()

        response = requests.post(
            self._options_url(),
            json={"ctx_size": 3072},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "ctx_size": -1,
                "save_options": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        options = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()
        self.assertEqual(options["saved"].get("ctx_size"), -1)
        self.assertEqual(options["effective"].get("ctx_size"), -1)

    def test_012le_load_request_args_still_merge_global_args(self):
        """Request *_args skips saved same-key but still merges lower global args."""
        self._snapshot_options()
        config = requests.get(
            f"{self.internal_url}/config", timeout=TIMEOUT_DEFAULT
        ).json()
        original_global_args = config.get("llamacpp", {}).get("args", "")
        self.addCleanup(self._set_global_llamacpp_args, original_global_args)
        self.addCleanup(
            requests.post,
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self._reset_options()
        self._set_global_llamacpp_args("--load-mode none --threads 1")

        response = requests.post(
            self._options_url(),
            json={
                "llamacpp_args": "--threads-batch 1",
                "merge_args": True,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)

        response = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "llamacpp_args": "--threads 2",
                "merge_args": True,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        loaded = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
        self.assertIsNotNone(loaded)
        loaded_args = loaded.get("recipe_options", {}).get("llamacpp_args", "")
        self.assertIn("--threads 2", loaded_args)
        self.assertIn("--load-mode none", loaded_args)
        self.assertNotIn("--threads-batch 1", loaded_args)
        self.assertNotIn("--threads 1 ", loaded_args + " ")

    def test_012m_model_options_save_without_loading(self):
        """POST /models/{id}/options persists options without loading the model."""
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.addCleanup(self._reset_options)
        self.assertEqual(self._reset_options().status_code, 200)

        before = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT)
        self.assertEqual(before.status_code, 200)
        self.assertEqual(before.json()["saved"], {})

        # model_name mirrors what `effective` reports, so the whole object can
        # be replayed against /load or back here; it must not be persisted.
        response = requests.post(
            self._options_url(),
            json={"ctx_size": 8192, "model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertEqual(data["saved"], {"ctx_size": 8192})
        self.assertEqual(data["effective"]["ctx_size"], 8192)
        self.assertEqual(data["effective"]["model_name"], ENDPOINT_TEST_MODEL)

        # The save must be visible to /models/{id} without a load having happened
        model_info = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}", timeout=TIMEOUT_DEFAULT
        ).json()
        self.assertEqual(model_info["recipe_options"].get("ctx_size"), 8192)

        health = requests.get(f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT).json()
        loaded = [m["model_name"] for m in health.get("all_models_loaded", [])]
        self.assertNotIn(
            ENDPOINT_TEST_MODEL,
            loaded,
            "Saving options must not load the model",
        )

        self._reset_options()
        print("[OK] Saved recipe options without loading the model")

    def test_012o_model_options_merge_and_delete(self):
        """POST merges into the saved entry; null clears a key; DELETE erases it all."""
        self.addCleanup(self._reset_options)
        self._reset_options()
        defaults = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()[
            "defaults"
        ]

        requests.post(
            self._options_url(), json={"ctx_size": 4096}, timeout=TIMEOUT_DEFAULT
        )
        merged = requests.post(
            self._options_url(),
            json={"llamacpp_args": "--load-mode none"},
            timeout=TIMEOUT_DEFAULT,
        ).json()
        self.assertEqual(merged["saved"].get("ctx_size"), 4096)
        self.assertEqual(merged["saved"].get("llamacpp_args"), "--load-mode none")

        # Clearing one key leaves the other alone
        partial = requests.post(
            self._options_url(), json={"llamacpp_args": ""}, timeout=TIMEOUT_DEFAULT
        ).json()
        self.assertEqual(partial["saved"], {"ctx_size": 4096})

        # null clears a key too, and the model falls back through the chain
        cleared_key = requests.post(
            self._options_url(), json={"ctx_size": None}, timeout=TIMEOUT_DEFAULT
        ).json()
        self.assertEqual(cleared_key["saved"], {})
        self.assertEqual(
            cleared_key["effective"]["ctx_size"],
            defaults["ctx_size"],
            "Clearing an option should fall back to the default chain",
        )

        requests.post(
            self._options_url(), json={"ctx_size": 4096}, timeout=TIMEOUT_DEFAULT
        )
        cleared = self._reset_options()
        self.assertEqual(cleared.status_code, 200)
        self.assertEqual(cleared.json()["saved"], {})
        self.assertEqual(cleared.json()["effective"], cleared.json()["defaults"])

        print("[OK] Options merge on POST, clear on null, and are erased by DELETE")

    def test_012p_model_options_rejects_invalid_input(self):
        """Unknown, wrong-recipe, wrong-typed, and unsettable options are refused."""
        self.addCleanup(self._reset_options)
        self._reset_options()

        reported = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()
        self.assertNotIn(
            "pinned",
            reported["effective"],
            "pinned is live-process state, so this endpoint must not report it",
        )

        for body in (
            {"nonsense": 1},  # not an option at all
            {"steps": 30},  # sd-cpp option on an llamacpp model
            {"ctx_size": "big"},  # wrong type
            {"ctx_size": "8192"},  # numeric, but still a string
            {"ctx_size": ""},  # strings never clear ctx_size; only null does
            {"ctx_size": "auto"},  # -1 is the one spelling of automatic
            {"ctx_size": -5},  # out of range: only -1 is a valid negative
            {"ctx_size": 0},  # only -1 auto-resolves; 0 reaches the backend
            {"ctx_size": 4096.5},  # not a whole number
            {"auto_evict": "sometimes"},  # wrong type for a null-default option
            {"evict_idle_timeout": 600.5},  # fractional value for a whole-number option
            # Live-process state, owned by /load and /internal/pin
            {"pinned": True},
        ):
            response = requests.post(
                self._options_url(), json=body, timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(response.status_code, 400, f"Expected 400 for body {body}")
            self.assertIn("error", response.json())

        # Numeric literals no int64 can hold. The first overflows a double,
        # which the JSON parser reports as a distinct error class; the second
        # would wrap to -1 and read as "size it automatically".
        for raw_body in ('{"ctx_size": 1e400}', '{"ctx_size": 18446744073709551615}'):
            response = requests.post(
                self._options_url(),
                data=raw_body,
                headers={"Content-Type": "application/json"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                response.status_code, 400, f"Expected 400 for body {raw_body}"
            )
            self.assertIn("error", response.json())

        # Nothing was persisted by any of the rejected requests
        self.assertEqual(
            requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()["saved"],
            {},
        )

        not_found = requests.get(
            self._options_url(model="ThisModelDoesNotExist"), timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(not_found.status_code, 404)

        print("[OK] Model options endpoint rejects invalid input")

    def test_012r_model_options_explicit_auto_beats_global(self):
        """ctx_size=-1 is saved as automatic and overrides a global ctx_size.

        Clearing the option is not enough on its own: the model then inherits
        whatever the server-wide ctx_size is. Saving -1 is what says "size this
        one model from available memory regardless".
        """
        original_ctx_size = requests.get(
            f"{self.internal_url}/config", timeout=TIMEOUT_DEFAULT
        ).json()["ctx_size"]
        self.addCleanup(self._reset_options)
        self.addCleanup(self._set_global_ctx_size, original_ctx_size)
        self._reset_options()

        self._set_global_ctx_size(8192)

        inherited = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()
        self.assertEqual(
            inherited["effective"]["ctx_size"],
            8192,
            "With nothing saved, the model should inherit the global ctx_size",
        )

        data = requests.post(
            self._options_url(), json={"ctx_size": -1}, timeout=TIMEOUT_DEFAULT
        ).json()
        self.assertEqual(
            data["saved"].get("ctx_size"),
            -1,
            "ctx_size=-1 should persist the auto sentinel",
        )
        self.assertEqual(
            data["effective"]["ctx_size"],
            -1,
            "ctx_size=-1 should override the global ctx_size",
        )
        self.assertEqual(
            data["defaults"]["ctx_size"],
            8192,
            "Defaults should still show what clearing the option gives",
        )

        cleared = requests.post(
            self._options_url(), json={"ctx_size": None}, timeout=TIMEOUT_DEFAULT
        ).json()
        self.assertEqual(cleared["saved"], {})
        self.assertEqual(
            cleared["effective"]["ctx_size"],
            8192,
            "Clearing the option should fall back to the global ctx_size",
        )

        print("[OK] Saved ctx_size=-1 overrides an explicit global ctx_size")

    def test_012t_effective_replays_as_a_load_command(self):
        """`effective` is the exact /v1/load body that reproduces the load.

        Load with saved options, erase them, then replay `effective` verbatim:
        if it fully captures the load command, the router resolves identical
        options and keeps the backend process; any gap forces a reload.

        An explicit ctx_size and an automatic one take different paths through
        that check: the running process holds the concrete size auto-tune chose,
        which no request can spell, so -1 has to be recognized as the size it
        already resolved to."""
        self.addCleanup(self._reset_options)

        for ctx_size in (3072, -1):
            with self.subTest(ctx_size=ctx_size):
                self._reset_options()
                requests.post(
                    self._options_url(),
                    json={"ctx_size": ctx_size, "llamacpp_args": "--load-mode none"},
                    timeout=TIMEOUT_DEFAULT,
                )
                effective = requests.get(
                    self._options_url(), timeout=TIMEOUT_DEFAULT
                ).json()["effective"]
                self.assertEqual(effective["model_name"], ENDPOINT_TEST_MODEL)
                self.assertEqual(effective["ctx_size"], ctx_size)

                load = requests.post(
                    f"{self.base_url}/load",
                    json={"model_name": ENDPOINT_TEST_MODEL},
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(load.status_code, 200, load.text)
                loaded_before = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
                self._assert_loaded_model_pid(loaded_before)

                self._reset_options()
                replay = requests.post(
                    f"{self.base_url}/load",
                    json=effective,
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(replay.status_code, 200, replay.text)
                loaded_after = self._get_loaded_model_info(ENDPOINT_TEST_MODEL)
                self._assert_loaded_model_pid(loaded_after)
                self.assertEqual(
                    loaded_after["pid"],
                    loaded_before["pid"],
                    "Replaying `effective` must resolve to the same load",
                )

        print("[OK] `effective` replays verbatim as a /v1/load command")

    def test_012u_options_resolve_ctx_size_and_dry_run(self):
        """resolved_ctx_size is concrete, and dry_run resolves without saving."""
        self.addCleanup(self._reset_options)
        self._reset_options()

        preview = requests.post(
            self._options_url(),
            json={"ctx_size": 4096, "dry_run": True},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(preview.status_code, 200, preview.text)
        data = preview.json()
        self.assertEqual(data["effective"]["ctx_size"], 4096)
        self.assertEqual(data["resolved_ctx_size"], 4096)
        self.assertEqual(data["saved"], {}, "dry_run must not persist anything")

        after = requests.get(self._options_url(), timeout=TIMEOUT_DEFAULT).json()
        self.assertEqual(after["saved"], {}, "dry_run must not persist anything")
        self.assertGreater(
            after["resolved_ctx_size"],
            0,
            "An automatic ctx_size resolves to a concrete positive size",
        )

        rejected = requests.post(
            self._options_url(),
            json={"ctx_size": 0, "dry_run": True},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(rejected.status_code, 400, "dry_run still validates")

        print("[OK] resolved_ctx_size is concrete and dry_run persists nothing")

    def test_013_auto_load_forwards_only_allowlisted_options(self):
        """Regression for #2663 / PR #2664 review: request-scoped params must NOT leak
        into recipe_options on auto-load.

        When the server auto-loads a model via an inference endpoint (e.g.
        /v1/chat/completions) it must only forward an explicit allowlist
        of load-level fields (currently only ctx_size).  Request-scoped
        fields like temperature, max_tokens, stream, messages, model, etc. must
        remain invisible to RecipeOptions so they cannot affect subsequent requests.

        Steps:
          1. Unload the test model.
          2. Call /v1/chat/completions with a large mix of request-scoped params
             AND a custom ctx_size.
          3. Auto-load should only apply ctx_size.
          4. Verify recipe_options on the loaded model contains ctx_size but
             none of the request-scoped or recipe-level fields sent alongside."""
        # Ensure clean slate
        requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )

        try:
            # Send an inference request with both load-level and request-scoped params.
            # Only ctx_size should be forwarded to the RecipeOptions constructor.
            custom_ctx_size = 8192
            inference_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": ENDPOINT_TEST_MODEL,
                    "messages": [{"role": "user", "content": "Hello, world!"}],
                    "max_tokens": 5,
                    "temperature": 0.99,
                    "top_p": 0.88,
                    "top_k": 77,
                    "stream": False,
                    "presence_penalty": -0.5,
                    "frequency_penalty": 1.2,
                    "seed": 42,
                    "pinned": True,
                    "llamacpp_args": "--foo-bar",
                    "auto_evict": True,
                    "evict_idle_timeout": 1,
                    "ctx_size": custom_ctx_size,
                    "max_completion_tokens": 10,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(
                inference_response.status_code,
                200,
                f"Chat completions should succeed: {inference_response.text[:500]}",
            )

            # Verify the loaded model's recipe_options
            health_response = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            )
            health_data = health_response.json()

            loaded_model = None
            for m in health_data.get("all_models_loaded", []):
                if m["model_name"] == ENDPOINT_TEST_MODEL:
                    loaded_model = m
                    break

            self.assertIsNotNone(
                loaded_model,
                f"Model {ENDPOINT_TEST_MODEL} should be loaded after auto-load",
            )

            recipe_options = loaded_model.get("recipe_options", {})

            # ---- Allowlisted: ctx_size MUST be present ----
            self.assertIn(
                "ctx_size",
                recipe_options,
                "ctx_size from inference request should be forwarded to recipe_options",
            )
            self.assertEqual(
                recipe_options["ctx_size"],
                custom_ctx_size,
                f"ctx_size should match request value {custom_ctx_size}",
            )

            # ---- Denied: request-scoped params must NOT be in recipe_options ----
            forbidden = [
                "temperature",
                "max_tokens",
                "stream",
                "messages",
                "top_p",
                "top_k",
                "presence_penalty",
                "frequency_penalty",
                "seed",
                "max_completion_tokens",
                "model",
                "pinned",
                "auto_evict",
                "evict_idle_timeout",
            ]
            for field in forbidden:
                self.assertNotIn(
                    field,
                    recipe_options,
                    f"Request-scoped field '{field}' must NOT leak into recipe_options "
                    f"on auto-load (found: {recipe_options.get(field)})",
                )

            # Runtime defaults may populate llamacpp_args; the inference request must not.
            effective_llamacpp_args = recipe_options.get("llamacpp_args", "")
            self.assertIsInstance(effective_llamacpp_args, str)
            self.assertNotIn(
                "--foo-bar",
                effective_llamacpp_args,
                "Request llamacpp_args must not leak into recipe_options on auto-load",
            )

            print(
                f"[OK] Auto-load forwarded only ctx_size={custom_ctx_size}; "
                f"request-scoped params correctly excluded"
            )
        finally:
            requests.post(
                f"{self.base_url}/unload",
                json={"model_name": ENDPOINT_TEST_MODEL},
                timeout=TIMEOUT_DEFAULT,
            )

    def _start_mock_cloud_provider(
        self,
        upstream_ids,
        chat_handler=None,
        sse_chunks=None,
        serve_models=True,
        models_status=None,
    ):
        """Spin up an in-process OpenAI-compatible mock provider.

        Serves GET /v1/models with the given ids and (optionally) POST
        /v1/chat/completions. When `sse_chunks` is provided, the chat
        endpoint emits each chunk as an SSE `data:` line (the caller is
        responsible for shaping each chunk as OpenAI-compat JSON) and
        terminates with `data: [DONE]\n\n`. Otherwise it falls back to
        the non-streaming chat_handler(body) -> dict shape. With
        `serve_models=False` GET /v1/models answers 404, as a provider with
        no listing endpoint does; with `models_status` it answers that status
        and nothing else, as a provider that rejects the key does. Returns
        (base_url, stop_fn). The base URL ends with /v1.
        """
        import json as _json
        import threading
        from http.server import BaseHTTPRequestHandler, HTTPServer

        class _FakeProvider(BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802
                is_listing = self.path.rstrip("/").endswith("/models")
                if is_listing and models_status is not None:
                    self.send_response(models_status)
                    self.end_headers()
                elif serve_models and is_listing:
                    data = []
                    for item in upstream_ids:
                        if isinstance(item, dict):
                            entry = dict(item)
                            entry.setdefault("object", "model")
                            data.append(entry)
                        else:
                            data.append({"id": item, "object": "model"})
                    payload = _json.dumps({"object": "list", "data": data}).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                else:
                    self.send_response(404)
                    self.end_headers()

            def do_POST(self):  # noqa: N802
                if "/chat/completions" not in self.path:
                    self.send_response(404)
                    self.end_headers()
                    return
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length) if length else b""
                try:
                    parsed = _json.loads(body or b"{}")
                except _json.JSONDecodeError:
                    parsed = {}
                if sse_chunks is not None and parsed.get("stream") is True:
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Cache-Control", "no-cache")
                    self.end_headers()
                    for chunk in sse_chunks:
                        line = f"data: {_json.dumps(chunk)}\n\n".encode()
                        self.wfile.write(line)
                        self.wfile.flush()
                    self.wfile.write(b"data: [DONE]\n\n")
                    self.wfile.flush()
                    return
                if chat_handler is None:
                    self.send_response(404)
                    self.end_headers()
                    return
                resp = chat_handler(parsed)
                payload = _json.dumps(resp).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *_args):
                pass

        httpd = HTTPServer(("127.0.0.1", 0), _FakeProvider)
        port = httpd.server_address[1]
        thread = threading.Thread(target=httpd.serve_forever, daemon=True)
        thread.start()

        def stop():
            httpd.shutdown()
            httpd.server_close()

        return f"http://127.0.0.1:{port}/v1", stop

    def test_012d_cloud_install_then_auth_then_chat(self):
        """End-to-end cloud workflow on the refactored server-side path.

        Verifies:
          (1) /v1/install with backend=cloud registers a provider.
          (2) /v1/system-info reports the provider with auth_state.runtime_key_set=false.
          (3) /v1/cloud/auth stores a runtime key and triggers discovery.
          (4) /v1/models lists the discovered cloud model.
          (5) /v1/chat/completions round-trips through the mock provider.
          (6) /v1/cloud/auth (DELETE) clears the runtime key and evicts models.
          (7) /v1/uninstall removes the provider entirely.
        """
        provider = "testcloud"
        upstream_id = "vendor/regression-model"
        public_name = f"{provider}.{upstream_id}"

        def chat_response(req):
            return {
                "id": "cmpl-1",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model", upstream_id),
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": "pong"},
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        mock_model = {
            "id": upstream_id,
            "object": "model",
            "context_length": 1310720,
            "top_provider": {
                "context_length": 1048576,
                "max_completion_tokens": 943718,
            },
        }

        base_url, stop_provider = self._start_mock_cloud_provider(
            [mock_model],
            chat_handler=chat_response,
        )

        try:
            # (1) Install with no api_key — provider is registered, no discovery
            # happens yet (no resolvable key).
            resp = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": provider,
                    "base_url": base_url,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, f"install failed: {resp.text}")
            data = resp.json()
            self.assertEqual(data["status"], "success")
            self.assertEqual(data["provider"], provider)
            self.assertEqual(
                data["models_discovered"],
                0,
                "No key supplied — discovery should yield zero models",
            )

            # (2) system-info reports the new provider with no auth.
            info = requests.get(
                f"{self.base_url}/system-info",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            entries = [
                p
                for p in info.get("cloud", {}).get("providers", [])
                if p["name"] == provider
            ]
            self.assertEqual(
                len(entries), 1, "Provider should be listed in system-info"
            )
            self.assertFalse(entries[0]["env_var_set"])
            self.assertFalse(entries[0]["runtime_key_set"])

            # (3) /cloud/auth stores the runtime key and triggers discovery.
            resp = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "dummy-key",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, f"auth set failed: {resp.text}")
            auth_data = resp.json()
            self.assertTrue(auth_data["auth_state"]["runtime_key_set"])
            self.assertEqual(auth_data["models_discovered"], 1)

            # (4) /models now lists the discovered cloud model with parsed limits.
            models = requests.get(
                f"{self.base_url}/models",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            cloud_entry = next(
                (m for m in models.get("data", []) if m.get("id") == public_name),
                None,
            )
            self.assertIsNotNone(
                cloud_entry,
                f"Discovered cloud model should appear in /models; got {models.get('data', [])}",
            )
            self.assertEqual(cloud_entry.get("context_length"), 1310720)
            self.assertEqual(cloud_entry.get("max_context_window"), 1310720)
            self.assertEqual(cloud_entry.get("max_output_tokens"), 943718)
            self.assertEqual(cloud_entry.get("max_completion_tokens"), 943718)

            # (5) Round-trip chat completion through the mock.
            resp = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "ping"}],
                    "max_tokens": 5,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp.status_code, 200, f"chat failed: {resp.text}")
            reply = resp.json()["choices"][0]["message"]["content"]
            self.assertEqual(reply, "pong")

            # (6) DELETE /cloud/auth clears the runtime key and evicts models.
            resp = requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            cleared = resp.json()
            self.assertTrue(cleared["cleared_runtime_key"])
            self.assertFalse(cleared["auth_state"]["runtime_key_set"])
            # Without a key, the model should be gone from /models.
            models = requests.get(
                f"{self.base_url}/models",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            ids = [m["id"] for m in models.get("data", [])]
            self.assertNotIn(
                public_name,
                ids,
                "Clearing the runtime key must evict the provider's models",
            )

            # (7) /uninstall removes the provider record from the registry.
            resp = requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            info = requests.get(
                f"{self.base_url}/system-info",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            entries = [
                p
                for p in info.get("cloud", {}).get("providers", [])
                if p["name"] == provider
            ]
            self.assertEqual(
                len(entries), 0, "Uninstalled provider must disappear from system-info"
            )
        finally:
            stop_provider()

        print("[OK] Cloud install -> auth -> chat -> clear -> uninstall round-trip")

    def test_012e_cloud_auth_unknown_provider_returns_404(self):
        """/cloud/auth refuses to set a key for an unknown provider — keeps
        the registry honest (no implicit-install) and gives the CLI/UI a
        precise error to surface."""
        resp = requests.post(
            f"{self.base_url}/cloud/auth",
            json={"provider": "never-installed", "api_key": "k"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp.status_code, 404, resp.text)
        body = resp.json()
        self.assertEqual(body["error"]["type"], "invalid_request_error")
        print("[OK] /cloud/auth on unknown provider returns 404")

    def test_012f_chat_against_evicted_cloud_model_returns_404(self):
        """When DELETE /cloud/auth/{provider} clears the runtime key it also
        evicts that provider's discovered models from the cache. A chat call
        referring to one of those models must surface the standard model
        not-found 404, not a stack-trace 500 — eviction has to be visible
        to the chat endpoint."""
        provider = "testevicted"
        upstream_id = "vendor/evicted-model"
        public_name = f"{provider}.{upstream_id}"
        base_url, stop_provider = self._start_mock_cloud_provider([upstream_id])
        try:
            requests.post(
                f"{self.base_url}/install",
                json={"backend": "cloud", "provider": provider, "base_url": base_url},
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            resp = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "hi"}],
                    "max_tokens": 1,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 404, resp.text)
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
        finally:
            stop_provider()
        print("[OK] Chat against an evicted cloud model returns a clean 404")

    def test_012j_chat_with_loaded_model_but_cleared_key_returns_missing_creds(self):
        """The real missing-creds path: load a cloud model (router holds an
        active CloudServer instance), then clear the runtime key. Subsequent
        chat calls reuse the already-loaded server — they bypass model-not-
        found and hit resolve_creds() at request time, which must return
        the structured missing_creds_error() instead of crashing or 500."""
        provider = "testmissingkey"
        upstream_id = "vendor/needs-creds"
        public_name = f"{provider}.{upstream_id}"

        def chat_response(req):
            # Should never be called — creds are cleared before chat.
            return {"error": "mock should not have been reached"}

        base_url, stop_provider = self._start_mock_cloud_provider(
            [upstream_id],
            chat_handler=chat_response,
        )
        try:
            requests.post(
                f"{self.base_url}/install",
                json={"backend": "cloud", "provider": provider, "base_url": base_url},
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            # Load the model so the router holds a live CloudServer instance.
            load_resp = requests.post(
                f"{self.base_url}/load",
                json={"model_name": public_name},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(load_resp.status_code, 200, load_resp.text)

            # Clear the runtime key. evict_cloud_models drops the cache entry
            # but the router's loaded CloudServer instance keeps loaded_=true,
            # which is exactly the state that exercises missing_creds_error().
            clear_resp = requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(clear_resp.status_code, 200, clear_resp.text)

            chat_resp = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "hi"}],
                    "max_tokens": 1,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            # Whichever specific status the structured error uses, the
            # contract is: it must not be 200 (mock should never run) and
            # the body must be JSON with an `error` envelope that names
            # the missing-credentials condition — never an HTML stack-trace
            # or empty body — so a UI/CLI can route the user to /cloud/auth.
            self.assertNotEqual(
                chat_resp.status_code, 200, "Chat must not succeed without creds"
            )
            body = chat_resp.json()
            self.assertIn(
                "error", body, f"Missing structured error envelope: {chat_resp.text}"
            )
            err = body["error"]
            self.assertIn("message", err, f"Error envelope missing message: {body}")
            self.assertIn("type", err, f"Error envelope missing type: {body}")
            msg = err["message"].lower()
            self.assertTrue(
                "api key" in msg or "credential" in msg or "auth" in msg,
                f"Error message should reference missing credentials: {err['message']}",
            )
            # The provider name should appear so multi-provider setups know
            # which one to authenticate.
            self.assertIn(
                provider,
                err.get("details", {}).get("provider", "") + err["message"],
                f"Error should name the offending provider: {body}",
            )
        finally:
            stop_provider()
            requests.post(
                f"{self.base_url}/unload",
                json={"model_name": public_name},
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
        print("[OK] Loaded cloud model + cleared key returns missing_creds_error()")

    def test_012k_streaming_chat_through_cloud_provider(self):
        """End-to-end SSE through a cloud-routed model: the upstream provider
        emits OpenAI-shape `data:` chunks, CloudServer streams them through to
        the client unchanged, and the client sees `[DONE]` as the terminator."""
        provider = "teststream"
        upstream_id = "vendor/streamer"
        public_name = f"{provider}.{upstream_id}"

        sse_chunks = [
            {
                "id": "cmpl-stream-1",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {"content": "Hel"}}],
            },
            {
                "id": "cmpl-stream-1",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {"content": "lo"}}],
            },
            {
                "id": "cmpl-stream-1",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
            },
        ]
        base_url, stop_provider = self._start_mock_cloud_provider(
            [upstream_id],
            sse_chunks=sse_chunks,
        )
        try:
            requests.post(
                f"{self.base_url}/install",
                json={"backend": "cloud", "provider": provider, "base_url": base_url},
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )

            with requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "hi"}],
                    "stream": True,
                    "max_tokens": 5,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
                stream=True,
            ) as resp:
                self.assertEqual(resp.status_code, 200, resp.text)
                deltas = []
                saw_done = False
                for raw in resp.iter_lines():
                    if not raw:
                        continue
                    line = raw.decode("utf-8") if isinstance(raw, bytes) else raw
                    if not line.startswith("data:"):
                        continue
                    payload = line[len("data:") :].strip()
                    if payload == "[DONE]":
                        saw_done = True
                        break
                    obj = json.loads(payload)
                    delta = obj.get("choices", [{}])[0].get("delta", {})
                    if "content" in delta:
                        deltas.append(delta["content"])
                self.assertTrue(saw_done, "Stream must end with data: [DONE]")
                self.assertEqual(
                    "".join(deltas),
                    "Hello",
                    f"Streamed chunks did not assemble correctly: {deltas}",
                )
        finally:
            stop_provider()
            requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
        print("[OK] Streaming chat through cloud provider round-trips SSE")

    def test_012g_install_rejects_bad_provider_name(self):
        """Provider names must be [a-z0-9_-]+ lowercase. Uppercase ('Fireworks'
        vs 'fireworks') would resolve the same env var but be distinct registry
        records — registry-level confusion the install path now refuses."""
        for bad_name in ["Fireworks", "with space", "vendor/x", "with.dot", ""]:
            resp = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": bad_name,
                    "base_url": "https://example.com/v1",
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code,
                400,
                f"Install accepted bad provider name {bad_name!r}: {resp.text}",
            )
            body = resp.json()
            self.assertEqual(body["error"]["type"], "invalid_request_error")
        print("[OK] /install rejects non-[a-z0-9_-]+ provider names with 400")

    def test_012h_http_base_url_requires_opt_in_for_keys(self):
        """Custom OpenAI-compatible backends may be on trusted LAN HTTP. Do
        not block keyless URLs, but require explicit opt-in before Lemonade
        stores or uses an API key over plaintext HTTP."""
        installed = []

        def cleanup(provider):
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )

        try:
            # http:// to a non-loopback host: accepted with a transport warning.
            provider = "httpguard"
            resp = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": provider,
                    "base_url": "http://api.example.com/v1",
                },
                timeout=TIMEOUT_DEFAULT,
            )
            installed.append(provider)
            self.assertEqual(resp.status_code, 200, resp.text)
            body = resp.json()
            self.assertEqual(body["status"], "success")
            warnings = body.get("warnings", [])
            self.assertTrue(any("http://" in w for w in warnings), body)
            self.assertFalse(any("Bearer token" in w for w in warnings), body)
            self.assertIn("warning", body)

            info = requests.get(
                f"{self.base_url}/system-info",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            entry = next(
                p
                for p in info.get("cloud", {}).get("providers", [])
                if p["name"] == provider
            )
            self.assertFalse(entry["allow_insecure_http"])
            self.assertTrue(any("http://" in w for w in entry.get("warnings", [])))

            # gopher:// (any non-http(s) scheme): still rejected.
            resp = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": "schemeguard",
                    "base_url": "gopher://example.com/v1",
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 400, resp.text)

            # Bare http(s) schemes without hosts are rejected.
            for bad_url in ["http://", "https://"]:
                resp = requests.post(
                    f"{self.base_url}/install",
                    json={
                        "backend": "cloud",
                        "provider": "bareurl",
                        "base_url": bad_url,
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(resp.status_code, 400, resp.text)
                self.assertIn("host", resp.json()["error"]["message"])

            # Install + api_key in one request is rejected by default, then
            # accepted with explicit allow_insecure_http opt-in.
            provider = "httpkeyinstall"
            base_url, stop_provider = self._start_mock_cloud_provider(
                ["vendor/http-key"]
            )
            try:
                resp = requests.post(
                    f"{self.base_url}/install",
                    json={
                        "backend": "cloud",
                        "provider": provider,
                        "base_url": base_url,
                        "api_key": "dummy-key",
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(resp.status_code, 400, resp.text)
                self.assertEqual(
                    resp.json()["error"]["code"], "insecure_http_requires_opt_in"
                )
                resp = requests.post(
                    f"{self.base_url}/install",
                    json={
                        "backend": "cloud",
                        "provider": provider,
                        "base_url": base_url,
                        "api_key": "dummy-key",
                        "allow_insecure_http": True,
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                installed.append(provider)
                self.assertEqual(resp.status_code, 200, resp.text)
                self.assertTrue(resp.json()["allow_insecure_http"])
                warnings = resp.json().get("warnings", [])
                self.assertTrue(any("http://" in w for w in warnings), resp.text)
                self.assertTrue(any("Bearer token" in w for w in warnings), resp.text)
            finally:
                stop_provider()

            # Auth after an HTTP install is rejected by default, then accepted
            # with the same explicit opt-in.
            provider = "httpkeyauth"
            base_url, stop_provider = self._start_mock_cloud_provider(
                ["vendor/http-auth"]
            )
            try:
                resp = requests.post(
                    f"{self.base_url}/install",
                    json={
                        "backend": "cloud",
                        "provider": provider,
                        "base_url": base_url,
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                installed.append(provider)
                self.assertEqual(resp.status_code, 200, resp.text)
                resp = requests.post(
                    f"{self.base_url}/cloud/auth",
                    json={"provider": provider, "api_key": "dummy-key"},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(resp.status_code, 400, resp.text)
                self.assertEqual(
                    resp.json()["error"]["code"], "insecure_http_requires_opt_in"
                )
                resp = requests.post(
                    f"{self.base_url}/cloud/auth",
                    json={
                        "provider": provider,
                        "api_key": "dummy-key",
                        "allow_insecure_http": True,
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(resp.status_code, 200, resp.text)
                self.assertTrue(resp.json()["allow_insecure_http"])
                warnings = resp.json().get("warnings", [])
                self.assertTrue(any("http://" in w for w in warnings), resp.text)
                self.assertTrue(any("Bearer token" in w for w in warnings), resp.text)
            finally:
                stop_provider()
        finally:
            for provider in installed:
                cleanup(provider)

        print("[OK] http:// cloud keys require explicit opt-in")

    def test_012i_cloud_refresh_is_idempotent_no_duplicates(self):
        """refresh_cloud_models must evict-then-emplace this provider's prior
        entries on every call. Asymmetry with build_cache() (overwrite instead
        of emplace) would not be visible on a clean cache, but would surface
        as duplicate or stale entries after a second /cloud/auth — so we
        re-auth the same provider with the same key twice and verify the
        same set of models is present, exactly once each."""
        provider = "idempotent"
        upstream_ids = ["vendor/a", "vendor/b"]
        base_url, stop_provider = self._start_mock_cloud_provider(upstream_ids)
        try:
            requests.post(
                f"{self.base_url}/install",
                json={"backend": "cloud", "provider": provider, "base_url": base_url},
                timeout=TIMEOUT_DEFAULT,
            )

            # First auth: discover both upstream ids.
            resp = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k1",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["models_discovered"], 2)

            # Second auth with the same key: must still report exactly 2 — the
            # eviction step removes the previous entries before re-emplacing.
            resp = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k1",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(
                resp.json()["models_discovered"],
                2,
                "Re-auth must report the same count — refresh is supposed to "
                "evict the provider's prior entries before re-emplacing",
            )

            # /models lists each discovered id exactly once.
            models = requests.get(
                f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
            ).json()
            ids = [m["id"] for m in models.get("data", [])]
            for uid in upstream_ids:
                expected = f"{provider}.{uid}"
                self.assertEqual(
                    ids.count(expected),
                    1,
                    f"Expected {expected} exactly once in /models, ids={ids}",
                )
        finally:
            stop_provider()
            requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
        print("[OK] Cloud refresh is idempotent — re-auth produces no duplicates")

    def test_012x_cloud_declared_models_without_a_listing(self):
        """A provider with no /models endpoint has nothing to discover, so the
        models named in the install's `declared_models` field are what gets
        registered. Covers the count before and after declaring, declared
        labels, the upstream id reaching the provider unchanged, a listed model
        not being doubled by a declaration, and `[]` clearing the list."""
        provider = "nolisting"
        declared = [
            {"checkpoint": "vendor.model-a"},
            {"checkpoint": "vendor.model-b", "labels": ["vision"]},
        ]
        declared_names = sorted(f"{provider}.{m['checkpoint']}" for m in declared)
        seen_models = []

        def chat_response(req):
            seen_models.append(req.get("model"))
            return {
                "id": "cmpl-1",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model"),
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": "pong"},
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        def install(base_url, **extra):
            body = {
                "backend": "cloud",
                "provider": provider,
                "base_url": base_url,
                "api_key": "k1",
                "allow_insecure_http": True,
            }
            body.update(extra)
            return requests.post(
                f"{self.base_url}/install", json=body, timeout=TIMEOUT_DEFAULT
            )

        def listed():
            models = requests.get(
                f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
            ).json()
            return {
                m["id"]: m
                for m in models.get("data", [])
                if m["id"].startswith(f"{provider}.")
            }

        def listed_ids():
            return list(listed())

        base_url, stop_provider = self._start_mock_cloud_provider(
            [], chat_handler=chat_response, serve_models=False
        )
        listing_url, stop_listing = self._start_mock_cloud_provider(
            ["vendor.model-a"], chat_handler=chat_response
        )
        # A run that was killed part-way leaves its declared list in config.json.
        requests.post(
            f"{self.base_url}/uninstall",
            json={"backend": "cloud", "provider": provider},
            timeout=TIMEOUT_DEFAULT,
        )
        try:
            resp = install(base_url)
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["declared_models"], [])
            self.assertEqual(resp.json()["models_discovered"], 0)

            resp = install(base_url, declared_models=declared)
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["declared_models"], declared)
            self.assertEqual(resp.json()["models_discovered"], 2)
            registered = listed()
            self.assertEqual(sorted(registered), declared_names)
            self.assertNotIn(
                "vision", registered[f"{provider}.vendor.model-a"]["labels"]
            )
            self.assertIn("vision", registered[f"{provider}.vendor.model-b"]["labels"])

            resp = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": f"{provider}.vendor.model-b",
                    "messages": [{"role": "user", "content": "ping"}],
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["choices"][0]["message"]["content"], "pong")
            self.assertEqual(seen_models, ["vendor.model-b"])

            # A re-install that omits `declared_models` keeps the declared list.
            resp = install(base_url)
            self.assertEqual(resp.json()["declared_models"], declared)

            info = requests.get(
                f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT
            ).json()
            entry = next(p for p in info["cloud"]["providers"] if p["name"] == provider)
            self.assertEqual(entry["declared_models"], declared)

            # Against a provider that lists model-a, declaring it adds nothing.
            resp = install(listing_url)
            self.assertEqual(resp.json()["models_discovered"], 2)
            ids = listed_ids()
            self.assertEqual(ids.count(f"{provider}.vendor.model-a"), 1, ids)

            # Every refused list leaves the declared one as it was.
            for refused in (
                [{"checkpoint": "has space"}],
                [{"checkpoint": "foo"}, {"checkpoint": f"{provider}/foo"}],
                [{"checkpoint": "foo"}, {"checkpoint": "foo"}],
                [{"checkpoint": "foo", "labels": ["embeddings"]}],
                [{"checkpoint": "foo", "labels": ["two words"]}],
                [{"checkpoint": "foo", "labels": [f"label-{i}" for i in range(33)]}],
                [{"checkpoint": "foo", "labels": "vision"}],
                [{"checkpoint": "foo", "recipe": "cloud"}],
                [{"labels": ["vision"]}],
                [{"checkpoint": 7}],
                ["vendor.model-a"],
                [7],
                "vendor.model-a",
            ):
                resp = install(base_url, declared_models=refused)
                self.assertEqual(resp.status_code, 400, f"{refused}: {resp.text}")
            resp = install(base_url)
            self.assertEqual(resp.json()["declared_models"], declared)

            resp = install(base_url, declared_models=[])
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["declared_models"], [])
            self.assertEqual(resp.json()["models_discovered"], 0)
            self.assertEqual(listed_ids(), [])
        finally:
            stop_provider()
            stop_listing()
            requests.delete(
                f"{self.base_url}/cloud/auth/{provider}",
                timeout=TIMEOUT_DEFAULT,
            )
            requests.post(
                f"{self.base_url}/uninstall",
                json={"backend": "cloud", "provider": provider},
                timeout=TIMEOUT_DEFAULT,
            )
        print("[OK] Declared cloud models are registered without a listing")

    def test_012y_cloud_startup_registers_declared_models(self):
        """Declared models are read back from config.json on startup, so a
        provider with no /models endpoint still has its models after a restart."""
        provider = "startupdeclared"
        declared = [
            {"checkpoint": "vendor.model-a"},
            {"checkpoint": "vendor.model-b", "labels": ["vision"]},
        ]

        base_url, stop_provider = self._start_mock_cloud_provider(
            [], serve_models=False
        )
        self.addCleanup(stop_provider)

        cfg = {
            "cloud_providers": [
                {
                    "name": provider,
                    "base_url": base_url,
                    "allow_insecure_http": True,
                    "declared_models": declared,
                }
            ]
        }
        extra_env = {f"LEMONADE_{provider.upper()}_API_KEY": "dummy-key"}

        with _running_lemond(
            config=cfg,
            cache_prefix="lemond_cloud_declared_",
            extra_env=extra_env,
        ) as (proc, port, headers, log_path):
            self.assertTrue(
                _wait_until_healthy(proc, port, headers),
                f"lemond never became healthy on port {port} (see {log_path})",
            )
            models = requests.get(
                f"http://localhost:{port}/api/v1/models",
                headers=headers,
                timeout=TIMEOUT_DEFAULT,
            ).json()
            registered = {
                m["id"]: m
                for m in models.get("data", [])
                if m["id"].startswith(f"{provider}.")
            }
            self.assertEqual(
                sorted(registered),
                sorted(f"{provider}.{m['checkpoint']}" for m in declared),
            )
            self.assertIn("vision", registered[f"{provider}.vendor.model-b"]["labels"])
        print("[OK] Declared cloud models are registered on startup")

    def _install_declaring_provider(self, provider, base_url, **extra):
        body = {
            "backend": "cloud",
            "provider": provider,
            "base_url": base_url,
            "api_key": "k1",
            "allow_insecure_http": True,
        }
        body.update(extra)
        return requests.post(
            f"{self.base_url}/install", json=body, timeout=TIMEOUT_DEFAULT
        )

    def _registered_cloud_ids(self, provider):
        models = requests.get(f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT).json()
        return [
            m["id"]
            for m in models.get("data", [])
            if m["id"].startswith(f"{provider}.")
        ]

    def _remove_cloud_provider(self, provider):
        requests.delete(
            f"{self.base_url}/cloud/auth/{provider}", timeout=TIMEOUT_DEFAULT
        )
        requests.post(
            f"{self.base_url}/uninstall",
            json={"backend": "cloud", "provider": provider},
            timeout=TIMEOUT_DEFAULT,
        )

    def test_012z_cloud_listing_overrules_declared_models(self):
        """A listing that rejects the API key registers nothing, so
        `models_discovered` is 0 for a key the provider refused, with or
        without declared models. What a listing or an id says about a model
        does not overrule the operator: an id the provider lists as something
        other than a chat model, and ids that do not look like a chat
        model's, are registered."""
        provider = "overruled"
        declared = [
            {"checkpoint": "vendor.model-a"},
            {"checkpoint": "vendor.model-b"},
            {"checkpoint": "openai/gpt-4o-audio-preview"},
            {"checkpoint": "acme/lsd-chat-7b"},
        ]

        rejecting_url, stop_rejecting = self._start_mock_cloud_provider(
            [], models_status=401
        )
        listing_url, stop_listing = self._start_mock_cloud_provider(
            [{"id": "vendor.model-a", "supports_chat": False}]
        )
        self._remove_cloud_provider(provider)
        try:
            resp = self._install_declaring_provider(
                provider, rejecting_url, declared_models=declared
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["declared_models"], declared)
            self.assertEqual(resp.json()["models_discovered"], 0)
            self.assertEqual(self._registered_cloud_ids(provider), [])

            resp = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "k2",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["models_discovered"], 0)

            resp = self._install_declaring_provider(provider, listing_url)
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(resp.json()["declared_models"], declared)
            self.assertEqual(resp.json()["models_discovered"], len(declared))
            registered = self._registered_cloud_ids(provider)
            self.assertEqual(len(registered), len(declared), registered)
            self.assertIn(f"{provider}.vendor.model-a", registered)
            self.assertIn(f"{provider}.vendor.model-b", registered)
        finally:
            stop_rejecting()
            stop_listing()
            self._remove_cloud_provider(provider)
        print("[OK] A listing overrules declared models on the key only")

    def test_012za_cloud_redeclared_id_reaches_a_loaded_model(self):
        """`foo` and `<provider>/foo` register under one name. Replacing one
        with the other changes the upstream id behind a model that may already
        be loaded, and the next request has to carry the new id, also when the
        provider's key was cleared in between."""
        provider = "rebound"
        public_name = f"{provider}.foo"
        seen_models = []

        def chat_response(req):
            seen_models.append(req.get("model"))
            return {
                "id": "cmpl-1",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model"),
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": "pong"},
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        def chat():
            resp = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "ping"}],
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)

        base_url, stop_provider = self._start_mock_cloud_provider(
            [], chat_handler=chat_response, serve_models=False
        )
        self._remove_cloud_provider(provider)
        try:
            resp = self._install_declaring_provider(
                provider, base_url, declared_models=[{"checkpoint": "foo"}]
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(self._registered_cloud_ids(provider), [public_name])
            chat()
            self.assertEqual(seen_models, ["foo"])

            resp = self._install_declaring_provider(
                provider, base_url, declared_models=[{"checkpoint": f"{provider}/foo"}]
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(self._registered_cloud_ids(provider), [public_name])
            chat()
            self.assertEqual(seen_models, ["foo", f"{provider}/foo"])

            # Clearing the key drops the model's row and leaves it loaded.
            resp = requests.delete(
                f"{self.base_url}/cloud/auth/{provider}", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(self._registered_cloud_ids(provider), [])
            resp = self._install_declaring_provider(
                provider, base_url, declared_models=[{"checkpoint": "foo"}]
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            chat()
            self.assertEqual(seen_models, ["foo", f"{provider}/foo", "foo"])
        finally:
            stop_provider()
            self._remove_cloud_provider(provider)
        print("[OK] A re-declared upstream id reaches an already loaded cloud model")

    def test_012w_cloud_startup_preserves_discovered_limits(self):
        """A cloud provider configured in config.json with an API key in env
        is discovered on startup during build_cache(), and its context and token
        limits are preserved through populate_model_metadata()."""
        provider = "startupcloud"
        upstream_id = "vendor/startup-model"
        public_name = f"{provider}.{upstream_id}"

        mock_model = {
            "id": upstream_id,
            "object": "model",
            "context_length": 1310720,
            "top_provider": {
                "context_length": 1048576,
                "max_completion_tokens": 943718,
            },
        }

        base_url, stop_provider = self._start_mock_cloud_provider([mock_model])
        self.addCleanup(stop_provider)

        cfg = {
            "cloud_providers": [
                {
                    "name": provider,
                    "base_url": base_url,
                    "allow_insecure_http": True,
                }
            ]
        }
        extra_env = {
            f"LEMONADE_{provider.upper()}_API_KEY": "dummy-key",
        }

        with _running_lemond(
            config=cfg,
            cache_prefix="lemond_cloud_startup_",
            extra_env=extra_env,
        ) as (proc, port, headers, log_path):
            self.assertTrue(
                _wait_until_healthy(proc, port, headers),
                f"lemond never became healthy on port {port} (see {log_path})",
            )

            models_resp = requests.get(
                f"http://localhost:{port}/api/v1/models",
                headers=headers,
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_resp.status_code, 200, models_resp.text)
            models = models_resp.json()
            cloud_entry = next(
                (m for m in models.get("data", []) if m.get("id") == public_name),
                None,
            )
            self.assertIsNotNone(
                cloud_entry,
                f"Cloud model should be discovered on startup; got {models.get('data', [])}",
            )
            self.assertEqual(cloud_entry.get("context_length"), 1310720)
            self.assertEqual(
                cloud_entry.get("max_context_window"),
                1310720,
                "Startup build_cache() must preserve max_context_window through populate_model_metadata",
            )
            self.assertEqual(cloud_entry.get("max_output_tokens"), 943718)
            self.assertEqual(cloud_entry.get("max_completion_tokens"), 943718)
        print("[OK] Cloud startup build_cache() preserved discovered limits")

    def test_013_unload_specific_model(self):
        """Test unloading a specific model by name."""
        # First load a model
        requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Verify model is loaded
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        health_data = health_response.json()
        loaded_models = [
            m["model_name"] for m in health_data.get("all_models_loaded", [])
        ]
        self.assertIn(
            ENDPOINT_TEST_MODEL,
            loaded_models,
            "Model should be loaded before unload test",
        )

        # Unload the specific model
        response = requests.post(
            f"{self.base_url}/unload",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertEqual(data["status"], "success")

        # Verify model is actually unloaded via health endpoint
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        health_data = health_response.json()
        loaded_models = [
            m["model_name"] for m in health_data.get("all_models_loaded", [])
        ]
        self.assertNotIn(
            ENDPOINT_TEST_MODEL,
            loaded_models,
            "Model should be unloaded after unload request",
        )

        print(f"[OK] Unloaded specific model: {ENDPOINT_TEST_MODEL}")

    def test_013b_unload_latest_tag_under_either_spelling(self):
        """An Ollama-style `:latest` name unloads the model, sent as `model` or `model_name`."""
        for field in ("model", "model_name"):
            requests.post(
                f"{self.base_url}/load",
                json={"model_name": ENDPOINT_TEST_MODEL},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            response = requests.post(
                f"{self.base_url}/unload",
                json={field: f"{ENDPOINT_TEST_MODEL}:latest"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, f"{field}: {response.text}")
            self.assertEqual(response.json().get("model_name"), ENDPOINT_TEST_MODEL)

            health_data = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            loaded_models = [
                m["model_name"] for m in health_data.get("all_models_loaded", [])
            ]
            self.assertNotIn(ENDPOINT_TEST_MODEL, loaded_models, field)

        print("[OK] :latest names unload the model under model and model_name")

    def test_014_unload_nonexistent_model(self):
        """Test that unloading a model that isn't loaded returns 404."""
        response = requests.post(
            f"{self.base_url}/unload",
            json={"model_name": "NonexistentModel-XYZ-123"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 404)

        print("[OK] 404 returned for unloading non-existent model")

    def test_015_unload_all_models(self):
        """Test unloading all models without specifying model_name."""
        # First load a model
        requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Unload all (no model_name parameter)
        response = requests.post(
            f"{self.base_url}/unload",
            json={},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertEqual(data["status"], "success")

        # Verify all models are unloaded
        health_response = requests.get(
            f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
        )
        health_data = health_response.json()
        self.assertEqual(len(health_data.get("all_models_loaded", [])), 0)

        print("[OK] Unloaded all models")

    def test_016_delete_model(self):
        """Test deleting a model removes it from local storage."""
        pull_model_with_retry(DELETE_TEST_MODEL)
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertIn(
            DELETE_TEST_MODEL, model_ids, "Model should exist before delete test"
        )

        # Delete the model
        response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": DELETE_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertEqual(data["status"], "success")

        # Verify model is no longer in the list
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertNotIn(DELETE_TEST_MODEL, model_ids)

        print(f"[OK] Deleted model: {DELETE_TEST_MODEL}")

    def test_017_delete_nonexistent_model(self):
        """Test that deleting a non-existent model returns error."""
        response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": "NonExistentModel-XYZ-123"},
            timeout=TIMEOUT_DEFAULT,
        )
        # Should return 422 Unprocessable Entity
        self.assertEqual(response.status_code, 422)

        print("[OK] 422 returned for deleting non-existent model")

    def test_018_system_info(self):
        """Test the /system-info endpoint returns required fields."""
        response = requests.get(f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertIsInstance(data, dict)

        # Check required top-level keys per docs/api/lemonade.md
        required_keys = [
            "OS Version",
            "Processor",
            "Physical Memory",
            "devices",
            "recipes",
        ]
        for key in required_keys:
            self.assertIn(key, data, f"Missing required key: {key}")

        # Verify devices structure
        devices = data["devices"]
        self.assertIsInstance(devices, dict)

        # Check required device types
        required_devices = ["cpu", "amd_gpu", "amd_npu"]
        for device in required_devices:
            self.assertIn(device, devices, f"Missing device type: {device}")

        # CPU should have name, cores, threads, available
        cpu = devices["cpu"]
        self.assertIn("name", cpu)
        self.assertIn("available", cpu)

        # Verify recipes structure per docs/api/lemonade.md
        recipes = data["recipes"]
        self.assertIsInstance(recipes, dict)

        # Should contain known recipes
        known_recipes = [
            "llamacpp",
            "whispercpp",
            "sd-cpp",
            "flm",
            "ryzenai-llm",
        ]
        for recipe in known_recipes:
            self.assertIn(recipe, recipes, f"Missing recipe: {recipe}")

        # Each recipe should have backends
        for recipe_name, recipe_data in recipes.items():
            self.assertIn(
                "backends", recipe_data, f"Recipe {recipe_name} missing 'backends'"
            )
            backends = recipe_data["backends"]
            self.assertIsInstance(
                backends, dict, f"Recipe {recipe_name} backends should be dict"
            )
            has_supported_backend = any(
                backend_data.get("state") != "unsupported"
                for backend_data in backends.values()
            )
            if has_supported_backend:
                self.assertIn(
                    "default_backend",
                    recipe_data,
                    f"Recipe {recipe_name} missing 'default_backend'",
                )
                self.assertIn(
                    recipe_data["default_backend"],
                    backends,
                    f"Recipe {recipe_name} default_backend must exist in backends map",
                )

            # Each backend should have required fields
            for backend_name, backend_data in backends.items():
                self.assertIn(
                    "devices",
                    backend_data,
                    f"Backend {recipe_name}/{backend_name} missing 'devices'",
                )
                self.assertIn(
                    "state",
                    backend_data,
                    f"Backend {recipe_name}/{backend_name} missing 'state'",
                )
                self.assertIn(
                    "message",
                    backend_data,
                    f"Backend {recipe_name}/{backend_name} missing 'message'",
                )
                self.assertIn(
                    "action",
                    backend_data,
                    f"Backend {recipe_name}/{backend_name} missing 'action'",
                )
                self.assertIsInstance(
                    backend_data["devices"],
                    list,
                    f"Backend {recipe_name}/{backend_name} devices should be list",
                )
                self.assertIsInstance(
                    backend_data["state"],
                    str,
                    f"Backend {recipe_name}/{backend_name} state should be string",
                )
                self.assertIsInstance(
                    backend_data["message"],
                    str,
                    f"Backend {recipe_name}/{backend_name} message should be string",
                )
                self.assertIsInstance(
                    backend_data["action"],
                    str,
                    f"Backend {recipe_name}/{backend_name} action should be string",
                )
                self.assertIn(
                    backend_data["state"],
                    {
                        "unsupported",
                        "installable",
                        "update_required",
                        "action_required",
                        "installed",
                    },
                    f"Backend {recipe_name}/{backend_name} has invalid state: {backend_data['state']}",
                )

                # If available, may have version field (optional)
                # version is optional, so we just check it's a string if present
                if "version" in backend_data:
                    self.assertIsInstance(
                        backend_data["version"],
                        str,
                        f"Backend {recipe_name}/{backend_name} version should be string",
                    )

        print(
            f"[OK] /system-info: OS={data['OS Version'][:30]}..., recipes={len(recipes)}"
        )

    def test_020_web_app_root(self):
        """Test that GET / returns HTML for the web app (browser-accessible UI)."""
        response = requests.get(f"http://localhost:{PORT}/", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)
        content_type = response.headers.get("Content-Type", "")
        self.assertIn(
            "text/html",
            content_type,
            f"Expected text/html at /, got: {content_type}",
        )
        body = response.text
        self.assertIn(
            "<html",
            body.lower(),
            "Response body does not look like HTML",
        )
        print(f"[OK] GET / returned HTML ({len(body)} bytes)")

    def test_021_stats_endpoint(self):
        """Test the /stats endpoint returns performance metrics."""
        # First, make an inference request to populate stats
        requests.post(
            f"{self.base_url}/load",
            json={"model_name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Make a simple completion to populate stats
        try:
            client = self.get_openai_client()
            client.chat.completions.create(
                model=ENDPOINT_TEST_MODEL,
                messages=[{"role": "user", "content": "Hi"}],
                max_completion_tokens=5,
            )
        except Exception:
            pass  # Stats may still be populated even if inference fails

        response = requests.get(f"{self.base_url}/stats", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)

        data = response.json()
        # Stats fields per docs/api/lemonade.md (may not all be present if no inference done)
        # Just verify it returns valid JSON
        self.assertIsInstance(data, dict)

        print(f"[OK] /stats endpoint returned: {list(data.keys())}")

    def test_021s_pull_multi(self):
        # First delete model if it exists to ensure we're actually testing pull
        delete_response = requests.post(
            f"{self.base_url}/delete",
            json={"model_name": USER_MODEL_NAME},
            timeout=TIMEOUT_DEFAULT,
        )
        # 200 = deleted, 422 = not found (both are acceptable)
        self.assertIn(delete_response.status_code, [200, 422])

        recipe = "sd-cpp"
        ## sd-cpp currently unavailable on MacOS or Linux ARM64
        if platform.system() == "Darwin" or (
            platform.system() == "Linux" and platform.machine() == "aarch64"
        ):
            recipe = "llamacpp"
        recipe_backend = f"{recipe}_backend"

        # Bare-name alias for a unique user.* registration — what `/v1/models` emits.
        public_name = USER_MODEL_NAME.split(".", 1)[1]

        # Verify model is not in downloaded list
        models_response = requests.get(
            f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
        )
        models_data = models_response.json()
        model_ids = [m["id"] for m in models_data["data"]]
        self.assertNotIn(
            public_name, model_ids, "Model should be deleted before pull test"
        )

        # Now pull the model
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": USER_MODEL_NAME,
                "checkpoints": {
                    "main": USER_MODEL_MAIN_CHECKPOINT,
                    "text_encoder": USER_MODEL_TE_CHECKPOINT,
                    "vae": USER_MODEL_VAE_CHECKPOINT,
                },
                "recipe": recipe,
                "recipe_options": {recipe_backend: "cpu"},
                "stream": False,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertIn("status", data)
        self.assertEqual(data["status"], "success")

        # Verify model is now in downloaded list. Under the model-naming spec the
        # API emits a unique user.* registration as its bare name; both forms are
        # accepted as input and resolve to the same record.
        models_response = requests.get(
            f"{self.base_url}/models/" + USER_MODEL_NAME, timeout=TIMEOUT_DEFAULT
        )
        model_data = models_response.json()
        self.assertIn("id", model_data)
        self.assertEqual(
            model_data["id"], public_name, "Model should be downloaded after pull"
        )
        self.assertIn("checkpoints", model_data)
        self.assertIn("main", model_data["checkpoints"])
        self.assertEqual(
            model_data["checkpoints"]["main"],
            USER_MODEL_MAIN_CHECKPOINT,
            "Main checkpoint not matching",
        )
        self.assertIn("text_encoder", model_data["checkpoints"])
        self.assertEqual(
            model_data["checkpoints"]["text_encoder"],
            USER_MODEL_TE_CHECKPOINT,
            "Text encoder checkpoint not matching",
        )
        self.assertIn("vae", model_data["checkpoints"])
        self.assertEqual(
            model_data["checkpoints"]["vae"],
            USER_MODEL_VAE_CHECKPOINT,
            "VAE checkpoint not matching",
        )
        self.assertIn("recipe", model_data)
        self.assertEqual(
            model_data["recipe"], recipe, f"Model recipe should be {recipe}"
        )

        self.assertIn("labels", model_data)
        self.assertIn("custom", model_data["labels"])

        if recipe == "sd-cpp":
            self.assertIn("image", model_data["labels"])

        self.assertIn("recipe_options", model_data)
        self.assertIn(recipe_backend, model_data["recipe_options"])
        self.assertEqual(
            model_data["recipe_options"][recipe_backend],
            "cpu",
            f"{recipe_backend} should be cpu",
        )

        print(f"[OK] Pull (multicheckpoint): model={USER_MODEL_NAME}")

    def test_021a_pull_sdcpp_import_preserves_merged_recipe_options(self):
        """Test /pull folds a retired image_defaults block into recipe_options.

        A payload naming the same key in both blocks resolves to the
        recipe_options one, and the persisted row carries only recipe_options.
        """
        if platform.system() == "Darwin":
            self.skipTest("sd-cpp pull tests are skipped on macOS in this suite")
        if platform.system() == "Linux" and platform.machine() == "aarch64":
            self.skipTest("sd-cpp not supported on Linux ARM64")

        model_name = f"user.Pull-Merge-Regression-{uuid.uuid4().hex[:8]}"
        image_defaults = {
            "steps": 33,
            "cfg_scale": 8.5,
            "width": 640,
            "height": 768,
            "sampling_method": "euler",
            "flow_shift": 1.25,
        }
        recipe_options = {
            "steps": 40,
            "sd-cpp_backend": "cpu",
            "sdcpp_args": "--diffusion-fa 1 --offload-to-cpu 1",
        }

        try:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": model_name,
                    "checkpoints": {
                        # Use a different main quant than USER_MODEL_NAME so this test's
                        # cleanup does not delete the same shared main file and poison
                        # later reruns of test_021s_pull_multi.
                        "main": SHARED_REPO_MODEL_B_CHECKPOINT,
                        "text_encoder": USER_MODEL_TE_CHECKPOINT,
                        "vae": USER_MODEL_VAE_CHECKPOINT,
                    },
                    "recipe": "sd-cpp",
                    "image_defaults": image_defaults,
                    "recipe_options": recipe_options,
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200)

            model_info_response = requests.get(
                f"{self.base_url}/models/{model_name}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(model_info_response.status_code, 200)

            model_data = model_info_response.json()
            self.assertIn("recipe_options", model_data)

            actual_options = model_data["recipe_options"]
            self.assertNotIn(
                "image_defaults",
                model_data,
                "A pull should persist only the recipe_options key",
            )
            for key, value in image_defaults.items():
                self.assertIn(
                    key,
                    actual_options,
                    f"Expected image_defaults key '{key}' in recipe_options after pull",
                )
                if key in recipe_options:
                    continue
                self.assertEqual(
                    actual_options[key],
                    value,
                    f"Expected recipe_options['{key}']={value!r} after pull",
                )

            for key, value in recipe_options.items():
                self.assertIn(
                    key,
                    actual_options,
                    f"Expected recipe_options key '{key}' after pull",
                )
                self.assertEqual(
                    actual_options[key],
                    value,
                    f"Expected recipe_options['{key}']={value!r} after pull",
                )

            print(
                f"[OK] Pull preserved merged image_defaults + recipe_options for {model_name}"
            )
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": model_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021c_naming_spec_pull_rejects_reserved_prefixes(self):
        """Naming spec: /pull rejects extra.* / builtin.* model names, including
        as the bare-name part of a user.* alias (e.g. user.builtin.Foo)."""
        for reserved in [
            f"extra.Rejected-{uuid.uuid4().hex[:6]}",
            f"builtin.Rejected-{uuid.uuid4().hex[:6]}",
            # user.<reserved>.<bare> must also be rejected — otherwise it would
            # hijack the builtin.<bare> / extra.<bare> alias slot.
            f"user.builtin.Hijack-{uuid.uuid4().hex[:6]}",
            f"user.extra.Hijack-{uuid.uuid4().hex[:6]}",
        ]:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": reserved,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                response.status_code,
                400,
                f"Expected 400 for reserved prefix '{reserved}', got "
                f"{response.status_code}: {response.text}",
            )
            self.assertIn("reserved", response.text.lower())
        print(
            "[OK] /pull rejects extra.*/builtin.* and user.extra.*/user.builtin.* names"
        )

    def test_021d_naming_spec_builtin_canonical_alias(self):
        """Naming spec: builtin.<name> resolves to the same model as the bare name."""
        bare_response = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(bare_response.status_code, 200)
        self.assertEqual(bare_response.json()["id"], ENDPOINT_TEST_MODEL)

        canonical_response = requests.get(
            f"{self.base_url}/models/builtin.{ENDPOINT_TEST_MODEL}",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(canonical_response.status_code, 200)
        # When the built-in is the precedence-winner (no shadowing), the API
        # emits the bare id regardless of which form the client requested.
        self.assertEqual(canonical_response.json()["id"], ENDPOINT_TEST_MODEL)
        self.assertEqual(
            canonical_response.json()["checkpoint"],
            bare_response.json()["checkpoint"],
        )
        print(f"[OK] builtin.{ENDPOINT_TEST_MODEL} alias resolves to bare id")

    def test_021aa_internal_aliases_endpoints(self):
        """Test administrative REST endpoints: POST/GET/DELETE /internal/aliases."""
        alias_name = "test-endpoint-alias"
        target_model = ENDPOINT_TEST_MODEL

        get_res = requests.get(
            f"{self.internal_url}/aliases",
            headers=_auth_headers(),
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(get_res.status_code, 200)
        self.assertIn("aliases", get_res.json())

        try:
            add_res = requests.post(
                f"{self.internal_url}/aliases",
                json={"alias": alias_name, "target": target_model},
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(add_res.status_code, 200)
            self.assertEqual(add_res.json()["alias"], alias_name)
            self.assertEqual(add_res.json()["target"], target_model)

            model_res = requests.get(
                f"{self.base_url}/models/{alias_name}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(model_res.status_code, 200)
            self.assertEqual(model_res.json()["id"], alias_name)

            # Test multi-hop chained alias resolution (alias_hop -> test-endpoint-alias -> ENDPOINT_TEST_MODEL)
            hop_alias = "test-hop-alias"
            add_hop_res = requests.post(
                f"{self.internal_url}/aliases",
                json={"alias": hop_alias, "target": alias_name},
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(add_hop_res.status_code, 200)

            hop_model_res = requests.get(
                f"{self.base_url}/models/{hop_alias}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(hop_model_res.status_code, 200)
            self.assertEqual(hop_model_res.json()["id"], hop_alias)

            del_hop_res = requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(hop_alias)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(del_hop_res.status_code, 200)

            get_res2 = requests.get(
                f"{self.internal_url}/aliases",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(get_res2.status_code, 200)
            aliases = get_res2.json()["aliases"]
            found = any(a["alias"] == alias_name for a in aliases)
            self.assertTrue(found)

        finally:
            del_res = requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(alias_name)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertIn(del_res.status_code, (200, 404))

        model_res_del = requests.get(
            f"{self.base_url}/models/{alias_name}",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(model_res_del.status_code, 404)
        print(f"[OK] /internal/aliases POST/GET/DELETE verified")

    def test_021ab_alias_resolves_on_every_surface(self):
        """An alias means the same model on OpenAI, Ollama and Anthropic surfaces."""
        alias_name = "test-surface-alias"
        target_model = ENDPOINT_TEST_MODEL

        add_res = requests.post(
            f"{self.internal_url}/aliases",
            headers=_auth_headers(),
            json={"alias": alias_name, "target": target_model},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(add_res.status_code, 200)

        try:
            model_res = requests.get(
                f"{self.base_url}/models/{alias_name}", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(model_res.status_code, 200)
            self.assertEqual(model_res.json()["id"], alias_name)

            ollama_res = requests.post(
                f"http://localhost:{PORT}/api/chat",
                json={
                    "model": alias_name,
                    "messages": [
                        {"role": "user", "content": "Reply with the word ok."}
                    ],
                    "stream": False,
                    "options": {"num_predict": 4},
                },
                timeout=240,
            )
            self.assertEqual(ollama_res.status_code, 200, ollama_res.text)
            self.assertEqual(ollama_res.json()["model"], target_model)

            anthropic_res = requests.post(
                f"http://localhost:{PORT}/v1/messages",
                headers=_auth_headers(),
                json={
                    "model": alias_name,
                    "max_tokens": 4,
                    "messages": [
                        {"role": "user", "content": "Reply with the word ok."}
                    ],
                },
                timeout=240,
            )
            self.assertEqual(anthropic_res.status_code, 200, anthropic_res.text)
            self.assertEqual(anthropic_res.json()["model"], target_model)
        finally:
            requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(alias_name)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )

        gone_res = requests.get(
            f"{self.base_url}/models/{alias_name}", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(gone_res.status_code, 404)
        print("[OK] alias resolves on OpenAI, Ollama and Anthropic surfaces")

    def test_021e_naming_spec_user_shadows_builtin(self):
        """Naming spec: a user.X registration shadows a built-in X.

        The user model wins precedence and emits as the bare name; the built-in
        is shadowed and emits as builtin.X. Both must remain visible.
        """
        user_canonical = f"user.{ENDPOINT_TEST_MODEL}"
        shadowed_id = f"builtin.{ENDPOINT_TEST_MODEL}"

        try:
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": user_canonical,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_response.status_code, 200)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            listed = {m["id"]: m for m in models_response.json()["data"]}
            model_ids = set(listed)

            self.assertIn(
                ENDPOINT_TEST_MODEL,
                model_ids,
                "Bare id should be present (user model winner)",
            )
            self.assertIn(
                shadowed_id,
                model_ids,
                "Shadowed built-in should expose its builtin.<name> id",
            )
            self.assertNotIn(
                user_canonical,
                model_ids,
                "Winning user model should NOT also appear under user.<name>",
            )

            self.assertIs(listed[ENDPOINT_TEST_MODEL]["user_registered"], True)
            self.assertIs(listed[shadowed_id]["user_registered"], False)

            # All three input forms must resolve.
            for input_id in [ENDPOINT_TEST_MODEL, user_canonical, shadowed_id]:
                r = requests.get(
                    f"{self.base_url}/models/{input_id}",
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(r.status_code, 200, f"Failed to resolve {input_id}")

            # Bare and user.* should resolve to the same record (the user model).
            bare_info = requests.get(
                f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            user_info = requests.get(
                f"{self.base_url}/models/{user_canonical}",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            self.assertEqual(bare_info["checkpoint"], user_info["checkpoint"])
            self.assertEqual(bare_info["id"], user_info["id"])  # both emit bare

            # builtin.* should resolve to a different record (the built-in).
            builtin_info = requests.get(
                f"{self.base_url}/models/{shadowed_id}",
                timeout=TIMEOUT_DEFAULT,
            ).json()
            self.assertEqual(builtin_info["id"], shadowed_id)
            self.assertNotEqual(builtin_info["checkpoint"], bare_info["checkpoint"])
            self.assertIs(bare_info["user_registered"], True)
            self.assertIs(user_info["user_registered"], True)
            self.assertIs(builtin_info["user_registered"], False)

            print(f"[OK] user.{ENDPOINT_TEST_MODEL} shadows built-in cleanly")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": user_canonical},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021j_register_user_collection(self):
        """Register a user-defined collection via POST /pull."""
        canonical_name = f"user.TestColl-{uuid.uuid4().hex[:8]}"
        # Registered collections list under their canonical `user.` id; the bare
        # name stays a resolvable alias but is not emitted as a list row.
        bare_name = canonical_name[5:]

        try:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            self.assertEqual(response.json()["status"], "success")

            # Show all so user.* models are visible
            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            ids = [m["id"] for m in models_response.json()["data"]]
            self.assertIn(
                canonical_name,
                ids,
                f"{canonical_name} should appear in /models under its user. id",
            )
            self.assertNotIn(
                bare_name,
                ids,
                "Collection must not also be listed under its bare name",
            )
            entry = next(
                m for m in models_response.json()["data"] if m["id"] == canonical_name
            )
            self.assertEqual(entry.get("recipe"), "collection.omni")
            self.assertEqual(entry.get("components"), [ENDPOINT_TEST_MODEL])
            self.assertTrue(
                entry.get("downloaded"),
                "Collection should report downloaded=true when all components are downloaded",
            )

            # The plain /models surface (downloaded-only, no show_all) is the one
            # the PR explicitly promises alongside ?show_all=true — assert the
            # same prefixed-id contract holds there.
            plain_response = requests.get(
                f"{self.base_url}/models",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(plain_response.status_code, 200)
            plain_ids = [m["id"] for m in plain_response.json()["data"]]
            self.assertIn(
                canonical_name,
                plain_ids,
                f"{canonical_name} should appear in plain /models under its user. id",
            )
            self.assertNotIn(
                bare_name,
                plain_ids,
                "Collection must not be listed under its bare name on plain /models",
            )

            # Both the bare and prefixed ids still resolve on GET /models/{id}.
            for lookup in (canonical_name, bare_name):
                single = requests.get(
                    f"{self.base_url}/models/{lookup}",
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(
                    single.status_code, 200, f"{lookup} should resolve: {single.text}"
                )
                self.assertEqual(single.json().get("id"), canonical_name)

            print(f"[OK] Registered omni collection: {canonical_name}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021j1_register_user_router_collection(self):
        """A registered router collection lists under its canonical `user.` id.

        Mirrors test_021j for collection.router, so the prefixed-id listing
        contract is verified for both collection recipes (issue #2788).
        """
        canonical_name = f"user.TestRouter-{uuid.uuid4().hex[:8]}"
        bare_name = canonical_name[5:]

        try:
            response = self._pull_router_collection(canonical_name)
            self.assertEqual(response.status_code, 200, response.text)
            self.assertEqual(response.json()["status"], "success")

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            ids = [m["id"] for m in models_response.json()["data"]]
            self.assertIn(
                canonical_name,
                ids,
                f"{canonical_name} should appear in /models under its user. id",
            )
            self.assertNotIn(
                bare_name,
                ids,
                "Router collection must not also be listed under its bare name",
            )
            entry = next(
                m for m in models_response.json()["data"] if m["id"] == canonical_name
            )
            self.assertEqual(entry.get("recipe"), "collection.router")

            # Both the bare and prefixed ids still resolve on GET /models/{id}.
            for lookup in (canonical_name, bare_name):
                single = requests.get(
                    f"{self.base_url}/models/{lookup}",
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(
                    single.status_code, 200, f"{lookup} should resolve: {single.text}"
                )
                self.assertEqual(single.json().get("id"), canonical_name)

            print(f"[OK] Registered router collection: {canonical_name}")
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021j2_collection_lists_prefixed_in_ollama_tags(self):
        """Ollama /api/tags emits the canonical `user.` collection id (issue #2788).

        The prefixed-id listing contract is global, not OpenAI-only: /api/tags is
        backed by the same get_downloaded_models() mapping as /v1/models. /api/show
        and invocation must still accept both the bare and prefixed forms via the
        resolvable alias.
        """
        canonical_name = f"user.OllamaColl-{uuid.uuid4().hex[:8]}"
        bare_name = canonical_name[5:]
        ollama_base = f"http://localhost:{PORT}/api"

        try:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)

            tags = requests.get(f"{ollama_base}/tags", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(tags.status_code, 200, tags.text)
            # Ollama appends a ":latest" tag to every model id.
            names = {m["name"] for m in tags.json()["models"]}
            models = {m["model"] for m in tags.json()["models"]}
            self.assertIn(
                f"{canonical_name}:latest",
                names,
                f"/api/tags should list the collection as {canonical_name}:latest",
            )
            self.assertEqual(names, models)
            self.assertNotIn(
                f"{bare_name}:latest",
                names,
                "Collection must not also appear under its bare name in /api/tags",
            )

            # /api/show must resolve both the bare and prefixed forms.
            for lookup in (canonical_name, bare_name):
                show = requests.post(
                    f"{ollama_base}/show",
                    json={"model": lookup},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(
                    show.status_code,
                    200,
                    f"{lookup} should resolve on /api/show: {show.text}",
                )

            print(f"[OK] /api/tags lists collection prefixed: {canonical_name}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021j_register_user_collection_with_system_prompt(self):
        """A registered user collection round-trips an optional system_prompt.

        Verifies the per-collection override path documented in
        docs/dev/lemonade-omni.md: a custom omni model can ship its own
        system_prompt template; the global default in toolDefinitions.json is
        the fallback. The wire surface must echo the field on GET /models/{id}
        and on /models?show_all=true so the desktop app can read it back when
        re-opening the Omni Model editor.
        """
        canonical_name = f"user.PromptColl-{uuid.uuid4().hex[:8]}"
        public_name = canonical_name[5:]
        prompt_template = (
            "You are a focused tester. Tools available:\n\n"
            "{tool_list}\n\n"
            "Use them sparingly.{tool_guidance}"
        )

        try:
            response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL],
                    "system_prompt": prompt_template,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)

            single = requests.get(
                f"{self.base_url}/models/{public_name}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(single.status_code, 200)
            self.assertEqual(
                single.json().get("system_prompt"),
                prompt_template,
                "GET /models/{id} must echo the registered system_prompt verbatim.",
            )

            listing = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(listing.status_code, 200)
            entry = next(
                (m for m in listing.json()["data"] if m["id"] == canonical_name),
                None,
            )
            self.assertIsNotNone(entry)
            self.assertEqual(entry.get("system_prompt"), prompt_template)

            print(f"[OK] system_prompt round-tripped for {public_name}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021k_register_collection_missing_components(self):
        """Collections referencing unknown components are rejected with 400."""
        canonical_name = f"user.BadColl-{uuid.uuid4().hex[:8]}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": canonical_name,
                "recipe": "collection.omni",
                "components": [f"user.does-not-exist-{uuid.uuid4().hex[:6]}"],
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("not registered", response.json().get("error", "").lower())
        print("[OK] Unknown component rejected with 400")

    def test_021l_register_collection_empty_array(self):
        """Empty components is rejected with 400."""
        canonical_name = f"user.EmptyColl-{uuid.uuid4().hex[:8]}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": canonical_name,
                "recipe": "collection.omni",
                "components": [],
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("components", response.json().get("error", ""))
        print("[OK] Empty components rejected with 400")

    def test_021m_register_collection_no_user_prefix(self):
        """Collection name without user. prefix is rejected with 400."""
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": f"NoPrefixColl-{uuid.uuid4().hex[:8]}",
                "recipe": "collection.omni",
                "components": [ENDPOINT_TEST_MODEL],
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("user.", response.json().get("error", ""))
        print("[OK] Missing user. prefix rejected with 400")

    def test_021n_register_collection_self_reference(self):
        """A collection that lists itself in components is rejected."""
        canonical_name = f"user.SelfRef-{uuid.uuid4().hex[:8]}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": canonical_name,
                "recipe": "collection.omni",
                "components": [canonical_name],
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("itself", response.json().get("error", "").lower())
        print("[OK] Self-reference rejected with 400")

    def test_021p_collection_components_canonicalized(self):
        """Client may register a collection using a component's public alias.
        Storage must canonicalize so downstream cache-key lookups
        (check_component_downloaded / update_model_in_cache) match; the wire
        format then re-emits components under their public names for
        consistency with the `id` field."""
        suffix = uuid.uuid4().hex[:8]
        component_canonical = f"user.AliasComp-{suffix}"
        # Unique user.<name> entries surface under the bare public alias.
        component_alias = component_canonical[5:]
        collection_name = f"user.AliasColl-{suffix}"
        try:
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": component_canonical,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            # Register collection using the bare alias for the component.
            coll_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": collection_name,
                    "recipe": "collection.omni",
                    "components": [component_alias],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(coll_response.status_code, 200, coll_response.text)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            entry = next(
                (
                    m
                    for m in models_response.json()["data"]
                    if m["id"] == collection_name
                ),
                None,
            )
            self.assertIsNotNone(entry)
            self.assertEqual(
                entry.get("components"),
                [component_alias],
                "Wire-format components must use public names (same namespace as `id`)",
            )
            # `downloaded` can only be True if the internal cache-key lookup
            # found the component under its canonical name — this is the real
            # proof that storage canonicalized the aliased input.
            self.assertTrue(
                entry.get("downloaded"),
                "Cache-key lookups must find the canonically-stored component",
            )
            print("[OK] Aliased component canonicalized in storage, public on wire")
        finally:
            for name in (collection_name, component_canonical):
                try:
                    requests.post(
                        f"{self.base_url}/delete",
                        json={"model_name": name},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass

    def test_021t_inline_collection_missing_def_rejected(self):
        """Inline collection imports fail closed: a component with no matching
        definition in `models` (and not already registered) must be rejected,
        not silently dropped into a smaller, different collection."""
        suffix = uuid.uuid4().hex[:8]
        collection_name = f"user.InlineColl-{suffix}"
        defined = f"InlineComp-{suffix}"
        missing = f"MissingComp-{suffix}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": collection_name,
                "recipe": "collection.omni",
                # `components` lists two, but `models` defines only one and the
                # other is not a registered model -> the import must be rejected.
                "components": [defined, missing],
                "models": [
                    {
                        "model_name": defined,
                        "recipe": "llamacpp",
                        "checkpoints": {"main": USER_MODEL_MAIN_CHECKPOINT},
                    }
                ],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("matching definition", response.json().get("error", "").lower())

        # Fail-closed: the rejected collection must not have been persisted.
        models_response = requests.get(
            f"{self.base_url}/models?show_all=true",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(models_response.status_code, 200)
        ids = {m["id"] for m in models_response.json()["data"]}
        self.assertNotIn(
            collection_name,
            ids,
            "Rejected inline collection must not be persisted",
        )
        print("[OK] Inline collection with missing component def rejected with 400")

    def test_021u_inline_collection_invalid_def_rejected(self):
        """Inline collection imports fail closed on a *malformed* component def:
        a `models` entry whose name matches but is missing the minimum a real
        registration needs (recipe + checkpoint) must be rejected up front, not
        registered as a half-defined user.* model that fails later mid-download."""
        suffix = uuid.uuid4().hex[:8]
        collection_name = f"user.InvalidColl-{suffix}"
        comp = f"InvalidComp-{suffix}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": collection_name,
                "recipe": "collection.omni",
                "components": [comp],
                # Name matches `components`, but the def has no recipe and no
                # checkpoint -> not a usable registration -> must be rejected.
                "models": [{"model_name": comp}],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("incomplete definition", response.json().get("error", "").lower())

        # Fail-closed: neither the collection nor the half-defined component
        # may have been persisted as a side effect.
        models_response = requests.get(
            f"{self.base_url}/models?show_all=true",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(models_response.status_code, 200)
        ids = {m["id"] for m in models_response.json()["data"]}
        self.assertNotIn(collection_name, ids, "Rejected collection must not persist")
        self.assertNotIn(comp, ids, "Half-defined component must not be registered")
        print("[OK] Inline collection with invalid component def rejected with 400")

    def test_021v_collection_self_reference_bare_name_rejected(self):
        """A collection that lists itself as a component by its *bare* name (e.g.
        `user.MyCol` with components ["MyCol"]) must be rejected, not just the
        exact `user.`-qualified spelling — otherwise it resolves back to itself."""
        suffix = uuid.uuid4().hex[:8]
        bare = f"SelfRefColl-{suffix}"
        collection_name = f"user.{bare}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": collection_name,
                "recipe": "collection.omni",
                # Bare self-reference: must be caught by the bare-form comparison.
                "components": [bare],
                "models": [
                    {
                        "model_name": bare,
                        "recipe": "collection.omni",
                        "components": [ENDPOINT_TEST_MODEL],
                    }
                ],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("reference itself", response.json().get("error", "").lower())

        models_response = requests.get(
            f"{self.base_url}/models?show_all=true",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(models_response.status_code, 200)
        ids = {m["id"] for m in models_response.json()["data"]}
        self.assertNotIn(bare, ids, "Self-referential collection must not persist")
        print("[OK] Bare-name self-referential collection rejected with 400")

    def _server_hf_cache_root(self, probe_repo_dir):
        """Return the HF cache root the *server* actually uses, verified by
        locating a repo dir the server already downloaded (`probe_repo_dir`), or
        None if it can't be located from this process.

        The server's cache may live somewhere the test process can't compute or
        read — e.g. a config.json `models_dir` override, or a packaged server
        (macOS .pkg) running under a different user/HOME. We probe candidates
        (config models_dir, then env/platform defaults) for a known-downloaded
        repo; if none match, the test can't stage a manifest where the server
        will read it, so the caller should skip."""
        candidates = []
        try:
            cfg = requests.get(
                f"http://localhost:{PORT}/internal/config", timeout=TIMEOUT_DEFAULT
            ).json()
            models_dir = cfg.get("models_dir", "") or ""
            if models_dir and models_dir != "auto" and os.path.isabs(models_dir):
                candidates.append(models_dir)
        except Exception:
            pass
        candidates.extend(get_hf_cache_dir_candidates())
        for root in candidates:
            if os.path.isdir(os.path.join(root, probe_repo_dir)):
                return root
        return None

    def _write_collection_manifest(self, cache_root, repo_id, components, models):
        """Write a fake HF-cached collection manifest for `repo_id` into the HF
        cache (refs/main + a snapshot dir), mimicking a repo pulled by
        `lemonade pull <org>/<repo>`. Returns the repo cache dir path."""
        repo_dir = os.path.join(cache_root, "models--" + repo_id.replace("/", "--"))
        snapshot = os.path.join(repo_dir, "snapshots", "rev1")
        os.makedirs(snapshot, exist_ok=True)
        os.makedirs(os.path.join(repo_dir, "refs"), exist_ok=True)
        with open(os.path.join(repo_dir, "refs", "main"), "w", encoding="utf-8") as f:
            f.write("rev1")
        manifest = {
            "model_name": repo_id.split("/")[-1],
            "recipe": "collection.omni",
            "checkpoints": {"main": ""},
            "components": components,
            "models": models,
        }
        # Content-based discovery: the filename is not load-bearing for the cache
        # reader, but use the documented <RepoName>.json convention anyway.
        with open(
            os.path.join(snapshot, repo_id.split("/")[-1] + ".json"),
            "w",
            encoding="utf-8",
        ) as f:
            json.dump(manifest, f)
        return repo_dir

    def _collection_components(self, model_id):
        r = requests.get(f"{self.base_url}/models/{model_id}", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(r.status_code, 200, r.text)
        return r.json().get("components", [])

    def test_021w_hf_backed_collection_refresh_is_pointer_only(self):
        """HF-backed collections are pointer-only: the pull body is just a repo
        pointer (the real `lemonade pull <org>/<repo>` shape — no inline
        components/models), /pull resolves components from the manifest on disk,
        nothing is persisted in user_models.json, and a changed manifest is
        reflected on re-pull (the Codex/fl0rianr staleness scenario). The staged
        manifest stands in for what /pull's own download step writes to disk;
        the real network download of the manifest is exercised by server_omni.py.
        Uses already-downloaded components so the refresh needs no network."""
        suffix = uuid.uuid4().hex[:8]
        repo_id = f"lemontest/RefreshKit-{suffix}"
        collection = f"user.RefreshKit-{suffix}"
        # Component A: the always-present built-in test model.
        comp_a = ENDPOINT_TEST_MODEL
        a_def = {
            "model_name": comp_a,
            "recipe": "llamacpp",
            "checkpoints": {"main": USER_MODEL_MAIN_CHECKPOINT},
        }
        # Component B: a user model we pre-pull so it is already downloaded; the
        # refresh that adds it must not require a network fetch.
        comp_b = f"RefreshB-{suffix}"
        b_def = {
            "model_name": comp_b,
            "recipe": "llamacpp",
            "checkpoints": {"main": USER_MODEL_MAIN_CHECKPOINT},
        }
        repo_dir = None
        try:
            # Pre-download component B as a standalone user model.
            pull_b = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": f"user.{comp_b}",
                    "recipe": b_def["recipe"],
                    "checkpoints": b_def["checkpoints"],
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_b.status_code, 200, pull_b.text)

            # Discover the server's real HF cache root by locating the repo it
            # just downloaded for component B (config models_dir overrides can put
            # it where the test side wouldn't compute, e.g. macOS .pkg installs).
            b_repo_dir = "models--" + USER_MODEL_MAIN_CHECKPOINT.split(":")[0].replace(
                "/", "--"
            )
            cache_root = self._server_hf_cache_root(b_repo_dir)
            if cache_root is None:
                self.skipTest(
                    "Cannot locate the server's HF cache from the test process "
                    "(e.g. packaged server under a different user); the HF-backed "
                    "refresh path is covered end-to-end by server_omni.py."
                )

            # Manifest v1 on disk (stands in for /pull's own manifest download).
            repo_dir = self._write_collection_manifest(
                cache_root, repo_id, [comp_a], [a_def]
            )

            # Register the HF-backed collection with the real hf_pull POINTER body:
            # model name + recipe + the repo as the checkpoint. No inline
            # components/models — /pull resolves them from the manifest on disk.
            reg = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": collection,
                    "recipe": "collection.omni",
                    "checkpoints": {"main": repo_id},
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(reg.status_code, 200, reg.text)

            # Pointer-only: components must NOT be persisted in the registry.
            self.assertEqual(
                sorted(self._collection_components(collection)),
                sorted([comp_a]),
                "Collection should expose the manifest's single component",
            )

            # Manifest v2: add component B upstream, then refresh via re-pull.
            self._write_collection_manifest(
                cache_root, repo_id, [comp_a, comp_b], [a_def, b_def]
            )
            refresh = requests.post(
                f"{self.base_url}/pull",
                json={"model_name": collection, "stream": False},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(refresh.status_code, 200, refresh.text)

            # The new component must now be reflected — proving the registry did
            # not shadow the refreshed manifest with a stale persisted list. A
            # unique user.* component surfaces under its bare public name.
            components = self._collection_components(collection)
            self.assertIn(comp_a, components)
            self.assertIn(
                comp_b,
                components,
                "Refreshed manifest's added component must appear after re-pull",
            )
            print("[OK] HF-backed collection refresh reflects changed manifest")
        finally:
            for name in (collection, f"user.{comp_b}"):
                try:
                    requests.post(
                        f"{self.base_url}/delete",
                        json={"model_name": name},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass
            if repo_dir and os.path.isdir(repo_dir):
                shutil.rmtree(repo_dir, ignore_errors=True)

    def test_021x_reject_nested_collection_by_name(self):
        """Nested collections are not supported: a collection whose component
        names an already-registered collection (here the built-in
        LMX-Omni-5.5B-Lite) must be rejected — components must be leaf models."""
        collection_name = f"user.NestByName-{uuid.uuid4().hex[:8]}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": collection_name,
                "recipe": "collection.omni",
                "components": ["LMX-Omni-5.5B-Lite"],  # a built-in collection
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("not collections", response.json().get("error", "").lower())
        ids = {
            m["id"]
            for m in requests.get(
                f"{self.base_url}/models?show_all=true", timeout=TIMEOUT_DEFAULT
            ).json()["data"]
        }
        self.assertNotIn(collection_name, ids, "Rejected collection must not persist")
        print("[OK] Nested collection (component is a registered collection) rejected")

    def test_021y_reject_nested_collection_inline_def(self):
        """Nested collections are not supported: a component whose inline `models`
        definition is itself a collection (recipe collection.omni) must be
        rejected, not registered."""
        suffix = uuid.uuid4().hex[:8]
        collection_name = f"user.NestInline-{suffix}"
        child = f"NestChild-{suffix}"
        response = requests.post(
            f"{self.base_url}/pull",
            json={
                "model_name": collection_name,
                "recipe": "collection.omni",
                "components": [child],
                "models": [
                    {
                        "model_name": child,
                        "recipe": "collection.omni",  # nested → must be rejected
                        "components": [ENDPOINT_TEST_MODEL],
                    }
                ],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("not collections", response.json().get("error", "").lower())
        ids = {
            m["id"]
            for m in requests.get(
                f"{self.base_url}/models?show_all=true", timeout=TIMEOUT_DEFAULT
            ).json()["data"]
        }
        self.assertNotIn(collection_name, ids, "Rejected collection must not persist")
        self.assertNotIn(child, ids, "Nested child collection must not be registered")
        print("[OK] Nested collection (inline collection component def) rejected")

    def test_021o_load_collection_routes_through_component_branch(self):
        """POST /load on a collection must not route the collection itself
        through the generic HF download path (collections have no checkpoint).
        Component cascading is the only legitimate download path."""
        canonical_name = f"user.LoadColl-{uuid.uuid4().hex[:8]}"
        try:
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            load_response = requests.post(
                f"{self.base_url}/load",
                json={"model_name": canonical_name},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(load_response.status_code, 200, load_response.text)
            self.assertEqual(load_response.json().get("recipe"), "collection.omni")
            print("[OK] Load on collection succeeded via component branch")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": ENDPOINT_TEST_MODEL},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021z_router_collection_chat_dispatch(self):
        """A collection.router model flips /chat/completions into engine mode
        (#2385): the recipe is the trigger — no "auto", no /v1/route. The
        routing engine selects a candidate and the request is dispatched to it,
        returning a real completion produced by the engine-selected model."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterColl-{suffix}"
        public_name = canonical_name[5:]
        try:
            # Register a collection.router whose only candidate is the test
            # model. Both the keyword rule and the fail-open default resolve to
            # ENDPOINT_TEST_MODEL, so any input dispatches there.
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical_name,
                    "version": "1",
                    "recipe": "collection.router",
                    "components": [ENDPOINT_TEST_MODEL],
                    "routing": {
                        "candidates": [ENDPOINT_TEST_MODEL],
                        "default_model": ENDPOINT_TEST_MODEL,
                        "rules": [
                            {
                                "id": "code-to-test-model",
                                "match": {"keywords_any": ["code", "def "]},
                                "route_to": ENDPOINT_TEST_MODEL,
                            }
                        ],
                    },
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            # Addressing the collection.router model by name must return a real
            # completion produced by the engine-selected candidate.
            chat_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [
                        {"role": "user", "content": "Please write code for me"}
                    ],
                    "max_tokens": 8,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(chat_response.status_code, 200, chat_response.text)
            body = chat_response.json()
            self.assertIn("choices", body)
            self.assertTrue(
                body["choices"], "engine-routed completion must have choices"
            )
            message = body["choices"][0].get("message", {})
            self.assertIsInstance(message.get("content"), str)
            # The response reflects the engine-selected candidate, not the
            # collection.router alias that was addressed.
            self.assertNotEqual(
                body.get("model"),
                public_name,
                "response model must be the routed candidate, not the router alias",
            )
            route = body.get("x_lemonade_route")
            self.assertIsInstance(route, dict)
            self.assertEqual(route.get("version"), "1")
            self.assertEqual(route.get("route_to"), ENDPOINT_TEST_MODEL)
            self.assertEqual(route.get("matched_rule"), "code-to-test-model")
            self.assertEqual(route.get("default_used"), False)
            self.assertEqual(route.get("outputs"), {})
            self.assertNotIn("trace", route, "trace must be opt-in via route_trace")
            self.assertEqual(
                chat_response.headers.get("x-lemonade-route"),
                "code-to-test-model",
            )

            default_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "Hello there"}],
                    "max_tokens": 8,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(default_response.status_code, 200, default_response.text)
            default_body = default_response.json()
            default_route = default_body.get("x_lemonade_route")
            self.assertIsInstance(default_route, dict)
            self.assertEqual(default_route.get("route_to"), ENDPOINT_TEST_MODEL)
            self.assertEqual(default_route.get("matched_rule"), "")
            self.assertEqual(default_route.get("default_used"), True)
            self.assertEqual(default_route.get("outputs"), {})
            self.assertNotIn("trace", default_route)
            self.assertEqual(
                default_response.headers.get("x-lemonade-route"), "default"
            )
            print(f"[OK] collection.router dispatched {public_name} -> completion")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": ENDPOINT_TEST_MODEL},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021zh_router_collection_repull_overwrite(self):
        """Re-pulling an already-registered collection.router under the same
        name must succeed (#2703). On overwrite the registration data is
        enriched with the persisted registry source; that internal field must
        not reach the strict routing-policy parser, which would otherwise reject
        it as an unknown root key."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterRepull-{suffix}"
        collection_body = {
            "model_name": canonical_name,
            "version": "1",
            "recipe": "collection.router",
            "components": [ENDPOINT_TEST_MODEL],
            "routing": {
                "candidates": [ENDPOINT_TEST_MODEL],
                "default_model": ENDPOINT_TEST_MODEL,
                "rules": [
                    {
                        "id": "always-test-model",
                        "match": {"keywords_any": ["code"]},
                        "route_to": ENDPOINT_TEST_MODEL,
                    }
                ],
            },
        }
        try:
            # Initial registration.
            first = requests.post(
                f"{self.base_url}/pull",
                json=collection_body,
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(first.status_code, 200, first.text)
            self.assertEqual(first.json()["status"], "success")

            # Re-pull the identical body (no explicit source/registry_source).
            # The overwrite path injects the persisted registry source into the
            # registration data; validating that enriched object used to 500
            # with "collection contains unknown key 'source'".
            second = requests.post(
                f"{self.base_url}/pull",
                json=collection_body,
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(second.status_code, 200, second.text)
            self.assertEqual(second.json()["status"], "success")
            print(f"[OK] collection.router re-pull overwrite: {canonical_name}")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021zi_router_collection_trace_and_outputs(self):
        """route_trace=true returns the full Decision trace and copies rule
        outputs verbatim without interpreting them (#2386)."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterTrace-{suffix}"
        public_name = canonical_name[5:]
        routing = {
            "candidates": [ENDPOINT_TEST_MODEL],
            "default_model": ENDPOINT_TEST_MODEL,
            "rules": [
                {
                    "id": "code-to-test-model",
                    "match": {"keywords_any": ["code", "def "]},
                    "route_to": ENDPOINT_TEST_MODEL,
                    "outputs": {"verdict": "warn"},
                }
            ],
        }
        try:
            pull_response = self._pull_router_collection(
                canonical_name, routing=routing
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            chat_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [
                        {"role": "user", "content": "Please write code for me"}
                    ],
                    "route_trace": True,
                    "max_tokens": 8,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(chat_response.status_code, 200, chat_response.text)
            body = chat_response.json()
            self.assertIn("choices", body)
            route = body.get("x_lemonade_route")
            self.assertIsInstance(route, dict)
            self.assertEqual(route.get("outputs"), {"verdict": "warn"})
            self.assertEqual(route.get("matched_rule"), "code-to-test-model")
            trace = route.get("trace")
            self.assertIsInstance(trace, list)
            self.assertTrue(trace)
            self.assertTrue(
                any(
                    entry.get("condition") == "keywords_any"
                    and entry.get("result") is True
                    for entry in trace
                ),
                f"route trace must include the matched keywords condition: {trace}",
            )
            # Core must not interpret trust outputs as content-filter behavior.
            choice = body["choices"][0]
            self.assertNotEqual(choice.get("finish_reason"), "content_filter")
            print(f"[OK] collection.router route_trace returned Decision trace")
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zs_routing_validate_deterministic_match(self):
        """/routing/validate runs an ad-hoc (unregistered) policy document and
        returns the matched rule plus its full trace, without requiring the
        policy to be attached to a registered model."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "code-to-big",
                        "match": {
                            "any": [
                                {
                                    "keywords_any": [
                                        "def ",
                                        "function",
                                        "stack trace",
                                        "compile",
                                    ]
                                },
                                {"regex": "```[a-z]*"},
                            ]
                        },
                        "route_to": "vllm.qwen3-32b",
                    },
                    {
                        "id": "long-context-to-big",
                        "match": {"min_chars": 4000},
                        "route_to": "vllm.qwen3-32b",
                    },
                ],
            },
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "please write a def to reverse a list"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        decision = response.json()["decision"]
        self.assertEqual(decision["route_to"], "vllm.qwen3-32b")
        self.assertEqual(decision["matched_rule"], "code-to-big")
        self.assertFalse(decision["default_used"])
        trace = decision.get("trace")
        self.assertIsInstance(trace, list)
        self.assertTrue(trace)
        self.assertTrue(
            any(
                entry.get("condition") == "keywords_any" and entry.get("result") is True
                for entry in trace
            ),
            f"trace must include the matched keywords condition: {trace}",
        )
        print("[OK] /routing/validate matched a deterministic keyword rule")

    def test_021zsa_routing_validate_applies_turns(self):
        """The turns argument reaches min_turns: 1 turn falls through, 3 turns
        match, and a count above LLONG_MAX, or a float above 2^64, is not
        wrapped down to 1."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "deep-to-big",
                        "match": {"min_turns": 3},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        for turns, expected_rule in (
            (1, ""),
            (3, "deep-to-big"),
            (9223372036854775808, "deep-to-big"),
            (1e20, "deep-to-big"),
        ):
            with self.subTest(turns=turns):
                response = requests.post(
                    f"{self.base_url}/routing/validate",
                    json={"policy": policy, "prompt": "hello", "turns": turns},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertEqual(
                    response.json()["decision"]["matched_rule"], expected_rule
                )
        print("[OK] /routing/validate applies turns to min_turns")

    def test_021zt_routing_validate_default_fallthrough(self):
        """A prompt matching no rule falls through to the declared default_model."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "code-to-big",
                        "match": {"keywords_any": ["def ", "function"]},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "what's the weather like today?"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        decision = response.json()["decision"]
        self.assertEqual(decision["route_to"], "Qwen3-8B-GGUF")
        self.assertTrue(decision["default_used"])
        print("[OK] /routing/validate fell through to the default model")

    def test_021zta_routing_validate_total_chars_uses_prompt_length(self):
        """A test prompt is a single turn with no history, so `min_total_chars`
        measures the prompt itself — the same equality the history-less
        completions form gives. A context that left the total at 0 would make
        every whole-conversation rule untestable in the Router Builder."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "long-conversation-to-big",
                        "match": {"min_total_chars": 100},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        long_prompt = "tell me more about this topic. " * 10  # 310 chars
        self.assertGreater(len(long_prompt), 100)
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": long_prompt},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        decision = response.json()["decision"]
        self.assertEqual(decision["route_to"], "vllm.qwen3-32b")
        self.assertEqual(decision["matched_rule"], "long-conversation-to-big")
        self.assertFalse(decision["default_used"])
        self.assertTrue(
            any(
                entry.get("condition") == "min_total_chars"
                and entry.get("result") is True
                for entry in decision.get("trace", [])
            ),
            f"trace must include the matched min_total_chars condition: {decision}",
        )

        short_response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hi"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(short_response.status_code, 200, short_response.text)
        self.assertTrue(short_response.json()["decision"]["default_used"])
        print("[OK] /routing/validate measures min_total_chars on the test prompt")

    def test_021zu_routing_validate_bad_policy_returns_400(self):
        """A malformed policy (missing the required 'routing' key) is rejected
        with a 400 and a clear error message, not a crash."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF"],
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400)
        self.assertIn("error", response.json())
        print("[OK] /routing/validate rejected a malformed policy with 400")

    def test_021zv_routing_validate_undeclared_component_returns_400(self):
        """/routing/validate only relaxes live-registry resolution (an
        identity resolve_component), not internal consistency — a candidate,
        default_model, rule route_to, or classifier model that isn't listed
        in collection.components is rejected with a 400, same as the normal
        collection-registration path would reject it."""
        policy_undeclared_candidate = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF"],  # "vllm.qwen3-32b" is not declared
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "code-to-big",
                        "match": {"keywords_any": ["def "]},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy_undeclared_candidate, "prompt": "hello"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("vllm.qwen3-32b", response.json()["error"])

        policy_undeclared_classifier_model = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "classifiers": [
                    {
                        "id": "pii",
                        "type": "classifier",
                        # not listed in collection.components
                        "model": "undeclared-classifier-model",
                        "labels": ["safe", "unsafe"],
                    }
                ],
                "rules": [
                    {
                        "id": "flag-to-big",
                        "match": {"classifier": "pii", "label": "unsafe"},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy_undeclared_classifier_model, "prompt": "hello"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400, response.text)
        self.assertIn("undeclared-classifier-model", response.json()["error"])
        print(
            "[OK] /routing/validate rejected undeclared candidate/classifier-model references with 400"
        )

    def test_021zm_routing_validate_llm_router_fails_open_returns_200(self):
        """The 'llm' router type is fully implemented: the parser desugars
        routing.router into one llm classifier plus an identity rule per
        candidate (__route_0, __route_1, ...), and the engine runs that live.
        If the router's own model can't run, the classifier fails and its
        identity rules simply don't match, so the engine fails open to
        default_model like any other rule miss — this returns 200 with a
        decision, never a 400."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": [
                "Qwen3-8B-GGUF",
                "Qwen3.5-35B-A3B-GGUF",
                "nonexistent-router-model-021zm",
            ],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "Qwen3.5-35B-A3B-GGUF"],
                "default_model": "Qwen3-8B-GGUF",
                "router": {
                    "type": "llm",
                    "model": "nonexistent-router-model-021zm",
                    "prompt": "Reply with ONLY a model name.",
                },
            },
        }
        response = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        body = response.json()
        decision = body["decision"]
        self.assertTrue(decision["default_used"])
        self.assertEqual(decision["route_to"], "Qwen3-8B-GGUF")

        # The as-authored policy has routing.router and no routing.rules, so a
        # client can't resolve a synthesized matched_rule id (e.g. __route_0)
        # against it. normalized_policy is what the engine actually ran.
        normalized_routing = body["normalized_policy"]["routing"]
        self.assertNotIn("router", normalized_routing)
        self.assertEqual(len(normalized_routing["classifiers"]), 1)
        self.assertEqual(normalized_routing["classifiers"][0]["id"], "__router")
        self.assertEqual(normalized_routing["classifiers"][0]["type"], "llm")
        self.assertEqual(
            [rule["id"] for rule in normalized_routing["rules"]],
            ["__route_0", "__route_1"],
        )
        print(
            "[OK] /routing/validate ran an llm router live and failed open to the default model"
        )

    def test_021zma_routing_validate_runs_transient_llm_router(self):
        """An unregistered policy can load and run its LLM judge temporarily."""

        suffix = uuid.uuid4().hex[:8]
        provider = f"routervalidate{suffix}"
        upstream_id = "mock/transient-judge"
        helper_model = f"{provider}.{upstream_id}"
        default_model = "validate-default"
        routed_model = "validate-routed"
        captured = {}

        def chat_response(req):
            captured["request"] = req
            return {
                "id": "cmpl-transient-router-judge",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model", upstream_id),
                "choices": [
                    {
                        "index": 0,
                        "message": {
                            "role": "assistant",
                            "content": json.dumps(
                                {
                                    "model": routed_model,
                                    "rationale": "The mock judge selected the non-default candidate.",
                                }
                            ),
                        },
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        base_url, stop_provider = self._start_mock_cloud_provider(
            [upstream_id], chat_handler=chat_response
        )
        try:
            install = requests.post(
                f"{self.base_url}/install",
                json={"backend": "cloud", "provider": provider, "base_url": base_url},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(install.status_code, 200, install.text)
            auth = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "dummy-key",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(auth.status_code, 200, auth.text)
            self.assertEqual(auth.json()["models_discovered"], 1)

            policy = {
                "version": "1",
                "recipe": "collection.router",
                "components": [helper_model, default_model, routed_model],
                "routing": {
                    "candidates": [default_model, routed_model],
                    "default_model": default_model,
                    "router": {
                        "type": "llm",
                        "model": helper_model,
                        "prompt": "Choose the best candidate for the prompt.",
                    },
                },
            }
            response = requests.post(
                f"{self.base_url}/routing/validate",
                json={"policy": policy, "prompt": "analyze this request"},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            decision = response.json()["decision"]
            self.assertFalse(decision["default_used"], decision)
            self.assertEqual(decision["route_to"], routed_model)
            self.assertIsNotNone(captured.get("request"), "the judge was not called")

            health_response = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(health_response.status_code, 200, health_response.text)
            health = health_response.json()
            self.assertIn("all_models_loaded", health)
            self.assertIsInstance(health["all_models_loaded"], list)
            loaded = health["all_models_loaded"]
            self.assertNotIn(
                helper_model,
                {model.get("model_name") for model in loaded},
                "a transient validation helper must be released after evaluation",
            )
        finally:
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": helper_model},
                    timeout=TIMEOUT_DEFAULT,
                )
            except requests.RequestException:
                pass
            try:
                requests.post(
                    f"{self.base_url}/uninstall",
                    json={"backend": "cloud", "provider": provider},
                    timeout=TIMEOUT_DEFAULT,
                )
            except requests.RequestException:
                pass
            stop_provider()

    def test_021zn_routing_validate_has_images_flag(self):
        """The has_images request flag flows through to a has_images match
        condition."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "vision-to-big",
                        "match": {"has_images": True},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response_without_image = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "describe this", "has_images": False},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_without_image.status_code, 200)
        self.assertTrue(response_without_image.json()["decision"]["default_used"])

        response_with_image = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "describe this", "has_images": True},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_with_image.status_code, 200)
        decision = response_with_image.json()["decision"]
        self.assertEqual(decision["matched_rule"], "vision-to-big")
        self.assertFalse(decision["default_used"])
        print("[OK] /routing/validate honored the has_images flag")

    def test_021zo_routing_validate_has_tools_flag(self):
        """The has_tools request flag flows through to a has_tools match
        condition."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "tools-to-big",
                        "match": {"has_tools": True},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response_without_tools = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "call a function", "has_tools": False},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_without_tools.status_code, 200)
        self.assertTrue(response_without_tools.json()["decision"]["default_used"])

        response_with_tools = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "call a function", "has_tools": True},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_with_tools.status_code, 200)
        decision = response_with_tools.json()["decision"]
        self.assertEqual(decision["matched_rule"], "tools-to-big")
        self.assertFalse(decision["default_used"])
        print("[OK] /routing/validate honored the has_tools flag")

    def test_021zp_routing_validate_metadata_flag(self):
        """Arbitrary caller-supplied metadata key/value pairs flow through to
        a metadata match condition."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF", "vllm.qwen3-32b"],
                "default_model": "Qwen3-8B-GGUF",
                "rules": [
                    {
                        "id": "tenant-to-big",
                        "match": {"metadata": {"key": "tenant", "equals": "acme"}},
                        "route_to": "vllm.qwen3-32b",
                    }
                ],
            },
        }
        response_without_metadata = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_without_metadata.status_code, 200)
        self.assertTrue(response_without_metadata.json()["decision"]["default_used"])

        response_other_tenant = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "metadata": {"tenant": "other"}},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_other_tenant.status_code, 200)
        self.assertTrue(response_other_tenant.json()["decision"]["default_used"])

        response_matching_tenant = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "metadata": {"tenant": "acme"}},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_matching_tenant.status_code, 200)
        decision = response_matching_tenant.json()["decision"]
        self.assertEqual(decision["matched_rule"], "tenant-to-big")
        self.assertFalse(decision["default_used"])
        print("[OK] /routing/validate honored the metadata flag")

    def test_021zq_routing_validate_bad_metadata_returns_400(self):
        """A malformed 'metadata' field (not an object, or a non-string
        value) is rejected with a 400 and a clear error message."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF"],
                "default_model": "Qwen3-8B-GGUF",
            },
        }
        response_not_object = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "metadata": "not-an-object"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_not_object.status_code, 400)
        self.assertIn("error", response_not_object.json())

        response_bad_value = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "metadata": {"tenant": 123}},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_bad_value.status_code, 400)
        self.assertIn("tenant", response_bad_value.json()["error"])
        print("[OK] /routing/validate rejected malformed metadata with 400")

    def test_021zr_routing_validate_bad_field_types_return_400(self):
        """A malformed 'prompt', 'has_images', or 'has_tools' field (wrong
        JSON type) is rejected with a 400 and a clear error message, not a
        generic server error from an uncaught nlohmann::json type_error."""
        policy = {
            "version": "1",
            "recipe": "collection.router",
            "components": ["Qwen3-8B-GGUF"],
            "routing": {
                "candidates": ["Qwen3-8B-GGUF"],
                "default_model": "Qwen3-8B-GGUF",
            },
        }
        response_bad_prompt = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": 12345},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_bad_prompt.status_code, 400)
        self.assertIn("prompt", response_bad_prompt.json()["error"])

        response_bad_has_images = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "has_images": "yes"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_bad_has_images.status_code, 400)
        self.assertIn("has_images", response_bad_has_images.json()["error"])

        response_bad_has_tools = requests.post(
            f"{self.base_url}/routing/validate",
            json={"policy": policy, "prompt": "hello", "has_tools": "yes"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response_bad_has_tools.status_code, 400)
        self.assertIn("has_tools", response_bad_has_tools.json()["error"])
        print(
            "[OK] /routing/validate rejected malformed prompt/has_images/has_tools types with 400"
        )

    def test_021zj_router_llm_l0a_live(self):
        """L0a live path (#2405), deterministic: the router component is a mock
        cloud model (via _start_mock_cloud_provider) that returns a fixed valid
        {model, rationale} reply, while the candidate is the real local
        ENDPOINT_TEST_MODEL. This exercises the complete production path —
        collection.router -> LlmClassifier -> ClassifierServices::chat ->
        Router::chat_completion -> CloudServer -> strict structured-reply
        parser -> rule evaluation and trace -> real candidate auto-load ->
        candidate completion — without depending on a small local LLM obeying
        a formatting prompt on every platform. Exhaustive parser behavior is
        covered by the C++ RoutingPolicyLlmRouterTest suite; this test
        validates wiring and backend integration, and asserts the live
        adapter constraints on the captured router request."""
        provider = "routercloud"
        upstream_id = "mock/l0a-router"
        router_model = f"{provider}.{upstream_id}"
        candidate_model = ENDPOINT_TEST_MODEL
        pull_model_with_retry(candidate_model)

        fixed_rationale = "The configured candidate handles this request."
        captured = {}

        def chat_response(req):
            captured["request"] = req
            return {
                "id": "cmpl-l0a-router",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model", upstream_id),
                "choices": [
                    {
                        "index": 0,
                        "message": {
                            "role": "assistant",
                            "content": json.dumps(
                                {
                                    "model": candidate_model,
                                    "rationale": fixed_rationale,
                                }
                            ),
                        },
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        base_url, stop_provider = self._start_mock_cloud_provider(
            [upstream_id], chat_handler=chat_response
        )

        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterL0a-{suffix}"
        public_name = canonical_name[5:]
        try:
            # Register + authenticate the mock provider so the router model is
            # discoverable (same flow as the cloud endpoint tests).
            resp = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": provider,
                    "base_url": base_url,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, f"install failed: {resp.text}")
            resp = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "dummy-key",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, f"auth failed: {resp.text}")
            self.assertEqual(resp.json()["models_discovered"], 1)

            requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

            routing = {
                "candidates": [candidate_model],
                "default_model": candidate_model,
                "router": {
                    "type": "llm",
                    "model": router_model,
                    "prompt": "You are a model router. Pick the best model "
                    "for the user's request.",
                },
            }
            pull_response = self._pull_router_collection(
                canonical_name,
                routing=routing,
                overrides={"components": [router_model, candidate_model]},
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            user_text = "Explain gradient descent."
            chat_response_http = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": user_text}],
                    "max_tokens": 16,
                    "route_trace": True,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(
                chat_response_http.status_code, 200, chat_response_http.text
            )
            body = chat_response_http.json()
            self.assertNotIn("error", body, body)

            # Lemonade's route envelope is the backend-independent source of
            # truth for the selected candidate. The OpenAI `model` field remains
            # backend-owned and may contain a checkpoint/path or be omitted.
            route = body.get("x_lemonade_route")
            self.assertIsInstance(route, dict)
            self.assertEqual(route.get("route_to"), candidate_model)

            # The trace carries the structured choice: the winning
            # classifier:__router entry names the candidate as its label and
            # records the mock's exact rationale.
            trace = route.get("trace")
            self.assertIsInstance(trace, list)
            router_entry = next(
                (
                    e
                    for e in trace
                    if e.get("condition") == "classifier:__router"
                    and e.get("result") is True
                ),
                None,
            )
            self.assertIsNotNone(
                router_entry, f"no winning __router trace entry: {trace}"
            )
            self.assertEqual(router_entry.get("label"), candidate_model)
            self.assertEqual(router_entry.get("rationale"), fixed_rationale)

            # Live adapter constraints, asserted on the request the mock
            # provider actually received from Router::chat_completion.
            router_request = captured.get("request")
            self.assertIsNotNone(
                router_request, "mock provider never received the router call"
            )
            self.assertFalse(router_request["stream"])
            self.assertEqual(router_request["temperature"], 0.0)
            self.assertLessEqual(router_request["max_tokens"], 256)
            self.assertTrue(
                router_request["messages"][-1]["content"].startswith("/no_think\n")
            )
            # The user message after the /no_think prefix is the structured
            # routing-context payload.
            payload = json.loads(
                router_request["messages"][-1]["content"][len("/no_think\n") :]
            )
            self.assertEqual(payload.get("text"), user_text)
            self.assertIn("has_tools", payload)
            self.assertIn("has_images", payload)
            print(
                "[OK] L0a live (deterministic): structured choice routed "
                "through Router::chat_completion -> CloudServer with label + "
                "rationale in the trace and constrained adapter request"
            )
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": candidate_model},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/uninstall",
                    json={"backend": "cloud", "provider": provider},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            stop_provider()

    def test_021zk_router_llm_residency_live(self):
        """Regression coverage for #2725 and direct-use demotion.

        The router and candidate must coexist at max_loaded_models=1. Promotion
        and demotion reuse live processes, pool-local pinning remains valid, and
        a later third standard model must not leave two user-facing LLMs resident.
        """
        router_model = MULTI_MODEL_TERTIARY
        candidate_model = ENDPOINT_TEST_MODEL
        third_model = MULTI_MODEL_QUATERNARY
        for model in (router_model, candidate_model, third_model):
            pull_model_with_retry(model)

        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterL0a-{suffix}"
        public_name = canonical_name[5:]

        try:
            unload_all = requests.post(
                f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(unload_all.status_code, 200, unload_all.text)

            warm_router = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": router_model,
                    "messages": [{"role": "user", "content": "Reply briefly."}],
                    "max_tokens": 1,
                    "enable_thinking": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(warm_router.status_code, 200, warm_router.text)
            warm_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            warm_loaded = {
                item.get("model_name"): item
                for item in warm_health.get("all_models_loaded", [])
            }
            self.assertEqual(warm_loaded[router_model].get("slot_pool"), "standard/llm")
            warm_router_pid = int(warm_loaded[router_model]["pid"])

            routing = {
                "candidates": [candidate_model],
                "default_model": candidate_model,
                "router": {
                    "type": "llm",
                    "model": router_model,
                    "prompt": (
                        "You are a model router. Always choose "
                        f"{candidate_model} for every request."
                    ),
                },
            }
            pull_response = self._pull_router_collection(
                canonical_name,
                routing=routing,
                overrides={"components": [router_model, candidate_model]},
            )
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            def routed_request(message):
                response = requests.post(
                    f"{self.base_url}/chat/completions",
                    json={
                        "model": public_name,
                        "messages": [{"role": "user", "content": message}],
                        "max_tokens": 1,
                        "route_trace": True,
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(response.status_code, 200, response.text)
                body = response.json()
                self.assertNotIn("error", body, body)
                self.assertEqual(
                    body.get("x_lemonade_route", {}).get("route_to"),
                    candidate_model,
                )
                return body

            routed_request("Explain gradient descent.")
            health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(health.get("max_models", {}).get("llm"), 1)
            loaded = {
                item.get("model_name"): item
                for item in health.get("all_models_loaded", [])
            }
            self.assertEqual(
                loaded[router_model].get("slot_pool"), "routing_helper/llm"
            )
            self.assertEqual(loaded[candidate_model].get("slot_pool"), "standard/llm")
            first_pids = {
                router_model: int(loaded[router_model]["pid"]),
                candidate_model: int(loaded[candidate_model]["pid"]),
            }
            self.assertEqual(
                first_pids[router_model],
                warm_router_pid,
                "promotion must reuse the existing router process",
            )

            routed_request("Explain gradient descent again.")
            health_after = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            loaded_after = {
                item.get("model_name"): item
                for item in health_after.get("all_models_loaded", [])
            }
            self.assertEqual(
                int(loaded_after[router_model]["pid"]), first_pids[router_model]
            )
            self.assertEqual(
                int(loaded_after[candidate_model]["pid"]),
                first_pids[candidate_model],
            )

            pin_candidate = requests.post(
                f"{self.base_url.replace('/api/v1', '')}/internal/pin",
                json={"model_name": candidate_model, "pinned": True},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(pin_candidate.status_code, 200, pin_candidate.text)
            unload_router = requests.post(
                f"{self.base_url}/unload",
                json={"model_name": router_model},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(unload_router.status_code, 200, unload_router.text)

            routed_request("Explain gradient descent briefly.")
            pinned_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            pinned_loaded = {
                item.get("model_name"): item
                for item in pinned_health.get("all_models_loaded", [])
            }
            self.assertTrue(pinned_loaded[candidate_model].get("pinned"))
            self.assertEqual(pinned_health.get("pinned_models", {}).get("llm"), 1)
            self.assertEqual(
                int(pinned_loaded[candidate_model]["pid"]),
                first_pids[candidate_model],
            )
            helper_pid_before_demotion = int(pinned_loaded[router_model]["pid"])

            pin_helper = requests.post(
                f"{self.base_url.replace('/api/v1', '')}/internal/pin",
                json={"model_name": router_model, "pinned": True},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(pin_helper.status_code, 200, pin_helper.text)
            helper_pin_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(
                helper_pin_health.get("pinned_helper_models", {}).get("llm"), 1
            )
            unpin_helper = requests.post(
                f"{self.base_url.replace('/api/v1', '')}/internal/pin",
                json={"model_name": router_model, "pinned": False},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(unpin_helper.status_code, 200, unpin_helper.text)
            unpin_candidate = requests.post(
                f"{self.base_url.replace('/api/v1', '')}/internal/pin",
                json={"model_name": candidate_model, "pinned": False},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(unpin_candidate.status_code, 200, unpin_candidate.text)

            direct_router = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": router_model,
                    "messages": [
                        {"role": "user", "content": "Reply directly and briefly."}
                    ],
                    "max_tokens": 1,
                    "enable_thinking": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(direct_router.status_code, 200, direct_router.text)
            demoted_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            demoted_loaded = {
                item.get("model_name"): item
                for item in demoted_health.get("all_models_loaded", [])
            }
            self.assertNotIn(candidate_model, demoted_loaded)
            self.assertEqual(
                demoted_loaded[router_model].get("slot_pool"), "standard/llm"
            )
            self.assertEqual(
                int(demoted_loaded[router_model]["pid"]),
                helper_pid_before_demotion,
                "demotion must reuse the live process",
            )

            third_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": third_model,
                    "messages": [{"role": "user", "content": "Say hello."}],
                    "max_tokens": 1,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(third_response.status_code, 200, third_response.text)
            final_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            final_loaded = {
                item.get("model_name"): item
                for item in final_health.get("all_models_loaded", [])
            }
            self.assertIn(third_model, final_loaded, final_loaded)
            self.assertNotIn(router_model, final_loaded, final_loaded)
            self.assertNotIn(candidate_model, final_loaded, final_loaded)
            standard_llms = [
                item
                for item in final_loaded.values()
                if item.get("slot_pool") == "standard/llm"
            ]
            self.assertEqual(
                len(standard_llms),
                1,
                "three-model sequence must preserve max_loaded_models=1",
            )

            print(
                "[OK] residency promotion/demotion, pool-local pinning, and "
                "three-model standard capacity"
            )
        finally:
            for model in (router_model, candidate_model, third_model):
                try:
                    requests.post(
                        f"{self.base_url}/unload",
                        json={"model_name": model},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021zl_router_multiple_same_type_helpers_stay_warm(self):
        """Two distinct local LLM helpers must not share one helper slot."""
        helper_a = ENDPOINT_TEST_MODEL
        helper_b = MULTI_MODEL_TERTIARY
        for model in (helper_a, helper_b):
            pull_model_with_retry(model)

        provider = "helperpoolcloud"
        upstream_id = "mock/helper-candidate"
        candidate_model = f"{provider}.{upstream_id}"

        def chat_response(req):
            return {
                "id": "cmpl-helper-pool",
                "object": "chat.completion",
                "created": 1,
                "model": req.get("model", upstream_id),
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": "ok"},
                        "finish_reason": "stop",
                    }
                ],
                "usage": {
                    "prompt_tokens": 1,
                    "completion_tokens": 1,
                    "total_tokens": 2,
                },
            }

        base_url, stop_provider = self._start_mock_cloud_provider(
            [upstream_id], chat_handler=chat_response
        )
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterHelpers-{suffix}"
        public_name = canonical_name[5:]
        try:
            install = requests.post(
                f"{self.base_url}/install",
                json={
                    "backend": "cloud",
                    "provider": provider,
                    "base_url": base_url,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(install.status_code, 200, install.text)
            auth = requests.post(
                f"{self.base_url}/cloud/auth",
                json={
                    "provider": provider,
                    "api_key": "dummy-key",
                    "allow_insecure_http": True,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(auth.status_code, 200, auth.text)
            requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)

            routing = {
                "candidates": [candidate_model],
                "default_model": candidate_model,
                "classifiers": [
                    {
                        "id": "helper-a",
                        "type": "llm",
                        "model": helper_a,
                        "prompt": "Choose the configured candidate.",
                        "labels": [candidate_model],
                        "on_error": "match_false",
                    },
                    {
                        "id": "helper-b",
                        "type": "llm",
                        "model": helper_b,
                        "prompt": "Choose the configured candidate.",
                        "labels": [candidate_model],
                        "on_error": "match_false",
                    },
                ],
                "rules": [
                    {
                        "id": "probe-helper-a",
                        "match": {
                            "classifier": "helper-a",
                            "label": candidate_model,
                            "min_score": 0.5,
                            "max_score": 0.5,
                        },
                        "route_to": candidate_model,
                    },
                    {
                        "id": "probe-helper-b",
                        "match": {
                            "classifier": "helper-b",
                            "label": candidate_model,
                            "min_score": 0.5,
                            "max_score": 0.5,
                        },
                        "route_to": candidate_model,
                    },
                ],
            }
            pull = self._pull_router_collection(
                canonical_name,
                routing=routing,
                overrides={"components": [helper_a, helper_b, candidate_model]},
            )
            self.assertEqual(pull.status_code, 200, pull.text)

            def request_once(text):
                response = requests.post(
                    f"{self.base_url}/chat/completions",
                    json={
                        "model": public_name,
                        "messages": [{"role": "user", "content": text}],
                        "max_tokens": 4,
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(response.status_code, 200, response.text)

            request_once("First helper-pool request")
            first_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            first_loaded = {
                item.get("model_name"): item
                for item in first_health.get("all_models_loaded", [])
            }
            for helper in (helper_a, helper_b):
                self.assertIn(helper, first_loaded, first_loaded)
                self.assertEqual(
                    first_loaded[helper].get("slot_pool"), "routing_helper/llm"
                )
            first_pids = {
                helper_a: int(first_loaded[helper_a]["pid"]),
                helper_b: int(first_loaded[helper_b]["pid"]),
            }

            request_once("Second helper-pool request")
            second_health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            second_loaded = {
                item.get("model_name"): item
                for item in second_health.get("all_models_loaded", [])
            }
            for helper in (helper_a, helper_b):
                self.assertEqual(
                    int(second_loaded[helper]["pid"]),
                    first_pids[helper],
                    f"{helper} must stay warm across policy evaluations",
                )
            print("[OK] two same-type routing helpers retained stable PIDs")
        finally:
            for model in (helper_a, helper_b):
                try:
                    requests.post(
                        f"{self.base_url}/unload",
                        json={"model_name": model},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/uninstall",
                    json={"backend": "cloud", "provider": provider},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            stop_provider()

    def test_021zm_router_same_model_candidate_demotes_in_request(self):
        """router.model == candidate must end as one Standard process."""
        model = ENDPOINT_TEST_MODEL
        pull_model_with_retry(model)
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterSameModel-{suffix}"
        public_name = canonical_name[5:]
        try:
            requests.post(f"{self.base_url}/unload", json={}, timeout=TIMEOUT_DEFAULT)
            routing = {
                "candidates": [model],
                "default_model": model,
                "router": {
                    "type": "llm",
                    "model": model,
                    "prompt": f"Always choose {model}.",
                },
            }
            pull = self._pull_router_collection(
                canonical_name,
                routing=routing,
                overrides={"components": [model]},
            )
            self.assertEqual(pull.status_code, 200, pull.text)
            response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [{"role": "user", "content": "Say hello."}],
                    "max_tokens": 4,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            loaded = [
                item
                for item in health.get("all_models_loaded", [])
                if item.get("model_name") == model
            ]
            self.assertEqual(len(loaded), 1, loaded)
            self.assertEqual(loaded[0].get("slot_pool"), "standard/llm")
            print("[OK] router.model == candidate demoted in the same request")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/unload",
                    json={"model_name": model},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def _pull_router_collection(self, canonical_name, routing=None, overrides=None):
        """Register a collection.router whose single candidate is
        ENDPOINT_TEST_MODEL. `overrides` is merged into the top-level pull
        payload (e.g. to drop "version" for the negative tests)."""
        if routing is None:
            routing = {
                "candidates": [ENDPOINT_TEST_MODEL],
                "default_model": ENDPOINT_TEST_MODEL,
                "rules": [
                    {
                        "id": "code-to-test-model",
                        "match": {"keywords_any": ["code", "def "]},
                        "route_to": ENDPOINT_TEST_MODEL,
                    }
                ],
            }
        payload = {
            "model_name": canonical_name,
            "version": "1",
            "recipe": "collection.router",
            "components": [ENDPOINT_TEST_MODEL],
            "routing": routing,
        }
        if overrides is not None:
            payload.update(overrides)
            # Allow negative tests to remove a required key entirely.
            for key, value in list(payload.items()):
                if value is None:
                    del payload[key]
        return requests.post(
            f"{self.base_url}/pull", json=payload, timeout=TIMEOUT_MODEL_OPERATION
        )

    def _cleanup_router_collection(self, canonical_name):
        for endpoint, body in (
            ("/unload", {"model_name": ENDPOINT_TEST_MODEL}),
            ("/delete", {"model_name": canonical_name}),
        ):
            try:
                requests.post(
                    f"{self.base_url}{endpoint}", json=body, timeout=TIMEOUT_DEFAULT
                )
            except Exception:
                pass

    def _collect_sse_data_events(self, resp):
        data_events = []
        for raw_line in resp.iter_lines():
            if not raw_line:
                continue
            line = raw_line.decode("utf-8", errors="replace")
            if line.startswith("data:"):
                data_events.append(line[len("data:") :].strip())
        return data_events

    def _assert_stream_route_decision(self, resp, endpoint_name):
        if resp.status_code != 200:
            self.fail(
                f"streaming {endpoint_name} returned {resp.status_code}: {resp.text}"
            )
        self.assertEqual(resp.headers.get("x-lemonade-route"), "code-to-test-model")
        data_events = self._collect_sse_data_events(resp)
        self.assertTrue(
            data_events,
            f"streaming {endpoint_name} must emit at least one SSE data event",
        )
        blob = "\n".join(data_events)
        self.assertNotIn(
            '"error"',
            blob,
            f"streaming {endpoint_name} must not error: {blob[:500]}",
        )
        route_chunks = []
        for event in data_events:
            if event == "[DONE]":
                continue
            try:
                payload = json.loads(event)
            except Exception:
                continue
            route = payload.get("x_lemonade_route")
            if route:
                route_chunks.append(route)
        self.assertTrue(
            route_chunks,
            f"streaming {endpoint_name} must attach x_lemonade_route to a chunk",
        )
        route = route_chunks[0]
        self.assertEqual(route.get("route_to"), ENDPOINT_TEST_MODEL)
        self.assertEqual(route.get("matched_rule"), "code-to-test-model")
        self.assertIsInstance(route.get("trace"), list)
        return data_events

    def test_021zj_router_collection_chat_streaming_route_decision(self):
        """/chat/completions streaming attaches additive route metadata."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterChatStream-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            with requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_name,
                    "messages": [
                        {"role": "user", "content": "Please write code for me"}
                    ],
                    "max_tokens": 8,
                    "stream": True,
                    "route_trace": True,
                },
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            ) as resp:
                self._assert_stream_route_decision(resp, "/chat/completions")
            print(
                f"[OK] collection.router /chat/completions (streaming) attached route decision"
            )
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zk_router_collection_completions_streaming_route_decision(self):
        """/completions streaming attaches additive route metadata."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterComplStream-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            with requests.post(
                f"{self.base_url}/completions",
                json={
                    "model": public_name,
                    "prompt": "Please write code for me",
                    "max_tokens": 8,
                    "stream": True,
                    "route_trace": True,
                },
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            ) as resp:
                self._assert_stream_route_decision(resp, "/completions")
            print(
                f"[OK] collection.router /completions (streaming) attached route decision"
            )
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021za_router_collection_completions_dispatch(self):
        """/completions dispatches a collection.router request to the
        engine-selected candidate (#2385), same as /chat/completions."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterCompl-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            resp = requests.post(
                f"{self.base_url}/completions",
                json={
                    "model": public_name,
                    "prompt": "Please write code for me",
                    "max_tokens": 8,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            body = resp.json()
            self.assertIn("choices", body)
            self.assertTrue(
                body["choices"], "engine-routed completion must have choices"
            )
            self.assertIsInstance(body["choices"][0].get("text"), str)
            self.assertNotEqual(
                body.get("model"),
                public_name,
                "response model must be the routed candidate, not the router alias",
            )
            print(f"[OK] collection.router /completions dispatched {public_name}")
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zb_router_collection_responses_dispatch(self):
        """/responses (non-streaming) dispatches a collection.router request to
        the engine-selected candidate (#2385)."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterResp-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            resp = requests.post(
                f"{self.base_url}/responses",
                json={
                    "model": public_name,
                    "input": "Please write code for me",
                    "max_output_tokens": 16,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            body = resp.json()
            self.assertNotIn("error", body, resp.text)
            # The response reflects the routed candidate, not the router alias.
            if "model" in body:
                self.assertNotEqual(body.get("model"), public_name)
            print(f"[OK] collection.router /responses dispatched {public_name}")
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zc_router_collection_responses_streaming_dispatch(self):
        """/responses with stream=true dispatches a collection.router request to
        the engine-selected candidate and streams SSE events (#2385). Exercises
        the request re-serialization that carries the rewritten model to the
        backend on the streaming path."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterRespStream-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)
            self.assertEqual(pull_response.json()["status"], "success")

            with requests.post(
                f"{self.base_url}/responses",
                json={
                    "model": public_name,
                    "input": "Please write code for me",
                    "max_output_tokens": 16,
                    "stream": True,
                    "route_trace": True,
                },
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            ) as resp:
                self._assert_stream_route_decision(resp, "/responses")
            print(
                f"[OK] collection.router /responses (streaming) dispatched {public_name}"
            )
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zd_router_collection_survives_cache_rebuild(self):
        """The parsed routing policy survives a models-cache rebuild (#2385):
        the source-declared version and routing block are persisted and
        re-parsed, so dispatch still works after the cache is invalidated by an
        unrelated /pull."""
        suffix = uuid.uuid4().hex[:8]
        canonical_a = f"user.RouterRebuildA-{suffix}"
        canonical_b = f"user.RouterRebuildB-{suffix}"
        public_a = canonical_a[5:]
        try:
            resp_a = self._pull_router_collection(canonical_a)
            self.assertEqual(resp_a.status_code, 200, resp_a.text)
            # A second /pull invalidates the models cache; the next request that
            # touches the cache rebuilds it and must re-parse collection A's
            # policy from its persisted version + routing block.
            resp_b = self._pull_router_collection(canonical_b)
            self.assertEqual(resp_b.status_code, 200, resp_b.text)

            chat_response = requests.post(
                f"{self.base_url}/chat/completions",
                json={
                    "model": public_a,
                    "messages": [{"role": "user", "content": "Please write code"}],
                    "max_tokens": 8,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(chat_response.status_code, 200, chat_response.text)
            body = chat_response.json()
            self.assertTrue(body.get("choices"))
            self.assertNotEqual(
                body.get("model"),
                public_a,
                "policy must still dispatch after a cache rebuild",
            )
            print(f"[OK] collection.router policy survived cache rebuild: {public_a}")
        finally:
            self._cleanup_router_collection(canonical_a)
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical_b},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021ze_router_collection_invalid_policy_rejected(self):
        """A collection.router /pull with a broken routing policy is rejected at
        registration (#2385): the parser gate runs before the model is stored,
        so bad policies never reach dispatch. Covers a missing schema version
        and a default_model that is not a declared candidate."""
        suffix = uuid.uuid4().hex[:8]

        # Missing required schema version.
        no_version = f"user.RouterNoVer-{suffix}"
        try:
            resp = self._pull_router_collection(no_version, overrides={"version": None})
            self.assertNotEqual(
                resp.status_code,
                200,
                f"router pull without version must be rejected: {resp.text}",
            )
        finally:
            self._cleanup_router_collection(no_version)

        # default_model is not one of the candidates.
        bad_default = f"user.RouterBadDefault-{suffix}"
        try:
            resp = self._pull_router_collection(
                bad_default,
                routing={
                    "candidates": [ENDPOINT_TEST_MODEL],
                    "default_model": "Not-A-Candidate-Model",
                    "rules": [],
                },
            )
            self.assertNotEqual(
                resp.status_code,
                200,
                f"router pull with non-candidate default_model must be rejected: {resp.text}",
            )
        finally:
            self._cleanup_router_collection(bad_default)
        print("[OK] collection.router invalid policies rejected at registration")

    def test_021zf_router_collection_load_is_virtual_noop(self):
        """/load on a collection.router acknowledges success without bringing up
        a backend (#2385): router collections are virtual, so /load must not
        fall through to the normal backend-load path."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterLoad-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            load_response = requests.post(
                f"{self.base_url}/load",
                json={"model_name": public_name},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(load_response.status_code, 200, load_response.text)
            load_body = load_response.json()
            self.assertEqual(load_body.get("status"), "success")
            self.assertEqual(load_body.get("recipe"), "collection.router")

            # The virtual collection must not appear as a loaded backend.
            health = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            ).json()
            loaded = health.get("all_models_loaded", []) or []
            self.assertNotIn(public_name, loaded)
            self.assertNotIn(canonical_name, loaded)
            print(f"[OK] collection.router /load was a virtual no-op: {public_name}")
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021zg_router_collection_export_roundtrip(self):
        """A router collection exported from /models surfaces its schema
        "version" (not just "routing") and can be re-imported through /pull
        (#2385). Guards the import/export round-trip so the required version
        isn't dropped on export and rejected on re-import."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterExport-{suffix}"
        reimport_name = f"user.RouterReimport-{suffix}"
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            models = requests.get(
                f"{self.base_url}/models?show_all=true", timeout=TIMEOUT_DEFAULT
            ).json()
            exported = next(
                (m for m in models.get("data", []) if m.get("id") == canonical_name),
                None,
            )
            self.assertIsNotNone(
                exported, f"{canonical_name} missing from /models export"
            )
            self.assertEqual(exported.get("recipe"), "collection.router")
            self.assertIn("routing", exported)
            self.assertEqual(
                exported.get("version"),
                "1",
                "exported router collection must surface its schema version",
            )

            # The exported object must be re-importable verbatim (modulo name).
            reimport_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": reimport_name,
                    "version": exported["version"],
                    "recipe": exported["recipe"],
                    "components": exported["components"],
                    "routing": exported["routing"],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(reimport_response.status_code, 200, reimport_response.text)
            self.assertEqual(reimport_response.json().get("status"), "success")
            print(f"[OK] collection.router export round-trip preserved version")
        finally:
            self._cleanup_router_collection(canonical_name)
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": reimport_name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_021zh_router_collection_responses_typed_input_dispatch(self):
        """/responses dispatch works when the input uses typed content parts
        (message with input_text parts) rather than a plain string (#2385),
        exercising the RouteContext extraction for structured Responses input."""
        suffix = uuid.uuid4().hex[:8]
        canonical_name = f"user.RouterTyped-{suffix}"
        public_name = canonical_name[5:]
        try:
            pull_response = self._pull_router_collection(canonical_name)
            self.assertEqual(pull_response.status_code, 200, pull_response.text)

            resp = requests.post(
                f"{self.base_url}/responses",
                json={
                    "model": public_name,
                    "input": [
                        {
                            "role": "user",
                            "content": [
                                {"type": "input_text", "text": "Please write code"}
                            ],
                        }
                    ],
                    "max_output_tokens": 16,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            body = resp.json()
            self.assertNotIn("error", body, resp.text)
            if "model" in body:
                self.assertNotEqual(body.get("model"), public_name)
            print(
                f"[OK] collection.router /responses typed input dispatched {public_name}"
            )
        finally:
            self._cleanup_router_collection(canonical_name)

    def test_021q_collection_repull_overwrites_components(self):
        """Re-pulling an existing collection with a new components array must
        overwrite the stored entry, not silently reuse the old components."""
        suffix = uuid.uuid4().hex[:8]
        extra_component = f"user.RepullExtra-{suffix}"
        # Unique user.<name> entries surface under the bare public alias on the wire.
        extra_component_alias = extra_component[5:]
        collection_name = f"user.RepullColl-{suffix}"
        try:
            extra_pull = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": extra_component,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(extra_pull.status_code, 200, extra_pull.text)

            first = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": collection_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(first.status_code, 200, first.text)

            second = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": collection_name,
                    "recipe": "collection.omni",
                    "components": [ENDPOINT_TEST_MODEL, extra_component],
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(second.status_code, 200, second.text)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            entry = next(
                (
                    m
                    for m in models_response.json()["data"]
                    if m["id"] == collection_name
                ),
                None,
            )
            self.assertIsNotNone(entry)
            self.assertEqual(
                sorted(entry.get("components", [])),
                sorted([ENDPOINT_TEST_MODEL, extra_component_alias]),
                "Re-pull must persist the new components list",
            )
            print("[OK] Collection re-pull overwrote components")
        finally:
            for name in (collection_name, extra_component):
                try:
                    requests.post(
                        f"{self.base_url}/delete",
                        json={"model_name": name},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass

    def test_021f_naming_spec_unique_registered(self):
        """Naming spec: a unique user.<name> with no built-in collision emits as bare."""
        bare = f"NameSpec-Unique-{uuid.uuid4().hex[:8]}"
        canonical = f"user.{bare}"

        try:
            pull_response = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": canonical,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(pull_response.status_code, 200)

            models_response = requests.get(
                f"{self.base_url}/models?show_all=true",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(models_response.status_code, 200)
            listed = {m["id"]: m for m in models_response.json()["data"]}
            self.assertIn(bare, listed)
            self.assertNotIn(canonical, listed)
            self.assertNotIn(f"builtin.{bare}", listed)
            self.assertIs(listed[bare]["user_registered"], True)

            downloaded = requests.get(
                f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(downloaded.status_code, 200)
            downloaded_models = {m["id"]: m for m in downloaded.json()["data"]}
            self.assertIs(downloaded_models[bare]["user_registered"], True)

            # Bare and user.* both resolve; builtin.* must 404.
            for ok_id in [bare, canonical]:
                r = requests.get(
                    f"{self.base_url}/models/{ok_id}",
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(r.status_code, 200)
                self.assertEqual(r.json()["id"], bare)
                self.assertIs(r.json()["user_registered"], True)

            builtin_response = requests.get(
                f"{self.base_url}/models/builtin.{bare}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(builtin_response.status_code, 404)

            print(f"[OK] unique user.{bare} emits as bare id with no collision")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": canonical},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def _set_extra_models_dir(self, value):
        """Swap extra_models_dir via /internal/set; returns the prior value."""
        prior = (
            requests.get(
                f"http://localhost:{PORT}/internal/config", timeout=TIMEOUT_DEFAULT
            )
            .json()
            .get("extra_models_dir", "")
        )
        response = requests.post(
            f"http://localhost:{PORT}/internal/set",
            json={"extra_models_dir": value},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code, 200, f"/internal/set failed: {response.text}"
        )
        return prior

    def _set_config_key(self, key, value):
        """Set one config.json key through /internal/set; returns the prior value."""
        prior = (
            requests.get(
                f"http://localhost:{PORT}/internal/config",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            .json()
            .get(key)
        )
        response = requests.post(
            f"http://localhost:{PORT}/internal/set",
            json={key: value},
            headers=_auth_headers(),
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code, 200, f"/internal/set failed: {response.text}"
        )
        return prior

    @contextlib.contextmanager
    def _model_catalogs(self, catalogs):
        """Run with config.json's model_catalogs set, then put back what it was."""
        prior = self._set_config_key("model_catalogs", catalogs)
        try:
            yield
        finally:
            self._set_config_key("model_catalogs", prior if prior is not None else [])

    def _catalog_sources(self):
        """Every catalog GET /internal/model-sources says built the store."""
        response = requests.get(
            f"http://localhost:{PORT}/internal/model-sources",
            headers=_auth_headers(),
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        return {source["id"]: source for source in response.json()["catalogs"]}

    def test_021n_configured_model_catalog(self):
        """A registry named in config.json adds a model, and removing it takes it back."""
        catalog_id = "endpoints-tmp-catalog"
        model_name = "endpoints-tmp-configured-model"
        directory = tempfile.mkdtemp(prefix=f"lemon_catalog_{self._testMethodName}_")
        document = os.path.join(directory, "catalog.json")
        with open(document, "w", encoding="utf-8") as handle:
            json.dump(
                {
                    model_name: {
                        "recipe": "llamacpp",
                        "labels": ["chat"],
                        "checkpoints": {"main": "lemonade-tests/configured:main.gguf"},
                    }
                },
                handle,
            )
        try:
            with self._model_catalogs([{"id": catalog_id, "path": document}]):
                self.assertIn(catalog_id, self._catalog_sources())
                self.assertIn(model_name, self._listed_models())

            # What is left of the set is what the catalogs say built it.
            self.assertNotIn(catalog_id, self._catalog_sources())
            self.assertNotIn(model_name, self._listed_models())
            print(f"[OK] configured catalog {catalog_id} adds and removes a model")
        finally:
            shutil.rmtree(directory, ignore_errors=True)

    def test_021n2_configured_model_catalog_rejects_unsafe_url(self):
        """A plaintext catalog URL is refused rather than saved for later."""
        with self._model_catalogs([]):
            response = requests.post(
                f"http://localhost:{PORT}/internal/set",
                json={
                    "model_catalogs": [
                        {"id": "unsafe", "url": "http://example.invalid/models.json"}
                    ]
                },
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 400, response.text)
            self.assertIn("allow_insecure_http", response.text)
            self.assertNotIn("unsafe", self._catalog_sources())
            print("[OK] a plaintext catalog url costs the setting")

    def _write_stub_gguf_file(self, path):
        """Write a tiny valid-enough GGUF file at an exact path."""
        import struct

        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(b"GGUF")
            f.write(struct.pack("<I", 3))  # version
            f.write(struct.pack("<Q", 0))  # tensor_count
            f.write(struct.pack("<Q", 0))  # kv_count

    @contextlib.contextmanager
    def _extra_models_dir(self, ggufs=(), gguf_sizes=None, refs=None, other_files=()):
        """Serve a fresh extra_models_dir holding stub GGUFs, optional other
        files, and refs/main entries. Then restore the previous setting."""
        extra_dir = tempfile.mkdtemp(prefix=f"lemon_{self._testMethodName}_")
        for relative in ggufs:
            self._write_stub_gguf_file(os.path.join(extra_dir, *relative.split("/")))
        for relative in other_files:
            path = os.path.join(extra_dir, *relative.split("/"))
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "wb") as f:
                f.write(b"\x00" * 128)
        for relative, size in (gguf_sizes or {}).items():
            with open(os.path.join(extra_dir, *relative.split("/")), "r+b") as f:
                f.truncate(size)
        for repo, commit in (refs or {}).items():
            refs_dir = os.path.join(extra_dir, repo, "refs")
            os.makedirs(refs_dir, exist_ok=True)
            with open(os.path.join(refs_dir, "main"), "w") as f:
                f.write(commit)

        prior_dir = self._set_extra_models_dir(extra_dir)
        try:
            yield extra_dir
        finally:
            self._set_extra_models_dir(prior_dir)
            shutil.rmtree(extra_dir, ignore_errors=True)

    def _listed_models(self):
        """Every model /models?show_all=true lists, keyed by id."""
        response = requests.get(
            f"{self.base_url}/models?show_all=true", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200)
        return {model["id"]: model for model in response.json()["data"]}

    def _get_model(self, name):
        response = requests.get(
            f"{self.base_url}/models/{name}", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(response.status_code, 200, f"GET /models/{name}")
        return response.json()

    def assertExtraModelsListed(self, extra_dir, expected):
        """Assert that the models listed from `extra_dir` are exactly `expected`,
        which maps each id to the '/'-separated path it was made from. A folder
        model is made from its folder, written with a trailing '/'."""
        listed = {}
        for model_id, model in self._listed_models().items():
            checkpoint = model.get("checkpoint", "")
            if not checkpoint.startswith(extra_dir + os.sep):
                continue
            self.assertEqual(model.get("source"), "extra_models_dir", model_id)
            path = os.path.relpath(checkpoint, extra_dir).replace(os.sep, "/")
            listed[model_id] = path + "/" if os.path.isdir(checkpoint) else path
        self.assertEqual(listed, expected)

    def test_021g_naming_spec_three_way_collision(self):
        """Naming spec: built-in + user.* + extra.* all sharing a bare name.

        The user.* wins precedence; the other two appear under their canonical IDs.
        """
        bare = ENDPOINT_TEST_MODEL  # known built-in
        user_canonical = f"user.{bare}"
        with self._extra_models_dir(ggufs=[f"{bare}/model.gguf"]) as extra_dir:
            try:
                pull_response = requests.post(
                    f"{self.base_url}/pull",
                    json={
                        "model_name": user_canonical,
                        "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                        "recipe": "llamacpp",
                        "stream": False,
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(pull_response.status_code, 200)

                self.assertExtraModelsListed(extra_dir, {f"extra.{bare}": f"{bare}/"})

                ids = set(self._listed_models())
                self.assertIn(bare, ids, "Winner emits bare id")
                self.assertIn(f"builtin.{bare}", ids, "Built-in under canonical id")
                self.assertNotIn(
                    user_canonical,
                    ids,
                    "Winning user.* not also emitted under canonical id",
                )

                bare_checkpoint = self._get_model(bare)["checkpoint"]
                user_checkpoint = self._get_model(user_canonical)["checkpoint"]
                extra_checkpoint = self._get_model(f"extra.{bare}")["checkpoint"]
                builtin_checkpoint = self._get_model(f"builtin.{bare}")["checkpoint"]

                self.assertEqual(bare_checkpoint, user_checkpoint)
                self.assertNotEqual(extra_checkpoint, bare_checkpoint)
                self.assertNotEqual(builtin_checkpoint, bare_checkpoint)
                self.assertNotEqual(extra_checkpoint, builtin_checkpoint)

                print(
                    f"[OK] three-way collision: bare/{bare}, extra.{bare}, builtin.{bare}"
                )
            finally:
                try:
                    requests.post(
                        f"{self.base_url}/delete",
                        json={"model_name": user_canonical},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass

    def test_021h_naming_spec_extra_shadows_builtin(self):
        """Naming spec: extra.* + built-in (no user.*); extra wins precedence."""
        bare = ENDPOINT_TEST_MODEL
        with self._extra_models_dir(ggufs=[f"{bare}/model.gguf"]) as extra_dir:
            # The winning extra takes the bare id, not also extra.<bare>.
            self.assertExtraModelsListed(extra_dir, {bare: f"{bare}/"})
            self.assertIn(
                f"builtin.{bare}",
                self._listed_models(),
                "shadowed builtin under canonical id",
            )

            bare_checkpoint = self._get_model(bare)["checkpoint"]
            self.assertEqual(
                bare_checkpoint, self._get_model(f"extra.{bare}")["checkpoint"]
            )
            self.assertNotEqual(
                bare_checkpoint, self._get_model(f"builtin.{bare}")["checkpoint"]
            )

            print(
                f"[OK] extra shadows built-in: bare/{bare} -> extra, builtin.{bare} -> built-in"
            )

    def test_021i_extra_root_gguf_emits_stem_name(self):
        """Root-level extra_models_dir GGUF files emit the filename stem."""
        bare = "Qwen3.5-4B-UD-Q4_K_XL"
        with self._extra_models_dir(ggufs=[f"{bare}.gguf"]) as extra_dir:
            self.assertExtraModelsListed(extra_dir, {bare: f"{bare}.gguf"})

            model = self._get_model(bare)
            self.assertEqual(model["id"], bare)
            self.assertEqual(
                model["checkpoint"], os.path.join(extra_dir, f"{bare}.gguf")
            )

            print(f"[OK] root GGUF emits stem: {bare}")

    def test_021t_extra_subdir_multiple_quantization_variants_emit_separate_models(
        self,
    ):
        """A split extra folder lists variants and still accepts the folder name."""
        folder = "Qwen3.6-35B-A3B-GGUF"
        with self._extra_models_dir(
            ggufs=[
                f"{folder}/Qwen3.6-35B-A3B-Q4_K_M.gguf",
                f"{folder}/Qwen3.6-35B-A3B-Q8_0.gguf",
                f"{folder}/mmproj-Qwen3.6-35B-A3B-BF16.gguf",
            ]
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Qwen3.6-35B-A3B-Q4_K_M": f"{folder}/Qwen3.6-35B-A3B-Q4_K_M.gguf",
                    "Qwen3.6-35B-A3B-Q8_0": f"{folder}/Qwen3.6-35B-A3B-Q8_0.gguf",
                },
            )

            # The folder name is not listed, but still resolves to the first
            # quant alphabetically.
            for requested in (folder, f"extra.{folder}"):
                model = self._get_model(requested)
                self.assertEqual(model["id"], "Qwen3.6-35B-A3B-Q4_K_M")
                self.assertEqual(
                    model["checkpoint"],
                    os.path.join(extra_dir, folder, "Qwen3.6-35B-A3B-Q4_K_M.gguf"),
                )

            listed = self._listed_models()
            for variant in ("Qwen3.6-35B-A3B-Q4_K_M", "Qwen3.6-35B-A3B-Q8_0"):
                self.assertEqual(
                    listed[variant]["checkpoints"]["mmproj"],
                    "mmproj-Qwen3.6-35B-A3B-BF16.gguf",
                )

            print("[OK] split extra folder lists variants and accepts folder name")

    def test_021x_extra_split_folder_alias_shadows_builtin_without_visible_duplicate(
        self,
    ):
        """A split extra folder name is chosen over a built-in with the same name."""
        bare = ENDPOINT_TEST_MODEL
        with self._extra_models_dir(
            ggufs=[
                f"{bare}/Local-Compat-Q4_K_M.gguf",
                f"{bare}/Local-Compat-Q8_0.gguf",
            ]
        ) as extra_dir:
            # The folder name is not listed as a duplicate of either variant.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Local-Compat-Q4_K_M": f"{bare}/Local-Compat-Q4_K_M.gguf",
                    "Local-Compat-Q8_0": f"{bare}/Local-Compat-Q8_0.gguf",
                },
            )

            ids = set(self._listed_models())
            self.assertIn(f"builtin.{bare}", ids)
            self.assertNotIn(
                bare,
                ids,
                "bare folder alias should not be emitted as a duplicate model",
            )

            alias = self._get_model(bare)
            self.assertEqual(alias["id"], "Local-Compat-Q4_K_M")
            self.assertEqual(
                alias["checkpoint"],
                os.path.join(extra_dir, bare, "Local-Compat-Q4_K_M.gguf"),
            )

            builtin = self._get_model(f"builtin.{bare}")
            self.assertEqual(builtin["id"], f"builtin.{bare}")
            self.assertFalse(builtin["checkpoint"].startswith(extra_dir))

            print(
                "[OK] split extra folder name is chosen over builtin without duplicate model"
            )

    def test_021u_extra_subdir_sharded_models_remain_grouped(self):
        """extra_models_dir folders with sharded GGUFs remain grouped as one model."""
        folder = "Llama-3-70B-Instruct-GGUF"
        with self._extra_models_dir(
            ggufs=[
                f"{folder}/Llama-3-70B-Instruct-00001-of-00002.gguf",
                f"{folder}/Llama-3-70B-Instruct-00002-of-00002.gguf",
            ]
        ) as extra_dir:
            # One model named after the folder; no shard is listed on its own.
            self.assertExtraModelsListed(extra_dir, {folder: f"{folder}/"})

            print("[OK] extra subdir sharded models remain grouped")

    def test_021ub_extra_subdir_sharded_size_sums_shards_but_files_stay_per_file(self):
        """Issue #2972: a sharded model reports the whole family's size, while
        /models/{id}/files keeps reporting each file's own size."""
        folder = "Sharded-Size-GGUF"
        shard1 = f"{folder}/Sharded-Size-00001-of-00002.gguf"
        shard2 = f"{folder}/Sharded-Size-00002-of-00002.gguf"
        # The resolved path is the first shard, which in unsloth-style layouts
        # is a small stub; the bulk of the weights live in the later shards.
        shard2_bytes = 200 * 1024 * 1024
        with self._extra_models_dir(
            ggufs=[shard1, shard2], gguf_sizes={shard2: shard2_bytes}
        ) as extra_dir:
            shard1_bytes = os.path.getsize(os.path.join(extra_dir, *shard1.split("/")))
            expected_gb = (shard1_bytes + shard2_bytes) / (1024**3)
            shard1_only_gb = shard1_bytes / (1024**3)

            self.assertExtraModelsListed(extra_dir, {folder: f"{folder}/"})

            size = self._listed_models()[folder]["size"]
            self.assertAlmostEqual(
                size,
                expected_gb,
                places=2,
                msg="model size must cover every shard, not just the resolved one",
            )
            self.assertGreater(size, shard1_only_gb)

            files_response = requests.get(
                f"{self.base_url}/models/{folder}/files",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(files_response.status_code, 200)
            files = files_response.json()["files"]
            main_files = [f for f in files if f["role"] == "main"]
            self.assertEqual(
                [file["name"] for file in main_files],
                [os.path.basename(shard1), os.path.basename(shard2)],
            )
            for file, expected_bytes in zip(main_files, [shard1_bytes, shard2_bytes]):
                self.assertTrue(file["exists"])
                self.assertEqual(
                    file["size_bytes"],
                    expected_bytes,
                    "/files must report the individual file size, not the shard total",
                )

            print("[OK] sharded size sums shards while /files stays per-file")

    def test_021v_extra_subdir_multiple_sharded_quantizations_split_by_variant(self):
        """A folder with multiple sharded variants lists one model per variant."""
        folder = "Mixtral-8x7B-Instruct-GGUF"
        with self._extra_models_dir(
            ggufs=[
                f"{folder}/Mixtral-8x7B-Instruct-{quant}-0000{n}-of-00002.gguf"
                for quant in ("Q4_K_M", "Q8_0")
                for n in (1, 2)
            ]
        ) as extra_dir:
            # Each variant is made from its first shard.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Mixtral-8x7B-Instruct-Q4_K_M": f"{folder}/Mixtral-8x7B-Instruct-Q4_K_M-00001-of-00002.gguf",
                    "Mixtral-8x7B-Instruct-Q8_0": f"{folder}/Mixtral-8x7B-Instruct-Q8_0-00001-of-00002.gguf",
                },
            )

            legacy = self._get_model(folder)
            self.assertEqual(legacy["id"], "Mixtral-8x7B-Instruct-Q4_K_M")
            self.assertEqual(
                legacy["checkpoint"],
                os.path.join(
                    extra_dir,
                    folder,
                    "Mixtral-8x7B-Instruct-Q4_K_M-00001-of-00002.gguf",
                ),
            )

            print("[OK] extra folder with multiple sharded variants lists variants")

    def test_021w_extra_subdir_multiple_mmproj_files_choose_first_alphabetically(self):
        """A folder with multiple mmproj files chooses the first name alphabetically."""
        folder = "Vision-Model-GGUF"
        with self._extra_models_dir(
            ggufs=[
                f"{folder}/Vision-Model-Q4_K_M.gguf",
                f"{folder}/mmproj-z-Vision-Model.gguf",
                f"{folder}/mmproj-a-Vision-Model.gguf",
            ]
        ) as extra_dir:
            self.assertExtraModelsListed(extra_dir, {folder: f"{folder}/"})
            self.assertEqual(
                self._listed_models()[folder]["checkpoints"]["mmproj"],
                "mmproj-a-Vision-Model.gguf",
            )

            print("[OK] extra folder with multiple mmproj files chooses first name")

    def test_021y_extra_identical_filenames_in_two_folders_stay_distinct(self):
        """Two folders holding the same variant filenames keep every model."""
        with self._extra_models_dir(
            ggufs=[
                "Llama-Local-GGUF/model-Q4_K_M.gguf",
                "Llama-Local-GGUF/model-Q8_0.gguf",
                "Mistral-Local-GGUF/model-Q4_K_M.gguf",
                "Mistral-Local-GGUF/model-Q8_0.gguf",
            ]
        ) as extra_dir:
            # The alphabetically later folder is qualified with its own folder name.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "model-Q4_K_M": "Llama-Local-GGUF/model-Q4_K_M.gguf",
                    "model-Q8_0": "Llama-Local-GGUF/model-Q8_0.gguf",
                    "Mistral-Local-GGUF-model-Q4_K_M": "Mistral-Local-GGUF/model-Q4_K_M.gguf",
                    "Mistral-Local-GGUF-model-Q8_0": "Mistral-Local-GGUF/model-Q8_0.gguf",
                },
            )

            print("[OK] identical filenames in two extra folders stay distinct")

    def test_021ya_extra_same_quant_non_shard_files_remain_separate(self):
        """An -imatrix file beside the plain one is a second model, not a shard."""
        with self._extra_models_dir(
            ggufs=[
                "Local-Imatrix-GGUF/Model-Q4_K_M.gguf",
                "Local-Imatrix-GGUF/Model-Q4_K_M-imatrix.gguf",
            ]
        ) as extra_dir:
            # Sharing a quant token is not enough to make them one sharded model.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Model-Q4_K_M": "Local-Imatrix-GGUF/Model-Q4_K_M.gguf",
                    "Model-Q4_K_M-imatrix": "Local-Imatrix-GGUF/Model-Q4_K_M-imatrix.gguf",
                },
            )

            print("[OK] same-quant non-shard files remain separate models")

    def test_021yf_extra_root_shards_are_one_model(self):
        """Shard files at the search root are one model, as they are in a folder."""
        with self._extra_models_dir(
            ggufs=[
                "Big-Q4_K_M-00001-of-00002.gguf",
                "Big-Q4_K_M-00002-of-00002.gguf",
                "Small-Q8_0.gguf",
            ]
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Big-Q4_K_M": "Big-Q4_K_M-00001-of-00002.gguf",
                    "Small-Q8_0": "Small-Q8_0.gguf",
                },
            )

            print("[OK] root shard files are one model")

    def test_021yg_extra_shared_folder_name_has_one_owner(self):
        """When several folders share a name, the first one found owns that name
        in both its bare and extra. forms."""
        with self._extra_models_dir(
            ggufs=[
                f"{publisher}/Qwen3-8B-GGUF/{name}"
                for publisher in ("bartowski", "lmstudio-community", "unsloth")
                for name in ("Qwen3-8B-Q4_K_M.gguf", "Qwen3-8B-Q8_0.gguf")
            ]
        ) as extra_dir:
            for requested in ("Qwen3-8B-GGUF", "extra.Qwen3-8B-GGUF"):
                self.assertEqual(
                    self._get_model(requested)["checkpoint"],
                    os.path.join(
                        extra_dir, "bartowski", "Qwen3-8B-GGUF", "Qwen3-8B-Q4_K_M.gguf"
                    ),
                    f"{requested} must resolve to the first folder found",
                )

            print("[OK] a shared folder name has one owner")

    def test_021ygb_extra_shared_folder_name_qualifies_a_later_single_model(self):
        """A later single-model folder whose name an earlier folder owns is
        qualified with the folder that contains it, and the earlier folder
        keeps the name."""
        with self._extra_models_dir(
            ggufs=[
                "alpha/Shared/Llama-Q4_K_M.gguf",
                "alpha/Shared/Llama-Q8_0.gguf",
                "beta/Shared/Mistral-Q4_K_M.gguf",
            ]
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Llama-Q4_K_M": "alpha/Shared/Llama-Q4_K_M.gguf",
                    "Llama-Q8_0": "alpha/Shared/Llama-Q8_0.gguf",
                    "beta-Shared": "beta/Shared/",
                },
            )
            for requested in ("Shared", "extra.Shared"):
                self.assertEqual(
                    self._get_model(requested)["checkpoint"],
                    os.path.join(extra_dir, "alpha", "Shared", "Llama-Q4_K_M.gguf"),
                    f"{requested} must resolve to the first folder found",
                )

            print("[OK] a later single-model folder is qualified")

    def test_021yb_extra_hf_cache_is_named_after_its_repo(self):
        """Naming rule: a model in a Hugging Face or ModelScope cache is named
        after its repo, not after the commit folder it sits in."""
        hf = "models--lemontest--Hf-7B-GGUF"
        ms = "modelscope--models--lemontest--Ms-3B-GGUF"
        with self._extra_models_dir(
            ggufs=[
                f"{hf}/snapshots/commit-1-old/Hf-7B-Q4_K_M.gguf",
                f"{hf}/snapshots/commit-2-live/Hf-7B-Q4_K_M.gguf",
                f"{ms}/snapshots/commit-live/Ms-3B-Q4_K_M.gguf",
            ],
            refs={hf: "commit-2-live", ms: "commit-live"},
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Hf-7B-GGUF": f"{hf}/snapshots/commit-2-live/",
                    "Ms-3B-GGUF": f"{ms}/snapshots/commit-live/",
                    # An older revision left in the cache is prefixed with its commit.
                    "commit-1-old-Hf-7B-GGUF": f"{hf}/snapshots/commit-1-old/",
                },
            )

            legacy = requests.get(
                f"{self.base_url}/models/commit-2-live", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(legacy.status_code, 404, "commit folder must not resolve")

            print("[OK] cache folders are named after their repo")

    def test_021yc_extra_hf_cache_collision_qualifies_with_the_org(self):
        """Naming rule: two orgs shipping one repo name both stay readable,
        because the second is qualified with its org rather than its commit."""
        first = "alpha-commit"
        second = "beta-commit"
        with self._extra_models_dir(
            ggufs=[
                f"models--alpha--Collide-7B-GGUF/snapshots/{first}/Collide-7B-Q4_K_M.gguf",
                f"models--beta--Collide-7B-GGUF/snapshots/{second}/Collide-7B-Q4_K_M.gguf",
            ],
            refs={
                "models--alpha--Collide-7B-GGUF": first,
                "models--beta--Collide-7B-GGUF": second,
            },
        ) as extra_dir:
            # Caches sort by directory, so alpha claims the bare name and beta
            # is qualified with its org, not its commit.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Collide-7B-GGUF": f"models--alpha--Collide-7B-GGUF/snapshots/{first}/",
                    "beta-Collide-7B-GGUF": f"models--beta--Collide-7B-GGUF/snapshots/{second}/",
                },
            )

            print("[OK] a cache collision is qualified with the org")

    def test_021yd_extra_hf_cache_subfolder_takes_the_repo_name(self):
        """Naming rule: a cache whose GGUFs sit in quantization subfolders names
        them <repo>-<folder>, and the subfolder name is not kept as a name."""
        commit = "commit-live"
        snapshot = f"models--lemontest--Subfolder-235B-GGUF/snapshots/{commit}"
        with self._extra_models_dir(
            ggufs=[
                f"{snapshot}/Q4_K_M/Subfolder-235B-Q4_K_M-00001-of-00002.gguf",
                f"{snapshot}/Q4_K_M/Subfolder-235B-Q4_K_M-00002-of-00002.gguf",
                f"{snapshot}/Q8_0/Subfolder-235B-Q8_0.gguf",
            ],
            refs={"models--lemontest--Subfolder-235B-GGUF": commit},
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Subfolder-235B-GGUF-Q4_K_M": f"{snapshot}/Q4_K_M/",
                    "Subfolder-235B-GGUF-Q8_0": f"{snapshot}/Q8_0/",
                },
            )

            # A bare Q8_0 would collide with every other repo shipping that folder.
            legacy = requests.get(
                f"{self.base_url}/models/Q8_0", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(legacy.status_code, 404, "Q8_0 must not resolve")

            print("[OK] cache subfolders carry the repo name")

    def test_021ye_extra_hf_cache_live_revision_owns_the_plain_names(self):
        """Naming rule: names follow the revision refs/main points at, whatever
        order the revisions are discovered in."""
        superseded = "commit-1-old"
        live = "commit-2-live"
        repo = "models--lemontest--Revision-7B-GGUF"
        snapshots = f"{repo}/snapshots"
        with self._extra_models_dir(
            ggufs=[
                f"{snapshots}/{commit}/Revision-7B-{quant}.gguf"
                for commit in (superseded, live)
                for quant in ("Q4_K_M", "Q8_0")
            ],
            refs={repo: live},
        ) as extra_dir:
            # The superseded revision sorts first, so this fails if discovery
            # order decides the winner instead of refs/main.
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Revision-7B-Q4_K_M": f"{snapshots}/{live}/Revision-7B-Q4_K_M.gguf",
                    "Revision-7B-Q8_0": f"{snapshots}/{live}/Revision-7B-Q8_0.gguf",
                    f"{superseded}-Revision-7B-Q4_K_M": f"{snapshots}/{superseded}/Revision-7B-Q4_K_M.gguf",
                    f"{superseded}-Revision-7B-Q8_0": f"{snapshots}/{superseded}/Revision-7B-Q8_0.gguf",
                },
            )

            print("[OK] the live cache revision owns the plain names")

    def test_021yh_extra_cache_lookalikes_keep_folder_naming(self):
        """Naming rule: cache naming needs a real cache with a live revision;
        anything that only resembles one is named like any other folder."""
        with self._extra_models_dir(
            ggufs=[
                # Named like a cache, but has no snapshots/ inside.
                "models--lemontest--Plain-GGUF/model.gguf",
                # Has a snapshots/ folder, but is not inside a cache.
                "projects/snapshots/v1/model.gguf",
                # A cache whose refs/main names a revision that is not on disk,
                # so there is no live revision to name the model after.
                "models--lemontest--Broken-GGUF/snapshots/commit-on-disk/model.gguf",
            ],
            refs={"models--lemontest--Broken-GGUF": "commit-not-on-disk"},
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "models--lemontest--Plain-GGUF": "models--lemontest--Plain-GGUF/",
                    "v1": "projects/snapshots/v1/",
                    "commit-on-disk": "models--lemontest--Broken-GGUF/snapshots/commit-on-disk/",
                },
            )

            print("[OK] cache lookalikes keep folder naming")

    def test_021yi_extra_hf_cache_follows_a_refs_main_switch(self):
        """Switching refs/main on a running server moves the repo name to the
        new revision without resetting extra_models_dir."""
        repo = "models--lemontest--Switch-7B-GGUF"
        snapshots = f"{repo}/snapshots"
        with self._extra_models_dir(
            ggufs=[
                f"{snapshots}/{commit}/Switch-7B-Q4_K_M.gguf"
                for commit in ("commit-1", "commit-2")
            ],
            refs={repo: "commit-1"},
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Switch-7B-GGUF": f"{snapshots}/commit-1/",
                    "commit-2-Switch-7B-GGUF": f"{snapshots}/commit-2/",
                },
            )

            # Written the way llama.cpp updates a ref: a temp file renamed over it.
            refs_main = os.path.join(extra_dir, repo, "refs", "main")
            with open(refs_main + ".tmp", "w") as f:
                f.write("commit-2")
            os.replace(refs_main + ".tmp", refs_main)

            live = os.path.join(extra_dir, *snapshots.split("/"), "commit-2")
            deadline = time.time() + 10
            while (
                self._get_model("Switch-7B-GGUF")["checkpoint"] != live
                and time.time() < deadline
            ):
                time.sleep(0.25)

            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Switch-7B-GGUF": f"{snapshots}/commit-2/",
                    "commit-1-Switch-7B-GGUF": f"{snapshots}/commit-1/",
                },
            )
            self.assertEqual(self._get_model("Switch-7B-GGUF")["checkpoint"], live)

            print("[OK] the repo name follows a refs/main switch")

    def test_021yj_extra_cache_keeps_registered_identity(self):
        """Relocating a complete registered cache must not turn it into extra.*."""
        candidates = [
            (
                "LFM2.5-8B-A1B",
                "LiquidAI",
                "LFM2.5-8B-A1B-GGUF",
                "LFM2.5-8B-A1B-Q4_K_M.gguf",
            ),
            (
                "MiniCPM5-1B-GGUF",
                "OpenBMB",
                "MiniCPM5-1B-GGUF",
                "MiniCPM5-1B-Q4_K_M.gguf",
            ),
            ("Jan-v1-4B-GGUF", "janhq", "Jan-v1-4B-GGUF", "Jan-v1-4B-Q4_K_M.gguf"),
        ]
        models = self._listed_models()
        chosen = next(
            (
                entry
                for entry in candidates
                if entry[0] in models and not models[entry[0]].get("downloaded")
            ),
            None,
        )
        if chosen is None:
            self.skipTest("no uninstalled registered GGUF available")

        name, org, repo_name, filename = chosen
        repo = f"models--{org}--{repo_name}"
        rel = f"{repo}/snapshots/test-active/{filename}"
        checkpoint = self._get_model(name)["checkpoint"]
        with self._extra_models_dir(
            ggufs=[rel], refs={repo: "test-active"}
        ) as extra_dir:
            info = self._get_model(name)
            self.assertEqual(info["checkpoint"], checkpoint)
            self.assertTrue(info["downloaded"], f"registered model missing: {info}")
            self.assertNotEqual(info.get("source"), "extra_models_dir")
            self.assertExtraModelsListed(extra_dir, {})

            # A registered alias must not allow deletion of external files.
            response = requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertNotEqual(response.status_code, 200)
            self.assertTrue(os.path.exists(os.path.join(extra_dir, *rel.split("/"))))

    def test_021yk_extra_cache_draft_files_are_not_main_models(self):
        """MTP/DFlash companions do not create duplicate standalone entries."""
        repo = "models--lemontest--Draft-7B-GGUF"
        snap = f"{repo}/snapshots/test-active"
        with self._extra_models_dir(
            ggufs=[
                f"{snap}/Draft-7B-Q4_K_M.gguf",
                f"{snap}/Draft-7B-Q8_0.gguf",
                f"{snap}/MTP-Draft-7B-Q4_K_M.gguf",
                f"{snap}/DFlash.gguf",
                f"{snap}/Qwen3.8-Flash-Next-MTP-UD-Q3_K_XL.gguf",
                "standalone/MTP-Orphan.gguf",
            ],
            refs={repo: "test-active"},
        ) as extra_dir:
            self.assertExtraModelsListed(
                extra_dir,
                {
                    "Draft-7B-Q4_K_M": f"{snap}/Draft-7B-Q4_K_M.gguf",
                    "Draft-7B-Q8_0": f"{snap}/Draft-7B-Q8_0.gguf",
                },
            )

    def test_021yl_extra_cache_restores_multifile_image_model(self):
        """Non-GGUF catalog models keep their recipes after cache relocation."""
        name = "Krea-2-Turbo"
        models = self._listed_models()
        if name not in models or models[name].get("downloaded"):
            self.skipTest("Krea-2-Turbo unavailable or already in managed cache")
        repo = "models--Comfy-Org--Krea-2"
        snap = f"{repo}/snapshots/test-active"
        files = [
            f"{snap}/diffusion_models/krea2_turbo_bf16.safetensors",
            f"{snap}/text_encoders/qwen3vl_4b_bf16.safetensors",
            f"{snap}/vae/qwen_image_vae.safetensors",
        ]
        with self._extra_models_dir(
            other_files=files, refs={repo: "test-active"}
        ) as extra_dir:
            info = self._get_model(name)
            self.assertEqual(info["recipe"], "thenoise")
            self.assertTrue(info["downloaded"], f"moved Krea files not found: {info}")
            self.assertNotEqual(info.get("source"), "extra_models_dir")

    def test_021ylb_incomplete_auxiliary_keeps_single_gguf(self):
        """Missing companion must not hide an otherwise usable external GGUF."""
        suffix = uuid.uuid4().hex[:8]
        repo_name = f"MissingAux-{suffix}-GGUF"
        repo = f"models--lemon-test--{repo_name}"
        snap = f"{repo}/snapshots/active"
        main_file = "Model-Q4_K_M.gguf"
        mmproj_file = "mmproj-F16.gguf"
        name = f"user.MissingAux-{suffix}"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "recipe": "llamacpp",
                "checkpoints": {
                    "main": f"lemon-test/{repo_name}:{main_file}",
                    "mmproj": f"lemon-test/{repo_name}:{mmproj_file}",
                },
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            with self._extra_models_dir(
                ggufs=[f"{snap}/{main_file}"], refs={repo: "active"}
            ) as extra_dir:
                self.assertFalse(self._get_model(name)["downloaded"])
                self.assertExtraModelsListed(extra_dir, {repo_name: f"{snap}/"})
                extra = self._get_model(repo_name)
                self.assertTrue(extra["downloaded"])
                self.assertEqual(extra["recipe"], "llamacpp")

            # When the companion is present, the registered model owns both files.
            with self._extra_models_dir(
                ggufs=[f"{snap}/{main_file}", f"{snap}/{mmproj_file}"],
                refs={repo: "active"},
            ) as extra_dir:
                self.assertTrue(self._get_model(name)["downloaded"])
                self.assertExtraModelsListed(extra_dir, {})
        finally:
            response = requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)

    def test_021ylc_incomplete_flux_gguf_stays_visible(self):
        """A FLUX image registration without its encoder must not claim its GGUF."""
        name = "Flux-2-Klein-9B-GGUF"
        catalog = self._listed_models()
        if name not in catalog or catalog[name]["downloaded"]:
            self.skipTest("FLUX image recipe unavailable or installed in managed cache")

        repo = "models--unsloth--FLUX.2-klein-9B-GGUF"
        snap = f"{repo}/snapshots/active"
        main_file = "flux-2-klein-9b-Q8_0.gguf"
        with self._extra_models_dir(
            ggufs=[f"{snap}/{main_file}"], refs={repo: "active"}
        ) as extra_dir:
            registered = self._get_model(name)
            self.assertEqual(registered["recipe"], "sd-cpp")
            self.assertFalse(registered["downloaded"])
            self.assertExtraModelsListed(
                extra_dir, {"FLUX.2-klein-9B-GGUF": f"{snap}/"}
            )

    def test_021ym_registered_shards_and_unrelated_quantization(self):
        """Every registered shard stays out of extra.*, other variants remain."""
        name = f"user.Shards-{uuid.uuid4().hex[:8]}"
        repo = "models--lemon-test--Shards-GGUF"
        snap = f"{repo}/snapshots/active"
        first = "Shards-Q4_K_M-00001-of-00002.gguf"
        second = "Shards-Q4_K_M-00002-of-00002.gguf"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "checkpoint": f"lemon-test/Shards-GGUF:{first}",
                "recipe": "llamacpp",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            with self._extra_models_dir(
                ggufs=[
                    f"{snap}/{first}",
                    f"{snap}/{second}",
                    f"{snap}/Shards-Q8_0.gguf",
                    f"{snap}/Shards-Q5_K_M.gguf",
                ],
                refs={repo: "active"},
            ) as extra_dir:
                self.assertTrue(self._get_model(name)["downloaded"])
                self.assertExtraModelsListed(
                    extra_dir,
                    {
                        "Shards-Q8_0": f"{snap}/Shards-Q8_0.gguf",
                        "Shards-Q5_K_M": f"{snap}/Shards-Q5_K_M.gguf",
                    },
                )

            # Missing shards must not create an extra.* duplicate of the
            # registered model, while unrelated quantizations remain discoverable.
            with self._extra_models_dir(
                ggufs=[
                    f"{snap}/{first}",
                    f"{snap}/Shards-Q8_0.gguf",
                    f"{snap}/Shards-Q5_K_M.gguf",
                ],
                refs={repo: "active"},
            ) as extra_dir:
                self.assertFalse(self._get_model(name)["downloaded"])
                self.assertExtraModelsListed(
                    extra_dir,
                    {
                        "Shards-Q8_0": f"{snap}/Shards-Q8_0.gguf",
                        "Shards-Q5_K_M": f"{snap}/Shards-Q5_K_M.gguf",
                    },
                )

            # Corrupting either shard must suppress the whole registered family.
            for damaged in (first, second):
                with self._extra_models_dir(
                    ggufs=[
                        f"{snap}/{first}",
                        f"{snap}/{second}",
                        f"{snap}/Shards-Q8_0.gguf",
                        f"{snap}/Shards-Q5_K_M.gguf",
                    ],
                    gguf_sizes={f"{snap}/{damaged}": 1},
                    refs={repo: "active"},
                ) as extra_dir:
                    self.assertFalse(self._get_model(name)["downloaded"])
                    self.assertExtraModelsListed(
                        extra_dir,
                        {
                            "Shards-Q8_0": f"{snap}/Shards-Q8_0.gguf",
                            "Shards-Q5_K_M": f"{snap}/Shards-Q5_K_M.gguf",
                        },
                    )
        finally:
            # Restore the original extra directory before removing registration.
            response = requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)

    def test_021ymb_empty_draft_does_not_expose_main_shards(self):
        """An invalid auxiliary role must not expose registered main shards."""
        suffix = uuid.uuid4().hex[:8]
        model_base = f"EarlyAux-{suffix}"
        repo_name = f"{model_base}-GGUF"
        repo = f"models--lemon-test--{repo_name}"
        snap = f"{repo}/snapshots/active"
        first = f"{model_base}-Q4_K_M-00001-of-00002.gguf"
        second = f"{model_base}-Q4_K_M-00002-of-00002.gguf"
        other = f"{model_base}-Q8_0.gguf"
        unrelated = f"{model_base}-Q5_K_M.gguf"
        name = f"user.{model_base}"

        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "recipe": "llamacpp",
                "checkpoints": {
                    "draft": "",
                    "main": f"lemon-test/{repo_name}:{first}",
                },
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            for main_files in ([first, second], [first]):
                with self._extra_models_dir(
                    ggufs=[
                        f"{snap}/{file}" for file in [*main_files, other, unrelated]
                    ],
                    refs={repo: "active"},
                ) as extra_dir:
                    self.assertFalse(self._get_model(name)["downloaded"])
                    self.assertExtraModelsListed(
                        extra_dir,
                        {
                            f"{model_base}-Q8_0": f"{snap}/{other}",
                            f"{model_base}-Q5_K_M": f"{snap}/{unrelated}",
                        },
                    )
        finally:
            # A blank draft checkpoint makes the registration undeletable.
            response = requests.post(
                f"{self.base_url}/models/register",
                json={
                    "model_name": name,
                    "recipe": "llamacpp",
                    "checkpoint": f"lemon-test/{repo_name}:{first}",
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)
            response = requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)

    def test_021yn_external_ref_cannot_escape_its_repository(self):
        """A refs/main redirect into a sibling cache may not adopt its files."""
        name = f"user.Ref-Escape-{uuid.uuid4().hex[:8]}"
        repo = "models--lemon-test--Ref-Escape-GGUF"
        sibling = "models--other--Sibling-GGUF"
        filename = "Ref-Escape-Q4_K_M.gguf"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "checkpoint": f"lemon-test/Ref-Escape-GGUF:{filename}",
                "recipe": "llamacpp",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            with self._extra_models_dir(
                ggufs=[f"{sibling}/snapshots/live/{filename}"],
                refs={repo: f"../../{sibling}/snapshots/live"},
            ):
                self.assertFalse(self._get_model(name)["downloaded"])
            with self._extra_models_dir(
                ggufs=[f"{sibling}/snapshots/live/{filename}"],
                other_files=[f"{repo}/snapshots/.keep"],
                refs={repo: f"../../{sibling}/snapshots/live"},
            ):
                self.assertFalse(self._get_model(name)["downloaded"])
        finally:
            response = requests.post(
                f"{self.base_url}/delete",
                json={"model_name": name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(response.status_code, 200, response.text)

    def test_021yo_delete_user_registration_with_external_weights(self):
        """Deleting a user registration must leave its external GGUF untouched."""
        name = f"user.External-Only-{uuid.uuid4().hex[:8]}"
        repo = "models--lemon-test--External-Only-GGUF"
        filename = "External-Only-Q4_K_M.gguf"
        relative = f"{repo}/snapshots/live/{filename}"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "checkpoint": f"lemon-test/External-Only-GGUF:{filename}",
                "recipe": "llamacpp",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            with self._extra_models_dir(
                ggufs=[relative], refs={repo: "live"}
            ) as extra_dir:
                self.assertTrue(self._get_model(name)["downloaded"])
                response = requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertTrue(
                    os.path.isfile(os.path.join(extra_dir, *relative.split("/")))
                )
                self.assertNotIn(name.removeprefix("user."), self._listed_models())
        finally:
            if name.removeprefix("user.") in self._listed_models():
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )

    def test_021yp_legacy_auxiliary_in_managed_main_repo(self):
        """Deletion must still work for an old multi-repo cache layout."""
        # Use an isolated daemon/cache so no developer or CI model files are touched.
        with tempfile.TemporaryDirectory(prefix="lemond_legacy_aux_") as root:
            models_root = os.path.join(root, "models")
            repo = "models--lemon-test--Legacy-Main-GGUF"
            repo_dir = os.path.join(models_root, repo)
            snapshot = os.path.join(repo_dir, "snapshots", "active")
            os.makedirs(os.path.join(repo_dir, "refs"), exist_ok=True)
            with open(os.path.join(repo_dir, "refs", "main"), "w") as f:
                f.write("active")
            main_file = "Legacy-Main-Q4_K_M.gguf"
            mmproj_file = "mmproj-legacy.gguf"
            self._write_stub_gguf_file(os.path.join(snapshot, main_file))
            self._write_stub_gguf_file(os.path.join(snapshot, mmproj_file))

            with _running_lemond(
                config={"models_dir": models_root, "disable_model_filtering": True},
                cache_prefix="lemond_legacy_layout_",
            ) as (proc, port, headers, log_path):
                self.assertTrue(
                    _wait_until_healthy(proc, port, headers),
                    f"isolated lemond did not start (log: {log_path})",
                )
                url = f"http://127.0.0.1:{port}/api/v1"
                name = f"user.Legacy-Aux-{uuid.uuid4().hex[:8]}"
                response = requests.post(
                    f"{url}/models/register",
                    headers=headers,
                    json={
                        "model_name": name,
                        "recipe": "llamacpp",
                        "checkpoints": {
                            "main": f"lemon-test/Legacy-Main-GGUF:{main_file}",
                            "mmproj": f"lemon-test/Legacy-Aux-GGUF:{mmproj_file}",
                        },
                    },
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                response = requests.get(
                    f"{url}/models/{name}", headers=headers, timeout=TIMEOUT_DEFAULT
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertTrue(response.json()["downloaded"], response.text)
                response = requests.post(
                    f"{url}/delete",
                    headers=headers,
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertFalse(
                    os.path.exists(repo_dir),
                    "managed legacy cache must be deleted, not just unregistered",
                )
                response = requests.get(
                    f"{url}/models?show_all=true",
                    headers=headers,
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertNotIn(name, [m["id"] for m in response.json()["data"]])

    def test_021yq_legacy_external_auxiliary_preserves_identity(self):
        """Relocated legacy auxiliary files keep the registration and remain user-managed."""
        name = f"user.Legacy-Extra-{uuid.uuid4().hex[:8]}"
        repo = "models--lemon-test--Legacy-Extra-GGUF"
        snap = f"{repo}/snapshots/active"
        main_file = "Legacy-Extra-Q4_K_M.gguf"
        mmproj_file = "mmproj-legacy-extra.gguf"
        response = requests.post(
            f"{self.base_url}/models/register",
            json={
                "model_name": name,
                "recipe": "llamacpp",
                "checkpoints": {
                    "main": f"lemon-test/Legacy-Extra-GGUF:{main_file}",
                    "mmproj": f"lemon-test/Legacy-Other-GGUF:{mmproj_file}",
                },
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        try:
            with self._extra_models_dir(
                ggufs=[f"{snap}/{main_file}", f"{snap}/{mmproj_file}"],
                refs={repo: "active"},
            ) as extra_dir:
                info = self._get_model(name)
                self.assertTrue(info["downloaded"], info)
                self.assertNotEqual(info.get("source"), "extra_models_dir")
                self.assertExtraModelsListed(extra_dir, {})
                response = requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertTrue(
                    os.path.isfile(os.path.join(extra_dir, *snap.split("/"), main_file))
                )
                self.assertTrue(
                    os.path.isfile(
                        os.path.join(extra_dir, *snap.split("/"), mmproj_file)
                    )
                )
        finally:
            if name.removeprefix("user.") in self._listed_models():
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )

    def test_021r_openai_chat_extra_models_precedence(self):
        """Regression test for #2014: OpenAI API resolves aliases to local files, shadowing built-ins."""
        # Use a built-in model name to prove precedence and alias resolution simultaneously
        bare = ENDPOINT_TEST_MODEL
        with self._extra_models_dir(ggufs=[f"{bare}.gguf"]) as extra_dir:
            self.assertExtraModelsListed(extra_dir, {bare: f"{bare}.gguf"})

            # 500 (Failed to load) proves it resolved to our local stub instead of the real built-in.
            payload = {"model": bare, "messages": [{"role": "user", "content": "hi"}]}
            resp = requests.post(
                f"http://localhost:{PORT}/v1/chat/completions",
                json=payload,
                timeout=TIMEOUT_DEFAULT,
            )

            self.assertEqual(resp.status_code, 500)
            self.assertIn(
                "Failed to load model", resp.json().get("error", {}).get("message", "")
            )

            print(f"[OK] OpenAI API correctly resolves local shadowing for: {bare}")

    def _get_test_backend(self):
        """Get a lightweight test backend based on platform."""
        import sys

        if sys.platform == "darwin":
            return "llamacpp", "metal"
        else:
            return "llamacpp", "cpu"

    def test_022_install_backend_non_streaming(self):
        """Test installing a backend via /install endpoint (non-streaming)."""
        recipe, backend = self._get_test_backend()

        # First uninstall to get clean state
        requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Install (non-streaming)
        response = requests.post(
            f"{self.base_url}/install",
            json={"recipe": recipe, "backend": backend, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertEqual(data["status"], "success")
        self.assertEqual(data["recipe"], recipe)
        self.assertEqual(data["backend"], backend)
        print(f"[OK] Non-streaming install of {recipe}:{backend}")

    def test_023_install_backend_streaming(self):
        """Test installing a backend with SSE streaming progress."""
        recipe, backend = self._get_test_backend()

        # Uninstall first to force a fresh download
        requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Install with streaming
        response = requests.post(
            f"{self.base_url}/install",
            json={"recipe": recipe, "backend": backend, "stream": True},
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        # Parse SSE events
        got_progress = False
        got_complete = False
        for line in response.iter_lines(decode_unicode=True):
            if not line:
                continue
            if line.startswith("event: progress"):
                got_progress = True
            elif line.startswith("event: complete"):
                got_complete = True
            elif line.startswith("event: error"):
                self.fail(f"Received error event: {line}")

        self.assertTrue(got_complete, "Expected 'complete' SSE event")
        print(
            f"[OK] Streaming install of {recipe}:{backend} (progress events: {got_progress})"
        )

    def test_024_install_already_installed(self):
        """Test that installing an already-installed backend returns quickly."""
        recipe, backend = self._get_test_backend()

        response = requests.post(
            f"{self.base_url}/install",
            json={"recipe": recipe, "backend": backend, "stream": False},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertEqual(data["status"], "success")
        print(
            f"[OK] Re-install of already-installed {recipe}:{backend} returned quickly"
        )

    def test_025_uninstall_backend(self):
        """Test uninstalling a backend via /uninstall endpoint."""
        recipe, backend = self._get_test_backend()

        # Ensure installed first
        requests.post(
            f"{self.base_url}/install",
            json={"recipe": recipe, "backend": backend, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Verify via system-info
        response = requests.get(f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT)
        info = response.json()
        self.assertTrue(
            info["recipes"][recipe]["backends"][backend].get("state", "")
            in {"installed", "update_required"},
            f"Expected {recipe}:{backend} to be installed before uninstall",
        )

        # Uninstall
        response = requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertEqual(data["status"], "success")
        print(f"[OK] Uninstalled {recipe}:{backend}")

    def test_026_uninstall_not_installed(self):
        """Test uninstalling a backend that isn't installed."""
        recipe, backend = self._get_test_backend()

        # Uninstall twice - second time should still return 200
        requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_DEFAULT,
        )
        response = requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        print(f"[OK] Uninstalling non-installed {recipe}:{backend} returns 200")

    def test_027_reinstall_after_uninstall(self):
        """Test full cycle: install, verify, uninstall, verify, reinstall."""
        recipe, backend = self._get_test_backend()

        # Re-install to leave system in clean state for other tests
        response = requests.post(
            f"{self.base_url}/install",
            json={"recipe": recipe, "backend": backend, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        print(f"[OK] Reinstalled {recipe}:{backend} - system in clean state")

    def test_028_install_missing_params(self):
        """Test that /install returns 400 for missing parameters."""
        response = requests.post(
            f"{self.base_url}/install",
            json={"recipe": "llamacpp"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400)
        print("[OK] /install returns 400 for missing 'backend' parameter")

    MIRROR_PATH = (
        "/api/v1/datasets/lemonade-sdk/backends/repo?Revision=master&FilePath="
    )

    def _skip_if_unhashed(self, response):
        # A pin bump can reach the mirror before its checksums merge; lemond
        # rightly refuses the file until then.
        if (
            response.status_code != 200
            and "so it will not be installed from the ModelScope mirror"
            in response.text
        ):
            self.skipTest(
                "this build has no ModelScope checksum for the pinned backend yet"
            )

    def _dry_run(self, recipe, backend, source):
        response = requests.post(
            f"{self.base_url}/install/dry-run",
            json={"recipe": recipe, "backend": backend, "source": source},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        return response.json()

    def test_028a_backend_source_dry_run_urls(self):
        """A request's backend source picks GitHub or the ModelScope mirror URL."""
        from urllib.parse import quote

        mirror = self._dry_run("onnxruntime", "cpu", "modelscope")
        path = f"github/{mirror['repo']}/{mirror['version']}/{mirror['filename']}"
        # The host follows MODELSCOPE_ENDPOINT, so only the dataset path is fixed.
        self.assertTrue(
            mirror["url"].endswith(self.MIRROR_PATH + quote(path, safe="")),
            mirror["url"],
        )

        github = self._dry_run("onnxruntime", "cpu", "github")
        self.assertEqual(
            github["url"],
            f"https://github.com/{github['repo']}/releases/download/"
            f"{github['version']}/{github['filename']}",
        )
        print("[OK] dry-run URL follows the request's backend source")

    def test_028b_backend_source_rejects_unknown(self):
        """Only github and modelscope are accepted as a request's backend source."""
        for path, body in (
            ("install", {"recipe": "onnxruntime", "backend": "cpu", "source": "x"}),
            (
                "install/dry-run",
                {"recipe": "onnxruntime", "backend": "cpu", "source": "x"},
            ),
            ("load", {"model_name": ENDPOINT_TEST_MODEL, "backend_source": "x"}),
        ):
            response = requests.post(
                f"{self.base_url}/{path}", json=body, timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(response.status_code, 400, f"{path}: {response.text}")
        print("[OK] unknown backend sources are rejected with 400")

    def test_028c_install_from_modelscope_mirror(self):
        """A backend installs from the ModelScope mirror, verified by its pinned SHA-256."""
        import sys

        if not sys.platform.startswith(("linux", "win32")):
            self.skipTest("ort-server is only mirrored for Linux and Windows here")
        recipe, backend = "onnxruntime", "cpu"
        url = self._dry_run(recipe, backend, "modelscope")["url"]
        try:
            with requests.get(url, stream=True, timeout=30) as probe:
                if probe.status_code == 404:
                    self.skipTest("the mirror does not have this pin yet")
        except requests.RequestException as e:
            self.skipTest(f"ModelScope is not reachable from this runner: {e}")

        uninstall = requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": recipe, "backend": backend},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        # An installed copy would make the install succeed without downloading.
        self.assertEqual(uninstall.status_code, 200, uninstall.text)
        try:
            response = requests.post(
                f"{self.base_url}/install",
                json={
                    "recipe": recipe,
                    "backend": backend,
                    "source": "modelscope",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self._skip_if_unhashed(response)
            # Unpinned or mismatched files are refused, so success proves the hash.
            self.assertEqual(response.status_code, 200, response.text)
            self.assertEqual(response.json()["status"], "success")
        finally:
            requests.post(
                f"{self.base_url}/uninstall",
                json={"recipe": recipe, "backend": backend},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
        print("[OK] onnxruntime:cpu installed from the ModelScope mirror")

    def test_028d_modelscope_backend_then_inference(self):
        """Install a llamacpp backend from ModelScope, then run real inference.

        Tests the full path: backend downloaded and hash-verified from the mirror,
        model loaded, chat completion returns a non-empty response.
        Skips if ModelScope is unreachable or the backend pin is not mirrored yet.
        """
        import sys

        backend = "metal" if sys.platform == "darwin" else "cpu"

        url = self._dry_run("llamacpp", backend, "modelscope")["url"]
        try:
            with requests.get(url, stream=True, timeout=30) as probe:
                if probe.status_code == 404:
                    self.skipTest(f"llamacpp:{backend} not mirrored yet")
        except requests.RequestException as e:
            self.skipTest(f"ModelScope not reachable: {e}")

        uninstall = requests.post(
            f"{self.base_url}/uninstall",
            json={"recipe": "llamacpp", "backend": backend},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(uninstall.status_code, 200, uninstall.text)

        load = requests.post(
            f"{self.base_url}/load",
            json={
                "model_name": ENDPOINT_TEST_MODEL,
                "llamacpp_backend": backend,
                "backend_source": "modelscope",
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self._skip_if_unhashed(load)
        self.assertEqual(load.status_code, 200, load.text)

        response = self.get_openai_client().chat.completions.create(
            model=ENDPOINT_TEST_MODEL,
            messages=[{"role": "user", "content": "Say hello."}],
            max_tokens=16,
        )
        self.assertTrue(
            response.choices[0].message.content.strip(),
            "Expected a non-empty response",
        )
        print(
            f"[OK] llamacpp:{backend} from ModelScope mirror ran inference: "
            f"{response.choices[0].message.content.strip()[:60]!r}"
        )

    def test_029_system_info_release_url(self):
        """Test that system-info includes release_url for backends."""
        response = requests.get(f"{self.base_url}/system-info", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)
        data = response.json()

        # Check that at least one backend has a release_url
        found_url = False
        if "recipes" in data:
            for recipe_name, recipe_info in data["recipes"].items():
                if "backends" in recipe_info:
                    for backend_name, backend_info in recipe_info["backends"].items():
                        if "release_url" in backend_info:
                            found_url = True
                            url = backend_info["release_url"]
                            self.assertTrue(
                                url.startswith("https://github.com/"),
                                f"Expected GitHub URL, got: {url}",
                            )
                            break
                if found_url:
                    break

        self.assertTrue(
            found_url, "Expected at least one backend with release_url in system-info"
        )
        print("[OK] system-info contains release_url for backends")

    # =========================================================================
    # PULL/VARIANTS TESTS
    # The two error-only tests (030, 031) run in every CI environment because
    # they never touch the network — the server rejects the request before any
    # HuggingFace call is made.
    #
    # The live-network tests (032, 033) are gated behind the env var
    # LEMONADE_INTEGRATION_TESTS=1 so they are opt-in and do not cause
    # failures due to HF rate limits, network policy, or HF outages in
    # standard CI runs.
    # =========================================================================

    def test_030_pull_variants_missing_checkpoint_returns_400(self):
        """GET /pull/variants without checkpoint param returns 400 with exact error message."""
        response = requests.get(
            f"{self.base_url}/pull/variants",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            400,
            f"Expected 400 for missing checkpoint, got {response.status_code}: {response.text}",
        )
        data = response.json()
        self.assertIn("error", data)
        self.assertIn(
            "Missing required query parameter 'checkpoint'",
            data["error"],
            f"Unexpected error message: {data['error']}",
        )
        print("[OK] Missing checkpoint param returns 400 with descriptive error")

    def test_031_pull_variants_malformed_checkpoint_returns_400(self):
        """GET /pull/variants with checkpoint missing '/' returns 400 with exact error message."""
        response = requests.get(
            f"{self.base_url}/pull/variants",
            params={"checkpoint": "noslashrepo"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            400,
            f"Expected 400 for malformed checkpoint, got {response.status_code}: {response.text}",
        )
        data = response.json()
        self.assertIn("error", data)
        self.assertIn(
            "owner/name",
            data["error"],
            f"Expected 'owner/name' format hint in error message, got: {data['error']}",
        )
        print(
            "[OK] Malformed checkpoint (no slash) returns 400 with owner/name format hint"
        )

    @unittest.skipUnless(
        os.environ.get("LEMONADE_INTEGRATION_TESTS") == "1",
        "Skipped: set LEMONADE_INTEGRATION_TESTS=1 to run live HuggingFace tests",
    )
    def test_032_pull_variants_nonexistent_checkpoint_returns_404(self):
        """GET /pull/variants for a repo that does not exist on HuggingFace returns 404.

        Requires LEMONADE_INTEGRATION_TESTS=1 — makes a live HuggingFace API call.
        """
        checkpoint = "lemonade-nonexistent-owner/lemonade-nonexistent-repo-xyz"
        response = requests.get(
            f"{self.base_url}/pull/variants",
            params={"checkpoint": checkpoint},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            404,
            f"Expected 404 for nonexistent HF repo, got {response.status_code}: {response.text}",
        )
        data = response.json()
        self.assertIn("error", data)
        self.assertIn(
            checkpoint,
            data["error"],
            f"Expected checkpoint name in 404 error message, got: {data['error']}",
        )
        self.assertIn(
            "not found on Hugging Face",
            data["error"],
            f"Unexpected 404 error message: {data['error']}",
        )
        print(
            "[OK] Nonexistent HuggingFace checkpoint returns 404 with descriptive error"
        )

    @unittest.skipUnless(
        os.environ.get("LEMONADE_INTEGRATION_TESTS") == "1",
        "Skipped: set LEMONADE_INTEGRATION_TESTS=1 to run live HuggingFace tests",
    )
    def test_033_pull_variants_valid_checkpoint_returns_variant_list(self):
        """GET /pull/variants for a known public GGUF repo returns a valid variant list.

        Requires LEMONADE_INTEGRATION_TESTS=1 — makes a live HuggingFace API call.
        Uses TheBloke/TinyLlama-1.1B-Chat-v1.0-GGUF as a stable, small public fixture.
        """
        checkpoint = "TheBloke/TinyLlama-1.1B-Chat-v1.0-GGUF"
        response = requests.get(
            f"{self.base_url}/pull/variants",
            params={"checkpoint": checkpoint},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            200,
            f"Expected 200 for valid checkpoint, got {response.status_code}: {response.text}",
        )
        data = response.json()

        # Top-level fields per documented API contract
        self.assertIn("checkpoint", data)
        self.assertIn("recipe", data)
        self.assertIn("suggested_name", data)
        self.assertIn("variants", data)

        # checkpoint must echo the input value exactly
        self.assertEqual(
            data["checkpoint"],
            checkpoint,
            f"Expected checkpoint to echo input '{checkpoint}', got '{data['checkpoint']}'",
        )

        # recipe must be a non-empty string
        self.assertIsInstance(data["recipe"], str)
        self.assertGreater(len(data["recipe"]), 0, "Expected non-empty recipe string")

        # variants must be a non-empty list
        variants = data["variants"]
        self.assertIsInstance(variants, list)
        self.assertGreater(
            len(variants), 0, "Expected at least one variant for TinyLlama GGUF repo"
        )

        # every variant must carry all documented fields including size_bytes
        for v in variants:
            self.assertIn("name", v)
            self.assertIn("primary_file", v)
            self.assertIn("files", v)
            self.assertIn("sharded", v)
            self.assertIn(
                "size_bytes",
                v,
                f"Variant '{v.get('name')}' is missing 'size_bytes' field",
            )
            self.assertIsInstance(v["files"], list)
            self.assertGreater(
                len(v["files"]), 0, f"Variant '{v.get('name')}' has empty files list"
            )
            self.assertIsInstance(v["sharded"], bool)
            self.assertIsInstance(v["size_bytes"], int)
            self.assertGreater(
                v["size_bytes"],
                0,
                f"Variant '{v.get('name')}' has no file size metadata",
            )

        print(
            f"[OK] Valid checkpoint returned {len(variants)} variant(s): "
            f"{[v['name'] for v in variants]}"
        )

    @unittest.skipUnless(
        os.environ.get("LEMONADE_INTEGRATION_TESTS") == "1",
        "Skipped: set LEMONADE_INTEGRATION_TESTS=1 to run live HuggingFace tests",
    )
    def test_033_pull_variants_rejects_incompatible_gguf(self):
        """A GGUF repository without a model architecture is not a llama.cpp model."""
        checkpoint = "stduhpf/Krea-2-Turbo-GGUF"
        response = requests.get(
            f"{self.base_url}/pull/variants",
            params={"checkpoint": checkpoint},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            400,
            f"Expected 400 for incompatible checkpoint, got "
            f"{response.status_code}: {response.text}",
        )
        error = response.json().get("error", "")
        self.assertIn("not compatible with llama.cpp", error)
        self.assertIn("does not declare a model architecture", error)
        print("[OK] Incompatible GGUF checkpoint was rejected before download")

    @unittest.skipUnless(
        os.environ.get("LEMONADE_INTEGRATION_TESTS") == "1",
        "Skipped: set LEMONADE_INTEGRATION_TESTS=1 to run live HuggingFace tests",
    )
    def test_033_pull_variants_rejects_repo_without_supported_files(self):
        """A repository with no GGUF, ONNX or Omni files is a 400, not a server error."""
        checkpoint = "Qwen/Qwen1.5-0.5B-Chat"
        response = requests.get(
            f"{self.base_url}/pull/variants",
            params={"checkpoint": checkpoint, "source": "huggingface"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            response.status_code,
            400,
            f"Expected 400 for a repository without supported files, got "
            f"{response.status_code}: {response.text}",
        )
        self.assertIn(
            "No supported model files found", response.json().get("error", "")
        )
        print("[OK] Repository without supported files was rejected with 400")

    def test_035_second_lemond_on_busy_port_exits_nonzero(self):
        """A second lemond on an in-use port must refuse to start and exit non-zero.

        Regression test for the duplicate-port guard: lemond preflight-probes the
        listen port and if another server already holds it, prints a clear error
        to stderr and exits non-zero instead of silently failing to bind. This
        test starts a real lemond on a fresh port, launches a second lemond on the
        same port, and asserts the second one (a) exits non-zero, (b) reports the
        port is already in use, and (c) leaves the first server healthy.
        """
        lemond_binary = _resolve_lemond_binary()
        if not lemond_binary:
            self.skipTest("lemond binary not found (build it or add it to PATH)")

        headers = {}
        api_key = os.environ.get("LEMONADE_API_KEY")
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        port = _pick_free_port()
        cache_dir = tempfile.mkdtemp(prefix="lemond_dupport_")
        first_log_path = os.path.join(cache_dir, "first_lemond.log")
        cmd = [lemond_binary, cache_dir, "--port", str(port)]

        first = None
        second = None
        try:
            # --- Start the first lemond and wait until it is healthy ---
            with open(first_log_path, "w", encoding="utf-8") as first_log:
                first = subprocess.Popen(
                    cmd,
                    stdout=first_log,
                    stderr=subprocess.STDOUT,
                    env=os.environ.copy(),
                )

            deadline = time.time() + 60
            first_healthy = False
            while time.time() < deadline:
                if first.poll() is not None:
                    break  # exited early; surface the log below
                if _lemond_health_ok(port, headers):
                    first_healthy = True
                    break
                time.sleep(1)

            if not first_healthy:
                with open(first_log_path, "r", encoding="utf-8", errors="replace") as f:
                    log = f.read()
                self.fail(
                    f"First lemond never became healthy on port {port}.\n"
                    f"=== lemond log ===\n{log}"
                )

            # --- Start the second lemond on the SAME port; it must refuse ---
            second = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=os.environ.copy(),
            )
            try:
                out, err = second.communicate(timeout=30)
            except subprocess.TimeoutExpired:
                second.kill()
                out, err = second.communicate()
                self.fail(
                    "Second lemond did not exit; it should fail fast on the "
                    f"in-use port {port}."
                )

            combined = f"{out or ''}\n{err or ''}"

            self.assertNotEqual(
                second.returncode,
                0,
                "Second lemond on an in-use port must exit non-zero, "
                f"got exit code 0.\n=== output ===\n{combined}",
            )
            self.assertIn(
                "already in use",
                combined.lower(),
                "Second lemond should report the port is already in use.\n"
                f"=== output ===\n{combined}",
            )

            # --- The original server must still be healthy ---
            self.assertTrue(
                _lemond_health_ok(port, headers),
                "First lemond should remain healthy after the duplicate was "
                "rejected.",
            )

            print(
                f"[OK] Second lemond on in-use port {port} exited "
                f"{second.returncode} and first server stayed healthy"
            )
        finally:
            for proc in (second, first):
                if proc is not None and proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=10)
            shutil.rmtree(cache_dir, ignore_errors=True)

    def test_034_shared_repo_variant_resolves_after_refs_main_advances(self):
        """Regression for #2300: two models sharing one HF repo with different
        quants must both stay resolvable after refs/main advances past one of them.

        HF refs/main is a single sticky per-repo pointer (advanced only on a
        successful pull). When a sibling variant is pulled/updated, refs/main moves
        to a snapshot that contains only that variant; the other variant stays in
        the previous snapshot, so refs/main no longer covers both. On the next
        models-cache build (i.e. after a lemond restart) the GGUF resolver, which
        searches only the refs/main snapshot, then reports the variant not covered
        by refs/main as not downloaded even though its file is still cached. The fix
        broadens the resolver to fall back to all snapshots when the active one
        lacks the requested variant.

        Repro without waiting for a real upstream commit: pull both variants (they
        land in one snapshot under the current commit), then move one variant into a
        fresh snapshot and repoint refs/main at it, so the two variants live in
        different snapshots. The models cache is then rebuilt by pulling an
        unrelated model from a *different* repo (re-pulling a shared-repo model would
        query HF and repair refs/main, masking the bug).
        """
        a_name = SHARED_REPO_MODEL_A_NAME
        b_name = SHARED_REPO_MODEL_B_NAME
        repo_id, a_file = SHARED_REPO_MODEL_A_CHECKPOINT.split(":", 1)
        b_file = SHARED_REPO_MODEL_B_CHECKPOINT.split(":", 1)[1]
        repo_cache_dir = "models--" + repo_id.replace("/", "--")
        throwaway = f"user.OrphanRebuild-{uuid.uuid4().hex[:8]}"

        def _pull(model_name, checkpoint):
            r = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": model_name,
                    "recipe": "llamacpp",
                    "checkpoints": {"main": checkpoint},
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(r.status_code, 200, r.text)

        def _delete(model_name):
            # Best-effort cleanup; ignore status so one failure does not mask others.
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": model_name},
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
            except requests.RequestException:
                pass

        def _downloaded(model_name):
            # GET /models/{id} -> get_model_info() -> build_cache(), so this re-runs
            # the on-disk resolver against the staged cache state.
            r = requests.get(
                f"{self.base_url}/models/{model_name}", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(r.status_code, 200, r.text)
            return r.json().get("downloaded", False)

        try:
            # 1. Pull both variants of the shared repo. With a single upstream commit
            #    both files land in the same snapshots/<commit>/ directory.
            _pull(a_name, SHARED_REPO_MODEL_A_CHECKPOINT)
            _pull(b_name, SHARED_REPO_MODEL_B_CHECKPOINT)
            self.assertTrue(_downloaded(a_name), "Variant A should download")
            self.assertTrue(_downloaded(b_name), "Variant B should download")

            # Locate the server's real HF cache (handles config models_dir overrides
            # and packaged servers running under a different user/HOME).
            cache_root = self._server_hf_cache_root(repo_cache_dir)
            if cache_root is None:
                self.skipTest(
                    "Cannot locate the server's HF cache from the test process; "
                    "the shared-repo resolution path needs on-disk snapshot access."
                )

            repo_dir = os.path.join(cache_root, repo_cache_dir)
            snapshots_dir = os.path.join(repo_dir, "snapshots")
            refs_main = os.path.join(repo_dir, "refs", "main")

            with open(refs_main, encoding="utf-8") as f:
                cur_rev = f.read().strip()
            cur_snapshot = os.path.join(snapshots_dir, cur_rev)
            a_in_cur = os.path.join(cur_snapshot, a_file)
            b_in_cur = os.path.join(cur_snapshot, b_file)
            if not (os.path.exists(a_in_cur) and os.path.exists(b_in_cur)):
                self.skipTest(
                    "Shared-repo variants are not co-located in the active snapshot "
                    "(upstream layout changed); cannot stage the orphan."
                )

            # 2. Simulate an upstream commit being pulled for one variant: move B
            #    into a fresh snapshot and advance refs/main to it. This mirrors what
            #    a real pull does — only the freshly pulled file lands in the new
            #    snapshot, so the two variants no longer share one snapshot and
            #    refs/main no longer covers both of them. (The repo here stores real
            #    files in the snapshot dirs, so the file is relocated directly.)
            new_rev = "0" * 40
            new_snapshot = os.path.join(snapshots_dir, new_rev)
            os.makedirs(new_snapshot, exist_ok=True)
            os.rename(b_in_cur, os.path.join(new_snapshot, b_file))
            os.makedirs(os.path.dirname(refs_main), exist_ok=True)
            with open(refs_main, "w", encoding="utf-8") as f:
                f.write(new_rev)

            # Sanity: each variant now lives in a different snapshot, and refs/main
            # points at the one that holds only B.
            self.assertTrue(
                os.path.exists(os.path.join(new_snapshot, b_file)),
                "Setup error: B must be in the new refs/main snapshot",
            )
            self.assertFalse(
                os.path.exists(os.path.join(new_snapshot, a_file)),
                "Setup error: A must not be in the new refs/main snapshot",
            )
            self.assertTrue(
                os.path.exists(a_in_cur),
                "Setup error: A must remain in the previous snapshot",
            )

            # 3. Force a models-cache rebuild without touching the shared repo (this
            #    is what a lemond restart would do). Pulling an unrelated model from a
            #    different repo invalidates the cache so the resolver re-runs.
            _pull(throwaway, USER_MODEL_MAIN_CHECKPOINT)

            # 4. #2300: both variants are still physically cached (one in each
            #    snapshot), so both must resolve as downloaded. Before the fix the
            #    resolver searched only the refs/main snapshot, so the variant not
            #    covered by refs/main was reported missing.
            self.assertTrue(
                _downloaded(b_name),
                "#2300: variant B must remain downloaded after refs/main advances "
                "(its file is still cached, in the new snapshot)",
            )
            self.assertTrue(
                _downloaded(a_name),
                "#2300: variant A must remain downloaded after refs/main advances "
                "(its file is still cached, in the previous snapshot)",
            )
            print(
                "[OK] #2300 shared-repo variants both resolve after refs/main advance"
            )
        finally:
            _delete(a_name)
            _delete(b_name)
            _delete(throwaway)

    def test_036_lemond_restart_with_lingering_connections_succeeds(self):
        """A new lemond instance must be able to start on a port that has lingering
        client connections in FIN_WAIT / TIME_WAIT states.

        This test starts lemond, connects a client socket, shuts down the first
        lemond, and attempts to start a second lemond on the same port while the
        client socket is kept open (which creates a lingering server-side connection
        in the TCP stack). The second lemond should start successfully.
        """
        lemond_binary = _resolve_lemond_binary()
        if not lemond_binary:
            self.skipTest("lemond binary not found")

        headers = {}
        api_key = os.environ.get("LEMONADE_API_KEY")
        if api_key:
            headers["Authorization"] = f"Bearer {api_key}"

        port = _pick_free_port()
        cache_dir = tempfile.mkdtemp(prefix="lemond_lingering_")
        first_log_path = os.path.join(cache_dir, "first_lemond.log")
        second_log_path = os.path.join(cache_dir, "second_lemond.log")
        cmd = [lemond_binary, cache_dir, "--port", str(port)]

        first = None
        second = None
        client_sock = None
        try:
            # 1. Start the first lemond
            with open(first_log_path, "w", encoding="utf-8") as first_log:
                first = subprocess.Popen(
                    cmd,
                    stdout=first_log,
                    stderr=subprocess.STDOUT,
                    env=os.environ.copy(),
                )

            # Wait for it to be healthy
            deadline = time.time() + 30
            first_healthy = False
            while time.time() < deadline:
                if first.poll() is not None:
                    break
                if _lemond_health_ok(port, headers):
                    first_healthy = True
                    break
                time.sleep(1)

            self.assertTrue(first_healthy, "First lemond failed to start")

            # 2. Establish a TCP connection from a client socket and keep it open
            client_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            client_sock.connect(("127.0.0.1", port))
            client_sock.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n")

            # 3. Shutdown the first lemond
            first.terminate()
            try:
                first.wait(timeout=10)
            except subprocess.TimeoutExpired:
                first.kill()
                first.wait(timeout=10)

            # 4. Attempt to start a second lemond on the SAME port while client_sock is still active.
            # Without the fix, the second lemond would fail to start with EADDRINUSE (port already in use).
            with open(second_log_path, "w", encoding="utf-8") as second_log:
                second = subprocess.Popen(
                    cmd,
                    stdout=second_log,
                    stderr=subprocess.STDOUT,
                    env=os.environ.copy(),
                )

            # Assert that the second lemond starts and becomes healthy
            deadline = time.time() + 30
            second_healthy = False
            while time.time() < deadline:
                if second.poll() is not None:
                    break
                if _lemond_health_ok(port, headers):
                    second_healthy = True
                    break
                time.sleep(1)

            if not second_healthy:
                with open(
                    second_log_path, "r", encoding="utf-8", errors="replace"
                ) as f:
                    log = f.read()
                self.fail(
                    f"Second lemond failed to start on port {port} with lingering connection.\n"
                    f"=== second lemond log ===\n{log}"
                )

            print(
                f"[OK] Second lemond started successfully on port {port} with lingering connections"
            )

        finally:
            if client_sock:
                try:
                    client_sock.close()
                except Exception:
                    pass
            for proc in (second, first):
                if proc is not None and proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait(timeout=10)
            shutil.rmtree(cache_dir, ignore_errors=True)

    def test_050_telemetry_trust_incoming_trace_context_config(self):
        """The opt-in W3C trace-context flag round-trips and validates as boolean."""
        config_url = f"http://localhost:{PORT}/internal/config"
        set_url = f"http://localhost:{PORT}/internal/set"

        prior = (
            requests.get(config_url, timeout=TIMEOUT_DEFAULT)
            .json()
            .get("telemetry", {})
            .get("trust_incoming_trace_context", False)
        )
        try:
            # Enable, then confirm it reads back as True.
            resp = requests.post(
                set_url,
                json={"telemetry": {"trust_incoming_trace_context": True}},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code, 200, f"/internal/set failed: {resp.text}"
            )
            read_back = (
                requests.get(config_url, timeout=TIMEOUT_DEFAULT)
                .json()
                .get("telemetry", {})
                .get("trust_incoming_trace_context")
            )
            self.assertTrue(read_back)

            # A non-boolean value must be rejected by config validation.
            bad = requests.post(
                set_url,
                json={"telemetry": {"trust_incoming_trace_context": "yes"}},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                bad.status_code,
                400,
                f"expected 400 for non-boolean value, got {bad.status_code}: {bad.text}",
            )
        finally:
            requests.post(
                set_url,
                json={"telemetry": {"trust_incoming_trace_context": bool(prior)}},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_051_default_model_source_policy(self):
        """default_model_source validates and drives source-less variant lookups."""
        config_url = f"http://localhost:{PORT}/internal/config"
        set_url = f"http://localhost:{PORT}/internal/set"

        prior = (
            requests.get(config_url, timeout=TIMEOUT_DEFAULT)
            .json()
            .get("default_model_source", "huggingface")
        )
        try:
            # Ships defaulting to Hugging Face.
            self.assertIn(prior, ("huggingface", "modelscope"))

            # An unsupported registry name is rejected by config validation.
            bad = requests.post(
                set_url,
                json={"default_model_source": "nexus"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(bad.status_code, 400, bad.text)

            # Switching the policy round-trips.
            resp = requests.post(
                set_url,
                json={"default_model_source": "modelscope"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code, 200, f"/internal/set failed: {resp.text}"
            )
            read_back = (
                requests.get(config_url, timeout=TIMEOUT_DEFAULT)
                .json()
                .get("default_model_source")
            )
            self.assertEqual(read_back, "modelscope")

            # A source-less variant lookup now resolves to ModelScope: the 404
            # message names the registry the server actually contacted, proving
            # the policy drove the choice without a per-request source.
            variants = requests.get(
                f"{self.base_url}/pull/variants",
                params={"checkpoint": "lemonade/definitely-not-a-real-repo"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(variants.status_code, 404, variants.text)
            self.assertIn("ModelScope", variants.text)

            # An explicit source always overrides the configured default.
            override = requests.get(
                f"{self.base_url}/pull/variants",
                params={
                    "checkpoint": "lemonade/definitely-not-a-real-repo",
                    "source": "huggingface",
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(override.status_code, 404, override.text)
            self.assertIn("Hugging Face", override.text)

            # A provider URL is detected server-side and beats the configured
            # policy: even with the default set to ModelScope, a Hugging Face URL
            # is normalized and contacts Hugging Face.
            url_lookup = requests.get(
                f"{self.base_url}/pull/variants",
                params={
                    "checkpoint": (
                        "https://huggingface.co/lemonade/definitely-not-a-real-repo"
                    )
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(url_lookup.status_code, 404, url_lookup.text)
            self.assertIn("Hugging Face", url_lookup.text)
        finally:
            requests.post(
                set_url,
                json={"default_model_source": prior},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_052_default_source_pull_persistence(self):
        """A source-less /pull persists the configured default as the model's
        registry provenance; an explicit source is recorded verbatim."""
        config_url = f"http://localhost:{PORT}/internal/config"
        set_url = f"http://localhost:{PORT}/internal/set"

        prior = (
            requests.get(config_url, timeout=TIMEOUT_DEFAULT)
            .json()
            .get("default_model_source", "huggingface")
        )
        default_name = f"user.DefaultSource-{uuid.uuid4().hex[:8]}"
        explicit_name = f"user.ExplicitSource-{uuid.uuid4().hex[:8]}"

        def persisted_source(model_name):
            info = requests.get(
                f"{self.base_url}/models/{model_name}", timeout=TIMEOUT_DEFAULT
            ).json()
            return info.get("registry_source") or info.get("source")

        try:
            # Force the shipped default so the source-less pull resolves to a
            # registry that actually hosts the tiny test checkpoint.
            requests.post(
                set_url,
                json={"default_model_source": "huggingface"},
                timeout=TIMEOUT_DEFAULT,
            )

            # Source-less pull: persisted provenance is the configured default.
            resp = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": default_name,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertEqual(persisted_source(default_name), "huggingface")

            # Explicit source is recorded even when it matches the default.
            resp2 = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": explicit_name,
                    "checkpoint": USER_MODEL_MAIN_CHECKPOINT,
                    "recipe": "llamacpp",
                    "source": "huggingface",
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(resp2.status_code, 200, resp2.text)
            self.assertEqual(persisted_source(explicit_name), "huggingface")

            print("[OK] source-less /pull persists default_model_source provenance")
        finally:
            for name in (default_name, explicit_name):
                try:
                    requests.post(
                        f"{self.base_url}/delete",
                        json={"model_name": name},
                        timeout=TIMEOUT_DEFAULT,
                    )
                except Exception:
                    pass
            requests.post(
                set_url,
                json={"default_model_source": prior},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_053_pull_source_url_conflict_returns_400(self):
        """A provider URL that contradicts an explicit source/registry_source is
        rejected up front with 400, matching the CLI, before any download."""
        name = f"user.Conflict-{uuid.uuid4().hex[:8]}"
        try:
            resp = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": name,
                    "checkpoint": "https://huggingface.co/owner/repo",
                    "recipe": "llamacpp",
                    "source": "modelscope",
                    "stream": False,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 400, resp.text)

            resp2 = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": name,
                    "checkpoint": "https://modelscope.cn/models/owner/repo",
                    "recipe": "llamacpp",
                    "registry_source": "huggingface",
                    "stream": False,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp2.status_code, 400, resp2.text)
            print("[OK] conflicting /pull source vs provider URL returns 400")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def test_054_pull_variants_url_source_conflict_returns_400(self):
        """GET /pull/variants with a --source param that contradicts the
        detected URL registry is rejected with 400 (matching /pull and CLI)."""
        # HF URL with --source modelscope should be rejected
        resp = requests.get(
            f"{self.base_url}/pull/variants",
            params={
                "checkpoint": "https://huggingface.co/fredmagg/Phi-4-mini-instruct-GGUF",
                "source": "modelscope",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp.status_code, 400, resp.text)
        self.assertIn("checkpoint URL uses", resp.json()["error"])
        self.assertIn("but source was set to", resp.json()["error"])

        # MS URL with --source huggingface should also be rejected
        resp2 = requests.get(
            f"{self.base_url}/pull/variants",
            params={
                "checkpoint": "https://modelscope.cn/models/owner/repo",
                "source": "huggingface",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp2.status_code, 400, resp2.text)

        # An invalid source with a URL should also be rejected
        resp3 = requests.get(
            f"{self.base_url}/pull/variants",
            params={
                "checkpoint": "https://huggingface.co/owner/repo",
                "source": "nexus",
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp3.status_code, 400, resp3.text)
        print("[OK] /pull/variants rejects URL vs --source mismatches")

    def test_055_pull_invalid_source_rejected(self):
        """Invalid source values (not huggingface/modelscope/local_*) are
        rejected before URL normalization, not silently overwritten."""
        name = f"user.InvalidSrc-{uuid.uuid4().hex[:8]}"
        try:
            resp = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": name,
                    "checkpoint": "https://huggingface.co/owner/repo",
                    "recipe": "llamacpp",
                    "source": "nexus",
                    "stream": False,
                },
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 400, resp.text)
            self.assertIn("Unsupported model source", resp.json()["error"])
            print("[OK] invalid source rejected before URL normalization")
        finally:
            try:
                requests.post(
                    f"{self.base_url}/delete",
                    json={"model_name": name},
                    timeout=TIMEOUT_DEFAULT,
                )
            except Exception:
                pass

    def _check_updates_for_test_model(self, attempts=3):
        # The scan queries the registry for every downloaded model, including
        # ones earlier tests left behind, so only the test model's own result
        # is asserted; a registry error on it is retried.
        for attempt in range(attempts):
            if attempt:
                time.sleep(5)
            response = requests.post(
                f"{self.base_url}/models/check-updates",
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            result = response.json()
            if ENDPOINT_TEST_MODEL not in result.get("failed_models", {}):
                return result
        self.fail(
            f"/models/check-updates kept failing for {ENDPOINT_TEST_MODEL}: "
            f"{result['failed_models'][ENDPOINT_TEST_MODEL]}"
        )

    def test_037_model_update_check_lifecycle(self):
        """A staged stale provenance snapshot must not flag a false update.

        The processed-at-pull snapshot recorded in .lemonade_registry.json can
        name a commit whose snapshot was never materialized locally (pull keeps
        refs/main on an older snapshot when the selected artifacts are
        unchanged). The update check compares against the on-disk snapshot,
        never that recorded sha, so staging only it as stale must not report an
        "Update available". Regression for the false-positive cycle on restart.
        """
        pull_response = post_pull_with_registry_retry(
            f"{self.base_url}/pull",
            {"model_name": ENDPOINT_TEST_MODEL, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(pull_response.status_code, 200, pull_response.text)

        model_response = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(model_response.status_code, 200, model_response.text)
        model_info = model_response.json()
        checkpoint = model_info.get("checkpoint") or model_info.get(
            "checkpoints", {}
        ).get("main", "")
        self.assertTrue(checkpoint, "Test model must expose a main checkpoint")

        repo_id = checkpoint.split(":", 1)[0]
        repo_cache_dir = "models--" + repo_id.replace("/", "--")
        cache_root = self._server_hf_cache_root(repo_cache_dir)
        if cache_root is None:
            self.skipTest(
                "Cannot locate the server's Hugging Face cache from the test process"
            )

        provenance_path = os.path.join(
            cache_root, repo_cache_dir, ".lemonade_registry.json"
        )
        self.assertTrue(
            os.path.isfile(provenance_path),
            "A successful pull must write per-model registry provenance",
        )

        with open(provenance_path, "r", encoding="utf-8") as provenance_file:
            original_provenance = provenance_file.read()

        staged_provenance = json.loads(original_provenance)
        processed_models = staged_provenance.get("processed_models", {})
        self.assertIn(
            ENDPOINT_TEST_MODEL,
            processed_models,
            "Pulled model must have a processed snapshot entry",
        )
        original_snapshot = processed_models[ENDPOINT_TEST_MODEL].get("snapshot_id", "")
        self.assertTrue(original_snapshot, "Processed snapshot must not be empty")

        stale_snapshot = "0" * 40
        if stale_snapshot == original_snapshot:
            stale_snapshot = "1" * 40
        processed_models[ENDPOINT_TEST_MODEL]["snapshot_id"] = stale_snapshot

        try:
            with open(provenance_path, "w", encoding="utf-8") as provenance_file:
                json.dump(staged_provenance, provenance_file, indent=2)
                provenance_file.write("\n")

            stale_result = self._check_updates_for_test_model()
            self.assertNotIn(
                ENDPOINT_TEST_MODEL,
                stale_result.get("models", []),
                "A stale provenance snapshot must not raise a false update flag "
                "while the on-disk snapshot is unchanged",
            )

            repull_response = post_pull_with_registry_retry(
                f"{self.base_url}/pull",
                {"model_name": ENDPOINT_TEST_MODEL, "stream": False},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(repull_response.status_code, 200, repull_response.text)

            fresh_result = self._check_updates_for_test_model()
            self.assertNotIn(
                ENDPOINT_TEST_MODEL,
                fresh_result.get("models", []),
                "Re-pulling the model must clear its update report",
            )
        finally:
            # Keep the shared test cache exactly as it was before this test, even
            # when an assertion or network request fails midway through.
            with open(provenance_path, "w", encoding="utf-8") as provenance_file:
                provenance_file.write(original_provenance)

        print("[OK] /models/check-updates ignores stale provenance snapshots")

    def test_056_models_sync_internal_security_boundary(self):
        """Verify that model sync routes are exclusively administrative internal routes and public routes return 404."""
        # 1. Verify GET /internal/models/sync/status returns the status JSON
        status_url = f"http://localhost:{PORT}/internal/models/sync/status"
        resp = requests.get(status_url, timeout=TIMEOUT_DEFAULT)
        self.assertEqual(
            resp.status_code, 200, f"/internal/models/sync/status failed: {resp.text}"
        )
        status_json = resp.json()
        self.assertIn("status", status_json)
        self.assertIn("sync_id", status_json)
        self.assertIn("completed_sync_id", status_json)
        self.assertIn("checked_count", status_json)
        self.assertIn("models_updated", status_json)
        self.assertIn("terminal_error", status_json)

        # 2. Verify POST /internal/models/sync dry_run returns dry_run: true
        sync_url = f"http://localhost:{PORT}/internal/models/sync"
        resp = requests.post(
            sync_url,
            json={"dry_run": True, "models": [ENDPOINT_TEST_MODEL]},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            resp.status_code, 200, f"/internal/models/sync dry run failed: {resp.text}"
        )
        sync_json = resp.json()
        self.assertTrue(sync_json.get("dry_run"))
        self.assertIn("checked_count", sync_json)

        # 3. Verify POST /internal/models/sync async returns 202 Accepted
        resp = requests.post(
            sync_url,
            json={"async": True, "models": [ENDPOINT_TEST_MODEL]},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(
            resp.status_code,
            202,
            f"/internal/models/sync async dispatch failed: {resp.text}",
        )
        async_json = resp.json()
        self.assertTrue(async_json.get("async"))
        self.assertIn("sync_id", async_json)

        # 4. Verify querying status by sync_id
        target_sync_id = async_json.get("sync_id")
        if target_sync_id:
            resp = requests.get(
                f"{status_url}?sync_id={target_sync_id}", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(
                resp.status_code,
                200,
                f"/internal/models/sync/status?sync_id={target_sync_id} failed: {resp.text}",
            )
            sync_id_json = resp.json()
            self.assertEqual(sync_id_json.get("sync_id"), target_sync_id)

        # 5. Verify public quad-prefix route /api/v1/models/sync returns 404
        public_url = f"{self.base_url}/models/sync"
        resp = requests.post(
            public_url, json={"dry_run": True}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(
            resp.status_code,
            404,
            f"public /api/v1/models/sync should not exist, got {resp.status_code}",
        )

        # 5. Verify invalid payload types return 400 Bad Request
        resp = requests.post(
            sync_url, json={"models": "invalid_not_array"}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(
            resp.status_code,
            400,
            f"Expected 400 for non-array models, got {resp.status_code}",
        )

        resp = requests.post(sync_url, json={"models": [123]}, timeout=TIMEOUT_DEFAULT)
        self.assertEqual(
            resp.status_code,
            400,
            f"Expected 400 for non-string model item, got {resp.status_code}",
        )

        resp = requests.post(
            sync_url, json={"dry_run": "invalid_not_bool"}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(
            resp.status_code,
            400,
            f"Expected 400 for non-bool dry_run, got {resp.status_code}",
        )

        resp = requests.post(
            sync_url, json={"async": "invalid_not_bool"}, timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(
            resp.status_code,
            400,
            f"Expected 400 for non-bool async, got {resp.status_code}",
        )

        print("[OK] /internal/models/sync security boundary is secure")

    def test_057_download_rate_limit_config(self):
        """download_rate_limit is a string cap that validates and round-trips
        via /internal/set. Spawns its own lemond so it does not depend on an
        externally-managed server (unlike the shared-server assumption of
        ServerTestBase)."""
        with _running_lemond(cache_prefix="lemond_ratecfg_") as (
            proc,
            port,
            headers,
            log_path,
        ):
            self.assertTrue(
                _wait_until_healthy(proc, port, headers),
                f"lemond never became healthy on port {port} (see {log_path})",
            )

            config_url = f"http://localhost:{port}/internal/config"
            set_url = f"http://localhost:{port}/internal/set"

            # Invalid values are rejected by config validation.
            bad_changes = [
                {"download_rate_limit": "10M5"},  # malformed rate string
                {"download_rate_limit": -5},  # non-string / negative
                {"download_rate_limit": "abc"},  # invalid rate string
            ]
            for body in bad_changes:
                resp = requests.post(
                    set_url,
                    headers=headers,
                    json=body,
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(
                    resp.status_code,
                    400,
                    f"expected 400 for {body!r}, got {resp.status_code}: {resp.text}",
                )

            # A full round-trip persists in the config snapshot.
            resp = requests.post(
                set_url,
                headers=headers,
                json={"download_rate_limit": "10M"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code, 200, f"/internal/set failed: {resp.text}"
            )
            cfg = requests.get(
                config_url, headers=headers, timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(cfg["download_rate_limit"], "10M")

            # A partial update preserves unrelated keys.
            resp = requests.post(
                set_url,
                headers=headers,
                json={"download_rate_limit": "20M"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code, 200, f"/internal/set failed: {resp.text}"
            )
            cfg = requests.get(
                config_url, headers=headers, timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(cfg["download_rate_limit"], "20M")

            # Clearing the cap means runtime unlimited.
            resp = requests.post(
                set_url,
                headers=headers,
                json={"download_rate_limit": ""},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(
                resp.status_code, 200, f"/internal/set failed: {resp.text}"
            )
            cfg = requests.get(
                config_url, headers=headers, timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(cfg["download_rate_limit"], "")

            print(
                "[OK] download_rate_limit validates and round-trips via /internal/set"
            )

    def test_058_download_rate_limit_invalid_config_startup(self):
        """An invalid download_rate_limit in config.json must not crash
        lemond: the raw value is preserved in the snapshot and the server stays
        healthy (invalid caps are treated as unlimited)."""
        with _running_lemond(
            config={"download_rate_limit": "-1"},
            cache_prefix="lemond_badcfg_",
        ) as (proc, port, headers, log_path):
            if not _wait_until_healthy(proc, port, headers):
                with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                    log = f.read()
                self.fail(
                    f"lemond with invalid download_rate_limit crashed or never "
                    f"became healthy on port {port}.\n=== lemond log ===\n{log}"
                )

            cfg = requests.get(
                f"http://localhost:{port}/internal/config",
                headers=headers,
                timeout=TIMEOUT_DEFAULT,
            ).json()
            # The raw value is preserved verbatim in the config snapshot.
            self.assertEqual(cfg.get("download_rate_limit"), "-1")

            print(
                "[OK] lemond stays healthy with an invalid download_rate_limit "
                "in config.json"
            )

    def test_059_download_rate_limit_runtime_effect(self):
        """Changing download_rate_limit via /internal/set must actually apply
        the cap to HttpClient at runtime: the side-effect log line records the
        newly active byte rate, clearing it disables capping, and the last
        value is persisted to config.json."""
        with _running_lemond(
            config={"download_rate_limit": "10M"},
            cache_prefix="lemond_ratecfg_",
        ) as (proc, port, headers, log_path):
            config_path = os.path.join(os.path.dirname(log_path), "config.json")
            self.assertTrue(
                _wait_until_healthy(proc, port, headers),
                f"lemond never became healthy on port {port} (see {log_path})",
            )

            config_url = f"http://localhost:{port}/internal/config"
            set_url = f"http://localhost:{port}/internal/set"

            def _wait_for_log(needle, timeout_s=10.0):
                deadline = time.time() + timeout_s
                while time.time() < deadline:
                    with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                        if needle in f.read():
                            return True
                    time.sleep(0.2)
                return False

            cfg = requests.get(
                config_url, headers=headers, timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(cfg.get("download_rate_limit"), "10M")

            # Raising the cap takes effect immediately and is logged.
            resp = requests.post(
                set_url,
                headers=headers,
                json={"download_rate_limit": "50M"},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertTrue(
                _wait_for_log("Download rate limit enabled at 52428800 B/s"),
                "runtime cap change was not applied to HttpClient",
            )

            # Clearing the cap disables limiting at runtime too.
            resp = requests.post(
                set_url,
                headers=headers,
                json={"download_rate_limit": ""},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 200, resp.text)
            self.assertTrue(
                _wait_for_log("Download rate limit disabled"),
                "clearing the cap did not disable runtime limiting",
            )

            # The persistent channel wrote the final value; "" equals the
            # default, so the key may be pruned from disk.
            with open(config_path, "r", encoding="utf-8") as f:
                self.assertEqual(json.load(f).get("download_rate_limit", ""), "")

            cfg = requests.get(
                config_url, headers=headers, timeout=TIMEOUT_DEFAULT
            ).json()
            self.assertEqual(cfg.get("download_rate_limit"), "")

            print(
                "[OK] /internal/set applies download_rate_limit at runtime "
                "and persists it"
            )

    def test_060_docs_index(self):
        """GET /docs returns an index of the bundled documentation (#1700)."""
        response = requests.get(f"{self.base_url}/docs", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200)
        self.assertIn("application/json", response.headers.get("Content-Type", ""))

        body = response.json()
        self.assertIn("version", body)
        self.assertEqual(body["format"], "text/markdown")
        self.assertGreater(len(body["docs"]), 0)

        for entry in body["docs"]:
            for field in ("id", "title", "url", "bytes"):
                self.assertIn(field, entry)

        ids = [entry["id"] for entry in body["docs"]]
        self.assertIn("api/lemonade", ids)
        self.assertEqual(ids, sorted(ids))

    def test_061_docs_index_quad_prefix(self):
        """The index is served on all four prefixes and echoes the one used."""
        prefixes = ["/api/v0", "/api/v1", "/v0", "/v1"]
        id_sets = []
        for prefix in prefixes:
            response = requests.get(
                f"http://localhost:{PORT}{prefix}/docs", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(
                response.status_code, 200, f"{prefix}/docs did not return 200"
            )
            body = response.json()
            for entry in body["docs"]:
                self.assertEqual(
                    entry["url"],
                    f"{prefix}/docs/{entry['id']}",
                    f"{prefix}/docs returned a url for another prefix",
                )
            id_sets.append(sorted(entry["id"] for entry in body["docs"]))

        for ids in id_sets[1:]:
            self.assertEqual(ids, id_sets[0], "docs index differs between prefixes")

    def test_062_docs_pages_are_fetchable(self):
        """Every url the index advertises serves that document as markdown."""
        index = requests.get(f"{self.base_url}/docs", timeout=TIMEOUT_DEFAULT).json()

        for entry in index["docs"]:
            response = requests.get(
                f"http://localhost:{PORT}{entry['url']}", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(
                response.status_code, 200, f"{entry['url']} did not return 200"
            )
            self.assertIn("text/markdown", response.headers.get("Content-Type", ""))
            self.assertGreater(len(response.text), 0)

        lemonade = requests.get(
            f"{self.base_url}/docs/api/lemonade", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(lemonade.status_code, 200)
        self.assertIn("# Lemonade API", lemonade.text)

    def test_063_docs_page_not_found(self):
        """Unknown documents and path traversal both 404 rather than leaking files.

        Traversal is percent-encoded because HTTP clients resolve a literal ".."
        before sending, which would never reach the server's guard.
        """
        for path in (
            "/docs/api/does-not-exist",
            "/docs/%2e%2e/%2e%2e/CMakeLists.txt",
            "/docs/api/%2e%2e/%2e%2e/%2e%2e/CMakeLists.txt",
        ):
            response = requests.get(f"{self.base_url}{path}", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(response.status_code, 404, f"{path} was not rejected")

    def test_064_docs_endpoint_rejects_post(self):
        """POST /docs is not a defined route, consistent with other GET-only endpoints."""
        response = requests.post(f"{self.base_url}/docs", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 404)

    def test_065_unversioned_docs_returns_404_and_not_spa(self):
        """GET /docs and /docs/ return 404; with web-app resources present, /docs-example falls through to SPA."""
        server_origin = f"http://localhost:{PORT}"

        # 1. Unconditional /docs subtree rejection
        for path in ["/docs", "/docs/", "/docs/api/lemonade"]:
            res = requests.get(f"{server_origin}{path}", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(res.status_code, 404, f"{path} did not return 404")
            self.assertIn("application/json", res.headers.get("Content-Type", ""))
            self.assertIn("For API documentation, use /v1/docs", res.text)

        # 2. Determine web-app availability independently to test SPA fallback
        root_res = requests.get(f"{server_origin}/", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(root_res.status_code, 200)
        self.assertIn("text/html", root_res.headers.get("Content-Type", ""))
        has_web_app = (
            "window.api" in root_res.text or '<div id="root">' in root_res.text
        )

        spa_res = requests.get(f"{server_origin}/docs-example", timeout=TIMEOUT_DEFAULT)
        if has_web_app:
            self.assertEqual(
                spa_res.status_code, 200, "/docs-example failed to reach SPA fallback"
            )
            self.assertIn("text/html", spa_res.headers.get("Content-Type", ""))
        else:
            self.assertEqual(
                spa_res.status_code,
                404,
                "/docs-example returned unexpected status without web app",
            )

    def test_066_backend_bin_and_args_keys_must_name_a_real_variant(self):
        """/internal/set rejects *_bin / *_args keys that name no backend variant."""
        config_url = f"http://localhost:{PORT}/internal/config"
        set_url = f"http://localhost:{PORT}/internal/set"

        for key in ("flm_bin", "foo_args"):
            bad = requests.post(
                set_url, json={"flm": {key: "builtin"}}, timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(bad.status_code, 400, bad.text)
            self.assertIn(f"Unknown key: 'flm.{key}'", bad.text)

        config = requests.get(config_url, timeout=TIMEOUT_DEFAULT).json()
        self.assertNotIn("flm_bin", config.get("flm", {}))
        self.assertNotIn("foo_args", config.get("flm", {}))

        prior = config.get("llamacpp", {}).get("vulkan_bin", "builtin")
        resp = requests.post(
            set_url,
            json={"llamacpp": {"vulkan_bin": prior}},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(resp.status_code, 200, f"/internal/set failed: {resp.text}")

    def test_067_unknown_route_with_body_returns_404(self):
        """A request body sent to an unknown route must not reset the connection.

        On Windows a reset can hit about 1% of these, so the POST is repeated to
        catch it in one run.
        """
        url = f"{self.base_url}/route-that-does-not-exist"
        for attempt in range(300):
            resp = requests.post(url, json={"dry_run": True}, timeout=TIMEOUT_DEFAULT)
            self.assertEqual(resp.status_code, 404, f"POST attempt {attempt}")
        self.assertEqual(resp.json()["error"]["type"], "not_found")

        for method in ("PUT", "PATCH", "DELETE"):
            resp = requests.request(
                method, url, json={"dry_run": True}, timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(resp.status_code, 404, method)
            self.assertEqual(resp.json()["error"]["type"], "not_found", method)

    def test_068_unknown_route_with_content_encoding_returns_404(self):
        """An unknown route answers 404 to an encoded body without decoding it.

        The body is empty because an unread body can reset the connection on Windows.
        """
        url = f"{self.base_url}/route-that-does-not-exist"
        for encoding in ("gzip", "zstd", "identity"):
            resp = requests.post(
                url,
                data=b"",
                headers={"Content-Encoding": encoding},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(resp.status_code, 404, encoding)
            self.assertEqual(resp.json()["error"]["type"], "not_found", encoding)

    def test_069_unknown_route_closes_connection_when_body_is_left_unread(self):
        """An unknown route that leaves the body unread must close the connection.

        The body is sent only after the 404 arrives, and it is a whole request. A
        server that kept the connection open would answer it as a second request.
        httplib can apply a Range header to the 404 body, so one case sends one.
        """
        smuggled = b"GET /live HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
        auth = "".join(f"{k}: {v}\r\n" for k, v in _auth_headers().items())
        for header in (
            "Content-Encoding: gzip",
            "Content-Type: multipart/form-data; boundary=x",
            "Content-Encoding: gzip\r\nRange: bytes=10-",
        ):
            with socket.create_connection(
                ("localhost", PORT), timeout=TIMEOUT_DEFAULT
            ) as sock:
                sock.sendall(
                    (
                        "POST /route-that-does-not-exist HTTP/1.1\r\n"
                        f"Host: localhost\r\n{auth}{header}\r\n"
                        f"Content-Length: {len(smuggled)}\r\n\r\n"
                    ).encode()
                )
                data = b""
                while b"\r\n\r\n" not in data:
                    chunk = sock.recv(65536)
                    self.assertTrue(chunk, f"{header}: closed before the 404")
                    data += chunk
                head, _, rest = data.partition(b"\r\n\r\n")
                self.assertTrue(head.startswith(b"HTTP/1.1 404 "), head)
                self.assertIn(b"\r\nconnection: close", head.lower(), header)
                length = int(
                    head.lower().split(b"content-length:")[1].split(b"\r\n")[0]
                )
                while len(rest) < length:
                    chunk = sock.recv(65536)
                    self.assertTrue(chunk, f"{header}: closed during the 404 body")
                    rest += chunk
                self.assertEqual(
                    json.loads(rest[:length])["error"]["type"], "not_found"
                )
                rest = rest[length:]

                # The server has stopped reading, so this can reset the connection.
                try:
                    sock.sendall(smuggled)
                    while chunk := sock.recv(65536):
                        rest += chunk
                except OSError as e:
                    # macOS can fail send() with EPROTOTYPE while the socket closes.
                    if (
                        not isinstance(e, ConnectionError)
                        and e.errno != errno.EPROTOTYPE
                    ):
                        raise
                self.assertEqual(rest, b"", header)


if __name__ == "__main__":
    run_server_tests(EndpointTests, "ENDPOINT TESTS")
