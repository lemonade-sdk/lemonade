"""
Ollama API compatibility tests for Lemonade Server.

Tests the Ollama translation layer that allows Ollama clients to interact
with Lemonade's inference backends.

Usage:
    python test_ollama.py
    python test_ollama.py --cli-binary /path/to/lemonade
"""

import base64
import json
import platform
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import requests

try:
    import ollama as ollama_lib
except ImportError:
    ollama_lib = None

from utils.server_base import (
    REGISTRY_THROTTLE_RETRY_SECONDS,
    ServerTestBase,
    _auth_headers,
    get_model_options,
    is_registry_throttle_message,
    model_recipe_options,
    pull_model_with_retry,
    run_server_tests,
    take_registry_throttle_delay,
    unload_all_models,
)
from utils.test_models import (
    PORT,
    DELETE_TEST_MODEL,
    ENDPOINT_TEST_MODEL,
    TOOL_CALLING_MODEL,
    VISION_MODEL,
    SD_MODEL,
    ESRGAN_MODEL,
    SAMPLE_TOOL,
    TIMEOUT_MODEL_OPERATION,
    TIMEOUT_DEFAULT,
    USER_MODEL_MAIN_CHECKPOINT,
)

OLLAMA_BASE_URL = f"http://localhost:{PORT}"
TOOL_CALLING_LLAMA_ARGS = "--reasoning-format none"
JSON_SCHEMA_FORMAT = {
    "type": "object",
    "properties": {"colour": {"type": "string", "maxLength": 32}},
    "required": ["colour"],
}

# Context the backend-error tests pin the model to so their prompt overflows it.
OVERFLOW_CTX_SIZE = 2048

# Read from the registry only by the tests that reject them, so they are never downloaded.
EMBEDDING_MODEL = "nomic-embed-text-v1-GGUF"
CLASSIFICATION_MODEL = "Laya-GGUF"


class OllamaTests(ServerTestBase):
    """Tests for Ollama-compatible API endpoints."""

    # Pin sd-cpp to CPU for this no-GPU API compatibility suite.
    additional_server_args = ["--sdcpp", "cpu"]

    _model_pulled = False
    _tool_calling_model_pulled = False

    @classmethod
    def setUpClass(cls):
        """Set up class - verify server is running."""
        super().setUpClass()

    def _dump_server_diagnostics(self, context):
        """Print server state to make rare CI timeouts actionable."""
        print(f"[DIAG] Server diagnostics after {context}")
        for url in (
            f"{self.base_url}/health",
            f"{OLLAMA_BASE_URL}/api/ps",
            f"{OLLAMA_BASE_URL}/live",
        ):
            try:
                response = requests.get(url, timeout=TIMEOUT_DEFAULT)
                print(
                    f"[DIAG] GET {url} -> {response.status_code}: "
                    f"{response.text[:1200]}"
                )
            except requests.RequestException as exc:
                print(f"[DIAG] GET {url} failed: {exc}")

    def get_ollama_client(self):
        """Get an Ollama client pointed at the test server."""
        if ollama_lib is None:
            self.skipTest("ollama package not installed")
        return ollama_lib.Client(host=OLLAMA_BASE_URL)

    def ensure_model_pulled(self):
        """Ensure the test model is downloaded."""
        if not OllamaTests._model_pulled:
            pull_model_with_retry(ENDPOINT_TEST_MODEL)
            OllamaTests._model_pulled = True

    def ensure_tool_calling_model_pulled(self):
        """Ensure the tool-calling model is downloaded."""
        if not OllamaTests._tool_calling_model_pulled:
            pull_model_with_retry(TOOL_CALLING_MODEL)
            OllamaTests._tool_calling_model_pulled = True

    # ========================================================================
    # Basic endpoint tests (no model required)
    # ========================================================================

    def test_001_version(self):
        """Test /api/version returns a version string."""
        response = requests.get(
            f"{OLLAMA_BASE_URL}/api/version",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("version", data)
        self.assertEqual(data["version"], "0.16.1")

    def test_002_root_endpoint(self):
        """Test / is reachable (serves the web app UI)."""
        response = requests.get(
            f"{OLLAMA_BASE_URL}/",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)

    def test_003_tags(self):
        """Test /api/tags returns model list."""
        self.ensure_model_pulled()
        response = requests.get(
            f"{OLLAMA_BASE_URL}/api/tags",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("models", data)
        self.assertIsInstance(data["models"], list)

        # Each model should have expected Ollama fields
        if len(data["models"]) > 0:
            model = data["models"][0]
            self.assertIn("name", model)
            self.assertIn("model", model)
            self.assertIn("size", model)
            self.assertIn("details", model)
            self.assertIn("digest", model)

    def test_003b_tags_details_context_length(self):
        """Test /api/tags details carry the same context_length the options endpoint reports."""
        self.ensure_model_pulled()

        options = get_model_options(ENDPOINT_TEST_MODEL)
        expected_ctx = options["resolved_ctx_size"]
        if expected_ctx <= 0:
            effective_ctx = options["effective"].get("ctx_size", 0)
            expected_ctx = effective_ctx if effective_ctx > 0 else None
        self.assertIsNotNone(
            expected_ctx,
            f"{ENDPOINT_TEST_MODEL} has no resolvable context size to check",
        )

        response = requests.get(
            f"{OLLAMA_BASE_URL}/api/tags",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        models = response.json().get("models", [])
        entry = next(
            (m for m in models if m["name"] == f"{ENDPOINT_TEST_MODEL}:latest"), None
        )
        self.assertIsNotNone(entry, f"{ENDPOINT_TEST_MODEL} missing from /api/tags")
        self.assertIn("context_length", entry["details"])
        self.assertGreater(entry["details"]["context_length"], 0)
        # A configured ctx_size must surface verbatim; the auto-tuned estimate is
        # only a lower bound, so it may come back larger.
        if options["effective"].get("ctx_size", -1) > 0:
            self.assertEqual(
                entry["details"]["context_length"],
                options["effective"]["ctx_size"],
                "configured ctx_size must match /api/tags details.context_length",
            )
        else:
            self.assertGreaterEqual(entry["details"]["context_length"], expected_ctx)

        self._assert_loaded_context_precedence()

    def _assert_loaded_context_precedence(self):
        """A loaded model reports its own ctx_size across the Ollama endpoints.

        Loads the test model with a ctx_size distinct from its configured one
        and requires /api/tags, /api/ps and /api/show to all report the loaded
        value, which is what the running backend was started with."""
        loaded_ctx = 4096
        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=loaded_ctx):
            load = requests.post(
                f"{OLLAMA_BASE_URL}/api/chat",
                json={
                    "model": ENDPOINT_TEST_MODEL,
                    "messages": [{"role": "user", "content": "Hi"}],
                    "stream": False,
                    "options": {"num_predict": 1},
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(load.status_code, 200, load.text)

            tags = requests.get(f"{OLLAMA_BASE_URL}/api/tags", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(tags.status_code, 200)
            tags_entry = next(
                (
                    m
                    for m in tags.json().get("models", [])
                    if m["name"] == f"{ENDPOINT_TEST_MODEL}:latest"
                ),
                None,
            )
            self.assertIsNotNone(
                tags_entry, f"{ENDPOINT_TEST_MODEL} missing from /api/tags"
            )
            self.assertEqual(
                tags_entry["details"]["context_length"],
                loaded_ctx,
                "a loaded model must report its loaded ctx_size in /api/tags",
            )

            ps = requests.get(f"{OLLAMA_BASE_URL}/api/ps", timeout=TIMEOUT_DEFAULT)
            self.assertEqual(ps.status_code, 200)
            ps_entry = next(
                (
                    m
                    for m in ps.json().get("models", [])
                    if m["name"] == f"{ENDPOINT_TEST_MODEL}:latest"
                ),
                None,
            )
            self.assertIsNotNone(
                ps_entry, f"{ENDPOINT_TEST_MODEL} missing from /api/ps while loaded"
            )
            self.assertEqual(
                ps_entry["details"]["context_length"],
                loaded_ctx,
                "a loaded model must report its loaded ctx_size in /api/ps",
            )

            show = requests.post(
                f"{OLLAMA_BASE_URL}/api/show",
                json={"name": ENDPOINT_TEST_MODEL},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(show.status_code, 200)
            show_data = show.json()
            self.assertEqual(
                int(show_data["parameters"].split()[1]),
                loaded_ctx,
                "a loaded model must report its loaded ctx_size in /api/show",
            )
            self.assertEqual(
                show_data["details"]["context_length"],
                loaded_ctx,
                "a loaded model must report its loaded ctx_size in /api/show details",
            )

    def test_004_show(self):
        """Test /api/show returns model info."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json={"name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("details", data)
        self.assertIn("modelfile", data)
        self.assertIn("model_info", data)
        self.assertIn("capabilities", data)
        self.assertIn("completion", data["capabilities"])
        self.assertIn("num_ctx", data["parameters"])
        self.assertIn("llamacpp.context_length", data["model_info"])

    def test_004b_show_context_never_negative(self):
        """Test /api/show reports a concrete context for llama.cpp chat models.

        Ollama clients read `parameters`/`model_info` and reject -1 as unknown
        (Ziva.sh: "no known context window"), so the value must never be -1
        even when Lemonade sizes the context automatically."""
        self.ensure_model_pulled()

        options = get_model_options(ENDPOINT_TEST_MODEL)
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json={"name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()

        num_ctx = int(data["parameters"].split()[1])
        self.assertGreater(
            num_ctx,
            0,
            f"/api/show parameters reported a non-positive num_ctx: {data['parameters']}",
        )
        self.assertGreater(data["model_info"]["llamacpp.context_length"], 0)

        # A llama.cpp chat model must carry the details field too, and all
        # three context fields must agree.
        self.assertIn("context_length", data["details"])
        self.assertEqual(num_ctx, data["details"]["context_length"])
        self.assertEqual(num_ctx, data["model_info"]["llamacpp.context_length"])

        # The reported context must be consistent with the options endpoint.
        effective_ctx = options["effective"].get("ctx_size", -1)
        if effective_ctx > 0:
            self.assertEqual(num_ctx, effective_ctx)
        else:
            self.assertGreaterEqual(num_ctx, options["resolved_ctx_size"])

    def test_005_show_not_found(self):
        """Test /api/show returns 404 for non-existent model."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json={"name": "nonexistent-model-xyz"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 404)

    def test_005a_show_resolves_alias(self):
        """Test /api/show describes an alias's target, and pull and delete refuse the alias."""
        alias_name = "test-ollama-show-alias"
        target = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json={"name": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(target.status_code, 200, target.text)

        add = requests.post(
            f"{self.internal_url}/aliases",
            headers=_auth_headers(),
            json={"alias": alias_name, "target": ENDPOINT_TEST_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(add.status_code, 200, add.text)

        try:
            for name in (alias_name, f"{alias_name}:latest"):
                with self.subTest(name=name):
                    response = requests.post(
                        f"{OLLAMA_BASE_URL}/api/show",
                        json={"name": name},
                        timeout=TIMEOUT_DEFAULT,
                    )
                    self.assertEqual(response.status_code, 200, response.text)
                    self.assertEqual(response.json(), target.json())

            # Resolving an alias here would download or delete its target's files.
            pull = requests.post(
                f"{OLLAMA_BASE_URL}/api/pull",
                json={"model": alias_name, "stream": False},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(pull.status_code, 404, pull.text)
            delete = requests.delete(
                f"{OLLAMA_BASE_URL}/api/delete",
                json={"model": alias_name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(delete.status_code, 404, delete.text)
        finally:
            requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(alias_name)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )

    def test_005b_pull_and_delete_refuse_a_latest_alias(self):
        """Test an alias named "<model>:latest" is refused, not pulled or deleted as <model>."""
        self.ensure_model_pulled()
        alias_name = f"{ENDPOINT_TEST_MODEL}:latest"
        add = requests.post(
            f"{self.internal_url}/aliases",
            headers=_auth_headers(),
            json={"alias": alias_name, "target": TOOL_CALLING_MODEL},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(add.status_code, 200, add.text)

        try:
            pull = requests.post(
                f"{OLLAMA_BASE_URL}/api/pull",
                json={"model": alias_name, "stream": False},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(pull.status_code, 404, pull.text)
            delete = requests.delete(
                f"{OLLAMA_BASE_URL}/api/delete",
                json={"model": alias_name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(delete.status_code, 404, delete.text)
        finally:
            requests.delete(
                f"{self.internal_url}/aliases/{requests.utils.quote(alias_name)}",
                headers=_auth_headers(),
                timeout=TIMEOUT_DEFAULT,
            )

        model = requests.get(
            f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}", timeout=TIMEOUT_DEFAULT
        )
        self.assertEqual(model.status_code, 200, model.text)
        self.assertTrue(
            model.json()["downloaded"], f"{ENDPOINT_TEST_MODEL} was deleted"
        )

    def test_005c_delete_a_registered_latest_name(self):
        """Test /api/delete of a registered "<model>:latest" deletes that model, not <model>."""
        self.ensure_model_pulled()
        latest_name = f"{ENDPOINT_TEST_MODEL}:latest"
        try:
            # The registration is saved before the download, so a failed download
            # still leaves it behind for the cleanup below.
            register = requests.post(
                f"{self.base_url}/pull",
                json={
                    "model_name": f"user.{latest_name}",
                    "checkpoint": "nomic-ai/nomic-embed-text-v1-GGUF:Q4_K_S",
                    "recipe": "llamacpp",
                    "embedding": True,
                    "stream": False,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(register.status_code, 200, register.text)

            delete = requests.delete(
                f"{OLLAMA_BASE_URL}/api/delete",
                json={"model": latest_name},
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(delete.status_code, 200, delete.text)

            model = requests.get(
                f"{self.base_url}/models/{ENDPOINT_TEST_MODEL}",
                timeout=TIMEOUT_DEFAULT,
            )
            self.assertEqual(model.status_code, 200, model.text)
            self.assertTrue(
                model.json()["downloaded"], f"{ENDPOINT_TEST_MODEL} was deleted"
            )

            latest = requests.get(
                f"{self.base_url}/models/{requests.utils.quote(f'user.{latest_name}')}",
                timeout=TIMEOUT_DEFAULT,
            )
            if latest.status_code != 404:
                self.assertEqual(latest.status_code, 200, latest.text)
                self.assertIs(
                    latest.json()["downloaded"],
                    False,
                    f"user.{latest_name} was not deleted",
                )
        finally:
            requests.post(
                f"{self.base_url}/delete",
                json={"model_name": f"user.{latest_name}"},
                timeout=TIMEOUT_DEFAULT,
            )

    def test_006_ps(self):
        """Test /api/ps returns running models with correct Ollama format."""
        self.ensure_model_pulled()

        # Load a model first so /api/ps has something to return
        requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "Hi"}],
                "stream": False,
                "options": {"num_predict": 1},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        response = requests.get(
            f"{OLLAMA_BASE_URL}/api/ps",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("models", data)
        self.assertIsInstance(data["models"], list)

        # Should have at least one loaded model
        self.assertGreater(
            len(data["models"]), 0, "Expected at least one running model"
        )

        model = data["models"][0]
        # Verify required Ollama fields
        self.assertIn("name", model)
        self.assertIn("model", model)
        self.assertIn("expires_at", model)
        self.assertIn("size_vram", model)
        self.assertIn("details", model)

        # Model name must not be empty (regression: was ":latest" due to field mismatch)
        self.assertTrue(
            model["name"].replace(":latest", "") != "",
            f"Model name should not be empty, got: {model['name']}",
        )
        self.assertTrue(
            model["name"].endswith(":latest"),
            f"Model name should end with ':latest', got: {model['name']}",
        )

    def test_007b_ps_details_context_length(self):
        """Test /api/ps details carry context_length for a loaded model."""
        self.ensure_model_pulled()

        # Load a model first so /api/ps has something to return.
        load = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "Hi"}],
                "stream": False,
                "options": {"num_predict": 1},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(load.status_code, 200, load.text)

        response = requests.get(
            f"{OLLAMA_BASE_URL}/api/ps",
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        models = response.json().get("models", [])
        entry = next(
            (m for m in models if m["name"] == f"{ENDPOINT_TEST_MODEL}:latest"), None
        )
        self.assertIsNotNone(
            entry,
            f"{ENDPOINT_TEST_MODEL} should be listed in /api/ps after loading, "
            f"got: {[m.get('name') for m in models]}",
        )
        self.assertIn("context_length", entry["details"])
        self.assertGreater(entry["details"]["context_length"], 0)

    def test_008_pull_streaming_progress(self):
        """Test /api/pull streams NDJSON progress with digest field."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/pull",
            json={"name": ENDPOINT_TEST_MODEL, "stream": True},
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        chunks = []
        for line in response.iter_lines():
            if line:
                chunk = json.loads(line.decode("utf-8"))
                chunks.append(chunk)

        self.assertGreater(len(chunks), 0, "Expected at least one progress chunk")

        # First chunk should be "pulling manifest"
        self.assertEqual(chunks[0]["status"], "pulling manifest")

        # Last chunk should be "success"
        self.assertEqual(chunks[-1]["status"], "success")

        # Any downloading chunk must have digest, completed, and total fields
        download_chunks = [c for c in chunks if "completed" in c]
        for chunk in download_chunks:
            self.assertIn(
                "digest", chunk, "Download progress must include 'digest' field"
            )
            self.assertIn("total", chunk)
            self.assertIn("completed", chunk)

    def test_008_unload_via_generate(self):
        """Test model unload via /api/generate with keep_alive=0 (Ollama convention)."""
        self.ensure_model_pulled()

        # Load the model first
        requests.post(
            f"{OLLAMA_BASE_URL}/api/generate",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "prompt": "Hi",
                "stream": False,
                "options": {"num_predict": 1},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )

        # Verify model is loaded
        ps_response = requests.get(f"{OLLAMA_BASE_URL}/api/ps", timeout=TIMEOUT_DEFAULT)
        loaded_names = [m["name"] for m in ps_response.json()["models"]]
        self.assertTrue(
            any(ENDPOINT_TEST_MODEL in n for n in loaded_names),
            "Model should be loaded before unload test",
        )

        # Unload via empty prompt + keep_alive=0
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/generate",
            json={"model": ENDPOINT_TEST_MODEL, "prompt": "", "keep_alive": 0},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertTrue(data["done"])
        self.assertEqual(data["done_reason"], "unload")

        # Verify model is no longer loaded
        ps_response = requests.get(f"{OLLAMA_BASE_URL}/api/ps", timeout=TIMEOUT_DEFAULT)
        loaded_names = [m["name"] for m in ps_response.json()["models"]]
        self.assertFalse(
            any(ENDPOINT_TEST_MODEL in n for n in loaded_names),
            "Model should be unloaded after keep_alive=0",
        )

    # ========================================================================
    # Chat completion tests
    # ========================================================================

    def test_009_chat_non_streaming(self):
        """Test /api/chat non-streaming."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "Say hello"}],
                "stream": False,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("message", data)
        self.assertIn("content", data["message"])
        self.assertEqual(data["message"]["role"], "assistant")
        self.assertTrue(data["done"])
        self.assertEqual(data["model"], ENDPOINT_TEST_MODEL)

    def test_010_chat_streaming(self):
        """Test /api/chat streaming returns NDJSON."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "Say hello"}],
                "stream": True,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        chunks = []
        for line in response.iter_lines():
            if line:
                chunk = json.loads(line.decode("utf-8"))
                chunks.append(chunk)
                self.assertIn("model", chunk)

        # Should have at least one chunk and a final done=true chunk
        self.assertGreater(len(chunks), 0)
        last_chunk = chunks[-1]
        self.assertTrue(last_chunk.get("done", False))

    def test_010_chat_streaming_with_tools_returns_complete_tool_call(self):
        """Test /api/chat streaming with tools returns complete Ollama tool calls."""
        # This test uses the larger native tool-calling model. On macOS CI the
        # preceding tests can leave the tiny endpoint model resident, and relying
        # on implicit unload/load inside the streaming request has caused the
        # request to hang until the 500s HTTP timeout. Make the heavy model
        # transition explicit so failures are attributed to pull/load/chat.
        response = unload_all_models()
        self.assertIn(response.status_code, (200, 404), response.text)

        try:
            self.ensure_tool_calling_model_pulled()

            response = requests.post(
                f"{self.base_url}/load",
                json={
                    "model_name": TOOL_CALLING_MODEL,
                    "ctx_size": 4096,
                    # Keep this CI test deterministic without adding Ollama API
                    # behavior: disable reasoning at llama-server load time.
                    "llamacpp_args": TOOL_CALLING_LLAMA_ARGS,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200)

            try:
                response = requests.post(
                    f"{OLLAMA_BASE_URL}/api/chat",
                    json={
                        "model": TOOL_CALLING_MODEL,
                        "messages": [
                            {
                                "role": "user",
                                "content": (
                                    "Call the calculator_calculate tool exactly once "
                                    "with expression set to 1+1. Do not answer in text."
                                ),
                            }
                        ],
                        "tools": [SAMPLE_TOOL],
                        "stream": True,
                        "options": {
                            "num_predict": 64,
                            "temperature": 0,
                            "top_p": 1,
                            "seed": 42,
                        },
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                    stream=True,
                )
                self.assertEqual(response.status_code, 200)

                chunks = [
                    json.loads(line.decode("utf-8"))
                    for line in response.iter_lines()
                    if line
                ]
            except requests.exceptions.RequestException as exc:
                self._dump_server_diagnostics("Ollama streaming tool-calling timeout")
                self.fail(
                    "Ollama streaming tool-calling request failed after "
                    f"{TIMEOUT_MODEL_OPERATION}s timeout budget: {exc}"
                )
            self.assertGreater(len(chunks), 0)

            tool_chunks = [
                chunk for chunk in chunks if chunk.get("message", {}).get("tool_calls")
            ]
            self.assertGreater(len(tool_chunks), 0, "Expected a tool call chunk")

            tool_call = tool_chunks[0]["message"]["tool_calls"][0]
            self.assertIn("id", tool_call)
            self.assertEqual(
                tool_call["function"]["name"], SAMPLE_TOOL["function"]["name"]
            )
            self.assertIsInstance(tool_call["function"]["arguments"], dict)
            self.assertIn("expression", tool_call["function"]["arguments"])
            self.assertTrue(chunks[-1].get("done", False))
            self.assertEqual(chunks[-1].get("done_reason"), "tool_calls")
        finally:
            try:
                response = unload_all_models()
                if response.status_code not in (200, 404):
                    print(
                        "Warning: cleanup unload_all_models returned "
                        f"{response.status_code}: {response.text}"
                    )
            except Exception as exc:  # noqa: BLE001 - best-effort cleanup
                print(f"Warning: cleanup unload_all_models failed: {exc}")

    def test_011_chat_missing_model(self):
        """Test /api/chat returns 400 when model is missing."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "messages": [{"role": "user", "content": "hello"}],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 400)

    def test_012_chat_not_found_model(self):
        """Test /api/chat returns 404 for non-existent model."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": "nonexistent-model-xyz",
                "messages": [{"role": "user", "content": "hello"}],
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 404)

    def test_012a_generate_not_found_model(self):
        """Test /api/generate returns 404 for non-existent model."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/generate",
            json={
                "model": "nonexistent-model-xyz",
                "prompt": "hello",
                "stream": False,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 404)

    def test_013_chat_with_latest_suffix(self):
        """Test /api/chat strips :latest suffix from model name."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": f"{ENDPOINT_TEST_MODEL}:latest",
                "messages": [{"role": "user", "content": "Say hello"}],
                "stream": False,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertTrue(data["done"])

    # ========================================================================
    # Generate (completion) tests
    # ========================================================================

    def test_014_generate_non_streaming(self):
        """Test /api/generate non-streaming."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/generate",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "prompt": "Hello, how are you?",
                "stream": False,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("response", data)
        self.assertTrue(data["done"])
        self.assertEqual(data["model"], ENDPOINT_TEST_MODEL)

    def test_014a_generate_applies_system(self):
        """Test /api/generate sends `system` to the model."""
        self.ensure_model_pulled()

        # Any system prompt moves the request onto the chat path, which adds template
        # tokens on its own, so compare two system prompts rather than none against one.
        def prompt_tokens(system):
            response = requests.post(
                f"{OLLAMA_BASE_URL}/api/generate",
                json={
                    "model": ENDPOINT_TEST_MODEL,
                    "prompt": "Hello, how are you?",
                    "system": system,
                    "stream": False,
                    "options": {"num_predict": 5},
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            return response.json()["prompt_eval_count"]

        short_system = prompt_tokens("Be brief.")
        long_system = prompt_tokens(
            "You are a pirate. Answer every question like a pirate would, with plenty "
            "of nautical slang, and end every answer by naming your ship."
        )
        self.assertGreater(long_system, short_system)

    def test_014b_generate_applies_format_schema(self):
        """Test /api/generate constrains the reply to a `format` JSON schema."""
        self.ensure_model_pulled()
        for stream in (False, True):
            response = requests.post(
                f"{OLLAMA_BASE_URL}/api/generate",
                json={
                    "model": ENDPOINT_TEST_MODEL,
                    "prompt": "Name a colour.",
                    "stream": stream,
                    "format": JSON_SCHEMA_FORMAT,
                    "options": {"num_predict": 200},
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            lines = [json.loads(line) for line in response.text.splitlines() if line]
            text = "".join(line.get("response", "") for line in lines)
            self.assertIsInstance(json.loads(text).get("colour"), str, text)

    def test_014c_chat_applies_format_schema(self):
        """Test /api/chat constrains the reply to a `format` JSON schema."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "messages": [{"role": "user", "content": "Name a colour."}],
                "stream": False,
                "format": JSON_SCHEMA_FORMAT,
                "options": {"num_predict": 200},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        content = response.json()["message"]["content"]
        self.assertIsInstance(json.loads(content).get("colour"), str, content)

    def test_015_generate_streaming(self):
        """Test /api/generate streaming returns NDJSON."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/generate",
            json={
                "model": ENDPOINT_TEST_MODEL,
                "prompt": "Hello",
                "stream": True,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        chunks = []
        for line in response.iter_lines():
            if line:
                chunk = json.loads(line.decode("utf-8"))
                chunks.append(chunk)
                self.assertIn("model", chunk)

        self.assertGreater(len(chunks), 0)
        last_chunk = chunks[-1]
        self.assertTrue(last_chunk.get("done", False))

    def test_015a_auto_load_forwards_only_ctx_size(self):
        """Regression: Ollama auto-load must forward only ctx_size to recipe_options.

        Request-scoped fields (temperature, top_p, num_predict, etc.) must not leak
        into persistent model-load settings."""
        self.ensure_model_pulled()

        response = unload_all_models()
        self.assertIn(response.status_code, (200, 404), response.text)

        try:
            custom_ctx_size = 8192
            response = requests.post(
                f"{OLLAMA_BASE_URL}/api/chat",
                json={
                    "model": ENDPOINT_TEST_MODEL,
                    "messages": [{"role": "user", "content": "Hi"}],
                    "stream": False,
                    "options": {
                        "num_ctx": custom_ctx_size,
                        "num_predict": 10,
                        "temperature": 0.7,
                        "top_p": 0.9,
                        "pinned": True,
                        "llamacpp_args": "--foo-bar",
                        "auto_evict": True,
                        "evict_idle_timeout": 1,
                    },
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)

            # Verify ctx_size was applied and request-scoped options did not leak
            # by inspecting the runtime recipe_options from /health.
            health_response = requests.get(
                f"{self.base_url}/health", timeout=TIMEOUT_DEFAULT
            )
            self.assertEqual(health_response.status_code, 200)
            loaded_model = None
            for m in health_response.json().get("all_models_loaded", []):
                if m["model_name"] == ENDPOINT_TEST_MODEL:
                    loaded_model = m
                    break
            self.assertIsNotNone(
                loaded_model,
                f"{ENDPOINT_TEST_MODEL} should be loaded after auto-load",
            )
            recipe_options = loaded_model.get("recipe_options", {})
            self.assertEqual(
                recipe_options.get("ctx_size"),
                custom_ctx_size,
                "ctx_size should be present in recipe_options",
            )
            for field in (
                "temperature",
                "top_p",
                "num_predict",
                "pinned",
                "auto_evict",
                "evict_idle_timeout",
            ):
                self.assertNotIn(
                    field,
                    recipe_options,
                    f"Request-scoped field '{field}' must not leak into recipe_options",
                )

            effective_llamacpp_args = recipe_options.get("llamacpp_args", "")
            self.assertIsInstance(effective_llamacpp_args, str)
            self.assertNotIn(
                "--foo-bar",
                effective_llamacpp_args,
                "Ollama request llamacpp_args must not leak into recipe_options",
            )
        finally:
            unload_all_models()

    # ========================================================================
    # 501 stubs
    # ========================================================================

    def test_016_create_returns_501(self):
        """Test /api/create returns 501."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/create",
            json={"name": "test"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 501)

    def test_017_copy_returns_501(self):
        """Test /api/copy returns 501."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/copy",
            json={"source": "a", "destination": "b"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 501)

    def test_018_push_returns_501(self):
        """Test /api/push returns 501."""
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/push",
            json={"name": "test"},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 501)

    # ========================================================================
    # Ollama Python library tests (if available)
    # ========================================================================

    def test_019_ollama_lib_list(self):
        """Test ollama.list() via Python library."""
        client = self.get_ollama_client()
        self.ensure_model_pulled()
        result = client.list()
        self.assertIsNotNone(result)

    def test_020_ollama_lib_chat(self):
        """Test ollama.chat() via Python library."""
        client = self.get_ollama_client()
        self.ensure_model_pulled()
        result = client.chat(
            model=ENDPOINT_TEST_MODEL,
            messages=[{"role": "user", "content": "Say hello in 5 words"}],
            options={"num_predict": 10},
        )
        self.assertIsNotNone(result)
        self.assertIn("message", result)
        self.assertIn("content", result["message"])

    # ========================================================================
    # Image input/output tests
    # ========================================================================

    def test_021_chat_with_image_input(self):
        """Test /api/chat with image input (vision) using a vision model."""
        if sys.platform == "darwin":
            self.skipTest("Vision model not supported on macOS")
        pull_model_with_retry(VISION_MODEL)

        # 10x10 red PNG to avoid backend assertions on tiny images.
        png_b64 = (
            "iVBORw0KGgoAAAANSUhEUgAAAAoAAAAKCAYAAACNMs+9AAAAFElEQVR42mP4"
            "z8DwnxjMMKqQvgoBksPHOXvuG4oAAAAASUVORK5CYII="
        )

        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/chat",
            json={
                "model": VISION_MODEL,
                "messages": [
                    {
                        "role": "user",
                        "content": "What is in this image?",
                        "images": [png_b64],
                    }
                ],
                "stream": False,
                "options": {"num_predict": 10},
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)
        data = response.json()
        self.assertIn("message", data)
        self.assertIn("content", data["message"])

    def test_021a_generate_with_image_input(self):
        """Test /api/generate passes `images` to a vision model, in both stream modes."""
        if sys.platform == "darwin":
            self.skipTest("Vision model not supported on macOS")
        pull_model_with_retry(VISION_MODEL)

        # 10x10 red PNG to avoid backend assertions on tiny images.
        png_b64 = (
            "iVBORw0KGgoAAAANSUhEUgAAAAoAAAAKCAYAAACNMs+9AAAAFElEQVR42mP4"
            "z8DwnxjMMKqQvgoBksPHOXvuG4oAAAAASUVORK5CYII="
        )
        prompt = "What color is this image?"

        def generate(stream, images):
            response = requests.post(
                f"{OLLAMA_BASE_URL}/api/generate",
                json={
                    "model": VISION_MODEL,
                    "prompt": prompt,
                    "images": images,
                    "stream": stream,
                    "options": {"num_predict": 10},
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200, response.text)
            return [json.loads(line) for line in response.text.splitlines() if line]

        # Each image adds its tokens to the prompt only if it reaches the model.
        one_image = generate(False, [png_b64])[0]
        two_images = generate(False, [png_b64, png_b64])[0]
        self.assertGreater(one_image["eval_count"], 0, one_image)
        self.assertGreater(
            two_images["prompt_eval_count"], one_image["prompt_eval_count"]
        )

        lines = generate(True, [png_b64])
        self.assertTrue(all("error" not in line for line in lines), lines)
        self.assertTrue(
            all(isinstance(line.get("response"), str) for line in lines), lines
        )
        self.assertTrue(lines[-1]["done"], lines)

    def skip_without_sdcpp(self):
        if sys.platform == "darwin":
            self.skipTest("sd-cpp not supported on macOS")
        if sys.platform == "linux" and platform.machine() == "aarch64":
            self.skipTest("sd-cpp not supported on Linux ARM64")

    def assert_rejected_before_load(self, path, model, body, error, hint):
        """Assert path rejects model with a 400 in both stream modes, without loading it."""
        unload_all_models()
        for stream in (False, True):
            with self.subTest(path=path, model=model, stream=stream):
                response = requests.post(
                    f"{OLLAMA_BASE_URL}{path}",
                    json={"model": model, "stream": stream, **body},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 400, response.text)
                message = response.json()["error"]
                self.assertEqual(message, f'"{model}" {error}' + hint)

        ps = requests.get(f"{OLLAMA_BASE_URL}/api/ps", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(ps.status_code, 200)
        loaded_names = [m["name"] for m in ps.json()["models"]]
        self.assertFalse(
            any(n.split(":")[0] == model for n in loaded_names),
            f"{model} should not load for a rejected request: {loaded_names}",
        )

    def show_capabilities(self, model):
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json={"name": model},
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        return response.json()["capabilities"]

    def test_022_generate_image_output(self):
        """Test /api/generate with an image generation model, in both stream modes."""
        self.skip_without_sdcpp()
        pull_model_with_retry(SD_MODEL)

        # Image generation never streams: stream=true still answers one JSON object.
        for stream in (False, True):
            with self.subTest(stream=stream):
                response = requests.post(
                    f"{OLLAMA_BASE_URL}/api/generate",
                    json={
                        "model": SD_MODEL,
                        "prompt": "A red circle",
                        "stream": stream,
                        "width": 256,
                        "height": 256,
                        "steps": 2,
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(response.status_code, 200)
                data = response.json()
                self.assertIn("image", data)
                self.assertTrue(
                    len(data["image"]) > 0, "image field should not be empty"
                )
                self.assertTrue(data["done"])
                self.assertEqual(data["model"], SD_MODEL)

                # Decode base64 and verify PNG magic bytes
                image_bytes = base64.b64decode(data["image"])
                self.assertTrue(
                    image_bytes[:4] == b"\x89PNG",
                    "Decoded image should start with PNG magic bytes",
                )

    def test_022a_chat_rejects_image_model(self):
        """Test /api/chat rejects an image generation model before loading it."""
        self.skip_without_sdcpp()
        self.assert_rejected_before_load(
            "/api/chat",
            SD_MODEL,
            {"messages": [{"role": "user", "content": "A red circle"}]},
            "does not support chat",
            "; use /api/generate to generate images",
        )

    def test_022b_show_image_capability(self):
        """Test /api/show reports the image capability for an image generation model."""
        self.skip_without_sdcpp()
        capabilities = self.show_capabilities(SD_MODEL)
        self.assertIn("image", capabilities)
        self.assertNotIn("completion", capabilities)

    def test_022c_upscaler_is_not_an_image_generator(self):
        """Test an upscaling model is neither shown nor served as an image generator."""
        self.skip_without_sdcpp()
        capabilities = self.show_capabilities(ESRGAN_MODEL)
        self.assertNotIn("image", capabilities)
        self.assertNotIn("completion", capabilities)

        self.assert_rejected_before_load(
            "/api/chat",
            ESRGAN_MODEL,
            {"messages": [{"role": "user", "content": "hi"}]},
            "does not support chat",
            "",
        )
        self.assert_rejected_before_load(
            "/api/generate",
            ESRGAN_MODEL,
            {"prompt": "A red circle"},
            "does not support generate",
            "",
        )

    def test_022d_chat_rejects_embedding_model(self):
        """Test /api/chat rejects embedding and classification models before loading them."""
        for model in (EMBEDDING_MODEL, CLASSIFICATION_MODEL):
            self.assert_rejected_before_load(
                "/api/chat",
                model,
                {"messages": [{"role": "user", "content": "hi"}]},
                "does not support chat",
                "",
            )

    def test_022e_generate_rejects_embedding_model(self):
        """Test /api/generate rejects embedding and classification models before loading them."""
        for model in (EMBEDDING_MODEL, CLASSIFICATION_MODEL):
            self.assert_rejected_before_load(
                "/api/generate",
                model,
                {"prompt": "hi"},
                "does not support generate",
                "",
            )

    def test_022f_unload_non_llm_via_keep_alive(self):
        """Test keep_alive=0 still unloads a model that can neither chat nor generate."""
        for path, body in (
            ("/api/chat", {"messages": []}),
            ("/api/generate", {"prompt": ""}),
        ):
            with self.subTest(path=path):
                response = requests.post(
                    f"{OLLAMA_BASE_URL}{path}",
                    json={"model": EMBEDDING_MODEL, "keep_alive": 0, **body},
                    timeout=TIMEOUT_DEFAULT,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertEqual(response.json()["done_reason"], "unload")

    def test_022g_show_speech_decision_audio_capabilities(self):
        """Test /api/show reports speech, decision and audio the way Ollama does."""
        cases = {
            # A text-to-speech model.
            "kokoro-v1": ["speech"],
            # A plain classifier cannot answer /v1/systemone, so it is not a decision model.
            "Bert-Phishing-ONNX": [],
            # A SystemOne decision model reports nothing else, as in Ollama.
            "Laya-GGUF": ["decision"],
            # A llama.cpp chat model that hears audio.
            "Qwen2.5-Omni-3B-GGUF": ["completion", "vision", "audio"],
        }
        for model, expected in cases.items():
            with self.subTest(model=model):
                response = requests.post(
                    f"{OLLAMA_BASE_URL}/api/show",
                    json={"name": model},
                    timeout=TIMEOUT_DEFAULT,
                )
                if response.status_code == 404:
                    self.skipTest(f"{model} is not offered on this host")
                self.assertEqual(response.status_code, 200, response.text)
                self.assertEqual(response.json()["capabilities"], expected)

        capabilities = self.show_capabilities(ENDPOINT_TEST_MODEL)
        for capability in ("speech", "decision", "audio"):
            self.assertNotIn(capability, capabilities)

    def test_023_ollama_lib_chat_streaming(self):
        """Test ollama.chat() streaming via Python library."""
        client = self.get_ollama_client()
        self.ensure_model_pulled()
        stream = client.chat(
            model=ENDPOINT_TEST_MODEL,
            messages=[{"role": "user", "content": "Say hello"}],
            stream=True,
            options={"num_predict": 10},
        )
        chunks = list(stream)
        self.assertGreater(len(chunks), 0)

    # ========================================================================
    # Anthropic-compatible /v1/messages tests
    # ========================================================================

    def test_024_anthropic_messages_non_streaming(self):
        """Test Anthropic-compatible non-streaming messages endpoint."""
        self.ensure_model_pulled()

        payload = {
            "model": ENDPOINT_TEST_MODEL,
            "messages": [
                {
                    "role": "user",
                    "content": [{"type": "text", "text": "Say hello"}],
                }
            ],
            "system": [
                {
                    "type": "text",
                    "text": "You are a concise assistant.",
                }
            ],
            "max_tokens": 16,
            "stream": False,
        }

        response = requests.post(
            f"{OLLAMA_BASE_URL}/v1/messages?beta=true",
            json=payload,
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200)

        data = response.json()
        self.assertEqual(data.get("type"), "message")
        self.assertEqual(data.get("role"), "assistant")
        self.assertEqual(data.get("model"), ENDPOINT_TEST_MODEL)
        self.assertIn("content", data)
        self.assertIsInstance(data["content"], list)
        self.assertGreater(len(data["content"]), 0)
        self.assertEqual(data["content"][0].get("type"), "text")
        self.assertIn("usage", data)
        self.assertIn("input_tokens", data["usage"])
        self.assertIn("output_tokens", data["usage"])

    def test_025_anthropic_messages_streaming(self):
        """Test Anthropic-compatible streaming messages endpoint."""
        self.ensure_model_pulled()

        payload = {
            "model": ENDPOINT_TEST_MODEL,
            "messages": [
                {
                    "role": "user",
                    "content": [{"type": "text", "text": "Say hello"}],
                }
            ],
            "max_tokens": 16,
            "stream": True,
        }

        response = requests.post(
            f"{OLLAMA_BASE_URL}/v1/messages?beta=true",
            json=payload,
            timeout=TIMEOUT_MODEL_OPERATION,
            stream=True,
        )
        self.assertEqual(response.status_code, 200)

        event_types = []
        data_lines = 0
        for raw_line in response.iter_lines():
            if not raw_line:
                continue

            line = raw_line.decode("utf-8")
            if line.startswith("event: "):
                event_types.append(line[len("event: ") :])
            elif line.startswith("data: "):
                data_lines += 1
                payload_json = json.loads(line[len("data: ") :])
                self.assertIn("type", payload_json)

        self.assertGreater(data_lines, 0, "Expected at least one data event")
        self.assertIn("message_start", event_types)
        self.assertIn("content_block_start", event_types)
        self.assertIn("message_stop", event_types)

    def test_026_anthropic_messages_tool_calling(self):
        """Test Anthropic-compatible tool calling maps to tool_use blocks."""
        # This is the heaviest Ollama compatibility test in the suite. Start it
        # from an empty loaded-model state so previous endpoint/CLI tests cannot
        # leave another backend resident and turn the final inference into a CI
        # timeout instead of a deterministic assertion.
        response = unload_all_models()
        self.assertIn(response.status_code, (200, 404), response.text)

        try:
            # Use a model with native tool-calling support in its chat template;
            # the tiny test model (gemma-3) lacks tool markers so the llama.cpp
            # autoparser ignores tools even with tool_choice required.
            self.ensure_tool_calling_model_pulled()

            response = requests.post(
                f"{self.base_url}/load",
                json={
                    "model_name": TOOL_CALLING_MODEL,
                    "ctx_size": 4096,
                    # Use the same load-time llama-server configuration as the
                    # Ollama tool-call test so both heavy CI paths avoid
                    # reasoning before tool selection.
                    "llamacpp_args": TOOL_CALLING_LLAMA_ARGS,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 200)

            anthropic_tool = {
                "name": SAMPLE_TOOL["function"]["name"],
                "description": SAMPLE_TOOL["function"].get("description", ""),
                "input_schema": SAMPLE_TOOL["function"].get("parameters", {}),
            }

            payload = {
                "model": TOOL_CALLING_MODEL,
                "messages": [
                    {
                        "role": "user",
                        "content": [
                            {
                                "type": "text",
                                "text": "Run the calculator_calculate tool with expression set to 1+1",
                            }
                        ],
                    }
                ],
                "tools": [anthropic_tool],
                "tool_choice": {"type": "any"},
                "max_tokens": 64,
                "stream": False,
                "temperature": 0,
                "top_p": 1,
            }

            try:
                response = requests.post(
                    f"{OLLAMA_BASE_URL}/v1/messages?beta=true",
                    json=payload,
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
            except requests.exceptions.Timeout as exc:
                self._dump_server_diagnostics("Anthropic tool-calling timeout")
                self.fail(
                    "Anthropic tool-calling request timed out after "
                    f"{TIMEOUT_MODEL_OPERATION}s: {exc}"
                )

            self.assertEqual(response.status_code, 200)

            data = response.json()
            self.assertIn("content", data)
            tool_use_blocks = [
                b for b in data["content"] if b.get("type") == "tool_use"
            ]
            self.assertGreater(
                len(tool_use_blocks), 0, "Expected at least one tool_use block"
            )
            self.assertEqual(data.get("stop_reason"), "tool_use")
        finally:
            try:
                response = unload_all_models()
                if response.status_code not in (200, 404):
                    print(
                        "Warning: cleanup unload_all_models returned "
                        f"{response.status_code}: {response.text}"
                    )
            except Exception as exc:  # noqa: BLE001 - best-effort cleanup
                print(f"Warning: cleanup unload_all_models failed: {exc}")

    def _anthropic_overflow_payload(self, stream):
        """Build a /v1/messages payload whose prompt exceeds the model context.

        Pair this with `model_recipe_options(..., ctx_size=OVERFLOW_CTX_SIZE)`:
        the prompt only overflows against a context smaller than itself, and
        with nothing saved the model sizes itself from available memory.
        """
        # ~6 000 tokens, well above OVERFLOW_CTX_SIZE, so llama.cpp rejects the
        # request with a 400 the bridge has to relay.
        overflow_prompt = "The quick brown fox jumps over the lazy dog. " * 600

        return {
            "model": ENDPOINT_TEST_MODEL,
            "messages": [
                {
                    "role": "user",
                    "content": [{"type": "text", "text": overflow_prompt}],
                }
            ],
            "max_tokens": 16,
            "stream": stream,
        }

    def test_027_anthropic_messages_backend_error(self):
        """Test Anthropic-compatible backend errors are reported, not returned empty."""
        self.ensure_model_pulled()

        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=OVERFLOW_CTX_SIZE):
            response = requests.post(
                f"{OLLAMA_BASE_URL}/v1/messages?beta=true",
                json=self._anthropic_overflow_payload(stream=False),
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(response.status_code, 400, response.text[:500])

            data = response.json()
            self.assertEqual(data.get("type"), "error")
            self.assertEqual(data.get("error", {}).get("type"), "invalid_request_error")
            self.assertIn("context", data.get("error", {}).get("message", ""))

    def test_028_anthropic_messages_streaming_backend_error(self):
        """Test Anthropic-compatible streaming backend errors are framed as an error event."""
        self.ensure_model_pulled()

        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=OVERFLOW_CTX_SIZE):
            response = requests.post(
                f"{OLLAMA_BASE_URL}/v1/messages?beta=true",
                json=self._anthropic_overflow_payload(stream=True),
                timeout=TIMEOUT_MODEL_OPERATION,
                stream=True,
            )
            self.assertEqual(response.status_code, 200)

            event_types = []
            error_payloads = []
            for raw_line in response.iter_lines():
                if not raw_line:
                    continue

                line = raw_line.decode("utf-8")
                if line.startswith("event: "):
                    event_types.append(line[len("event: ") :])
                elif line.startswith("data: "):
                    payload_json = json.loads(line[len("data: ") :])
                    if payload_json.get("type") == "error":
                        error_payloads.append(payload_json)

            self.assertIn("error", event_types)
            self.assertNotIn("message_stop", event_types)
            self.assertEqual(len(error_payloads), 1)
            self.assertEqual(
                error_payloads[0].get("error", {}).get("type"), "invalid_request_error"
            )
            self.assertIn(
                "context", error_payloads[0].get("error", {}).get("message", "")
            )

    def test_028a_anthropic_thinking_tool_roundtrip(self):
        """Preserve reasoning and tool history through the OpenAI-wire adapter."""
        provider = "testthinking" + uuid.uuid4().hex[:8]
        upstream_id = "thinking-model"
        seen = []
        tool = {
            "id": "call_thinking",
            "type": "function",
            "function": {"name": "ping", "arguments": "{}"},
        }

        class MockProvider(BaseHTTPRequestHandler):
            def send_json(self, data):
                body = json.dumps(data).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):  # noqa: N802
                if self.path.rstrip("/").endswith("/models"):
                    self.send_json(
                        {
                            "object": "list",
                            "data": [{"id": upstream_id, "object": "model"}],
                        }
                    )
                else:
                    self.send_error(404)

            def do_POST(self):  # noqa: N802
                if "/chat/completions" not in self.path:
                    self.send_error(404)
                    return
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                seen.append(body)
                common = {"id": "cmpl-thinking", "created": 1, "model": upstream_id}
                if not body.get("stream"):
                    self.send_json(
                        {
                            **common,
                            "object": "chat.completion",
                            "choices": [
                                {
                                    "index": 0,
                                    "message": {
                                        "role": "assistant",
                                        "content": None,
                                        "reasoning_content": "Need a tool.",
                                        "tool_calls": [tool],
                                    },
                                    "finish_reason": "tool_calls",
                                }
                            ],
                            "usage": {
                                "prompt_tokens": 5,
                                "completion_tokens": 4,
                                "total_tokens": 9,
                            },
                        }
                    )
                    return
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                for delta, reason in [
                    ({"role": "assistant", "reasoning_content": "Result "}, None),
                    ({"tool_calls": []}, None),
                    ({"reasoning_content": "received."}, None),
                    ({"content": "pong"}, "stop"),
                ]:
                    chunk = {
                        **common,
                        "object": "chat.completion.chunk",
                        "choices": [
                            {
                                "index": 0,
                                "delta": delta,
                                "finish_reason": reason,
                            }
                        ],
                    }
                    self.wfile.write(b"data: " + json.dumps(chunk).encode() + b"\n\n")
                    self.wfile.flush()
                self.wfile.write(b"data: [DONE]\n\n")

            def log_message(self, *_args):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), MockProvider)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()

        def stop_provider():
            server.shutdown()
            server.server_close()
            thread.join()

        self.addCleanup(stop_provider)
        response = requests.post(
            f"{self.base_url}/install",
            json={
                "backend": "cloud",
                "provider": provider,
                "base_url": f"http://127.0.0.1:{server.server_address[1]}/v1",
                "allow_insecure_http": True,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.addCleanup(
            requests.post,
            f"{self.base_url}/uninstall",
            json={"backend": "cloud", "provider": provider},
            timeout=TIMEOUT_DEFAULT,
        )
        response = requests.post(
            f"{self.base_url}/cloud/auth",
            json={
                "provider": provider,
                "api_key": "dummy-key",
                "allow_insecure_http": True,
            },
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.addCleanup(
            requests.delete,
            f"{self.base_url}/cloud/auth/{provider}",
            timeout=TIMEOUT_DEFAULT,
        )
        response = requests.get(f"{self.base_url}/models", timeout=TIMEOUT_DEFAULT)
        self.assertEqual(response.status_code, 200, response.text)
        models = [
            m["id"]
            for m in response.json()["data"]
            if m["id"].startswith(provider + ".")
        ]
        self.assertEqual(len(models), 1, models)
        payload = {
            "model": models[0],
            "max_tokens": 32,
            "messages": [{"role": "user", "content": "Call ping"}],
            "tools": [
                {
                    "name": "ping",
                    "description": "Ping",
                    "input_schema": {"type": "object"},
                }
            ],
            "stream": False,
        }
        url = f"{OLLAMA_BASE_URL}/v1/messages"
        response = requests.post(url, json=payload, timeout=TIMEOUT_MODEL_OPERATION)
        self.assertEqual(response.status_code, 200, response.text)
        first = response.json()
        self.assertEqual(
            [b["type"] for b in first["content"]], ["thinking", "tool_use"]
        )
        self.assertEqual(first["content"][0]["thinking"], "Need a tool.")
        self.assertEqual(first["content"][0]["signature"], "")
        self.assertEqual(first["content"][1]["id"], tool["id"])
        self.assertEqual(first["stop_reason"], "tool_use")
        payload["messages"].extend(
            [
                {"role": "assistant", "content": first["content"]},
                {
                    "role": "user",
                    "content": [
                        {
                            "type": "tool_result",
                            "tool_use_id": tool["id"],
                            "content": "pong",
                        }
                    ],
                },
            ]
        )
        payload["stream"] = True
        with requests.post(
            url, json=payload, timeout=TIMEOUT_MODEL_OPERATION, stream=True
        ) as response:
            self.assertEqual(response.status_code, 200)
            events = []
            event_name, data_lines = None, []
            for line in response.iter_lines():
                if line.startswith(b"event: "):
                    self.assertIsNone(event_name)
                    event_name = line[7:]
                elif line.startswith(b"data: "):
                    data_lines.append(line[6:])
                elif not line and (event_name is not None or data_lines):
                    self.assertIsNotNone(event_name)
                    self.assertTrue(data_lines)
                    event = json.loads(b"\n".join(data_lines))
                    self.assertEqual(event_name.decode(), event["type"])
                    events.append(event)
                    event_name, data_lines = None, []
            self.assertIsNone(event_name)
            self.assertFalse(data_lines)
        self.assertGreaterEqual(len(seen), 2)
        history = seen[-1]["messages"]
        self.assertEqual([m["role"] for m in history[-2:]], ["assistant", "tool"])
        self.assertEqual(history[-2]["reasoning_content"], "Need a tool.")
        self.assertEqual(history[-2]["tool_calls"][0]["id"], tool["id"])
        self.assertEqual(history[-1]["tool_call_id"], tool["id"])
        self.assertEqual(history[-1]["content"], "pong")
        self.assertTrue(events)
        self.assertEqual(events[0]["type"], "message_start")
        self.assertEqual(events[-1]["type"], "message_stop")
        starts = [e for e in events if e["type"] == "content_block_start"]
        self.assertEqual(
            [(e["index"], e["content_block"]["type"]) for e in starts],
            [(0, "thinking"), (1, "text")],
        )
        deltas = [e for e in events if e["type"] == "content_block_delta"]
        self.assertEqual(
            "".join(
                e["delta"]["thinking"]
                for e in deltas
                if e["delta"]["type"] == "thinking_delta"
            ),
            "Result received.",
        )
        self.assertEqual(
            "".join(
                e["delta"]["text"] for e in deltas if e["delta"]["type"] == "text_delta"
            ),
            "pong",
        )
        self.assertEqual(
            [e["index"] for e in events if e["type"] == "content_block_stop"], [0, 1]
        )
        self.assertFalse(any(e["type"] == "error" for e in events))
        self.assertFalse(any("warnings" in e for e in events))

    def assert_stream_ends_with_error(self, path):
        """Assert a streamed request whose prompt overflows the context ends with one error line.

        Ollama ends a failed stream with {"error": "<message>"} and no done line,
        and its clients raise on that line.
        """
        self.ensure_model_pulled()
        overflow_prompt = "The quick brown fox jumps over the lazy dog. " * 600
        body = {"model": ENDPOINT_TEST_MODEL, "stream": True}
        if path == "/api/chat":
            body["messages"] = [{"role": "user", "content": overflow_prompt}]
        else:
            body["prompt"] = overflow_prompt

        with model_recipe_options(ENDPOINT_TEST_MODEL, ctx_size=OVERFLOW_CTX_SIZE):
            response = requests.post(
                f"{OLLAMA_BASE_URL}{path}",
                json=body,
                timeout=TIMEOUT_MODEL_OPERATION,
                stream=True,
            )
            self.assertEqual(response.status_code, 200)
            lines = [json.loads(raw) for raw in response.iter_lines() if raw]

            self.assertTrue(lines, "the stream should not be empty")
            self.assertEqual(set(lines[-1]), {"error"}, lines)
            self.assertIsInstance(lines[-1]["error"], str)
            self.assertIn("context", lines[-1]["error"])
            self.assertEqual(sum("error" in line for line in lines), 1, lines)
            self.assertFalse(any(line.get("done") for line in lines), lines)

            if ollama_lib is not None:
                client = self.get_ollama_client()
                with self.assertRaises(ollama_lib.ResponseError) as raised:
                    if path == "/api/chat":
                        list(
                            client.chat(
                                model=ENDPOINT_TEST_MODEL,
                                messages=body["messages"],
                                stream=True,
                            )
                        )
                    else:
                        list(
                            client.generate(
                                model=ENDPOINT_TEST_MODEL,
                                prompt=overflow_prompt,
                                stream=True,
                            )
                        )
                self.assertIn("context", str(raised.exception))

    def test_028a_chat_streaming_backend_error(self):
        """Test a streamed /api/chat backend error ends the stream with an error line."""
        self.assert_stream_ends_with_error("/api/chat")

    def test_028b_generate_streaming_backend_error(self):
        """Test a streamed /api/generate backend error ends the stream with an error line."""
        self.assert_stream_ends_with_error("/api/generate")

    # ========================================================================
    # Requests as the official Ollama clients send them
    # ========================================================================

    # Ollama's Go client (api.Client, which the `ollama` CLI uses) always sends
    # both "model" and "name" on show, pull and delete, and leaves the one it
    # does not use empty. Ollama reads cmp.Or(model, name).

    @staticmethod
    def _go_show_request(model="", name=""):
        return {
            "model": model,
            "system": "",
            "template": "",
            "verbose": False,
            "options": None,
            "name": name,
        }

    def test_029_show_go_client_run_request(self):
        """`ollama run X` calls /api/show with model set and name empty."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json=self._go_show_request(model=ENDPOINT_TEST_MODEL),
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assertIn("details", response.json())

    def test_030_show_go_client_show_request(self):
        """`ollama show X` calls /api/show with name set and model empty."""
        self.ensure_model_pulled()
        response = requests.post(
            f"{OLLAMA_BASE_URL}/api/show",
            json=self._go_show_request(name=ENDPOINT_TEST_MODEL),
            timeout=TIMEOUT_DEFAULT,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assertIn("details", response.json())

    def test_031_pull_go_client_request(self):
        """`ollama pull X` streams /api/pull with name set and model empty."""
        self.ensure_model_pulled()
        while True:
            response = requests.post(
                f"{OLLAMA_BASE_URL}/api/pull",
                json={
                    "model": "",
                    "username": "",
                    "password": "",
                    "name": ENDPOINT_TEST_MODEL,
                },
                timeout=TIMEOUT_MODEL_OPERATION,
                stream=True,
            )
            self.assertEqual(response.status_code, 200, response.text)
            chunks = [json.loads(line) for line in response.iter_lines() if line]
            self.assertGreater(len(chunks), 0)
            # This stream reports a throttled registry as a plain error line,
            # with no registry_unavailable code and no retry_after.
            if not is_registry_throttle_message(chunks[-1].get("error")):
                break
            delay = take_registry_throttle_delay(REGISTRY_THROTTLE_RETRY_SECONDS)
            if delay <= 0:
                break
            print(f"Registry unavailable for /api/pull. Retrying in {delay}s.")
            time.sleep(delay)
        self.assertEqual(chunks[-1].get("status"), "success", chunks[-1])

    def test_032_chat_think_levels(self):
        """/api/chat accepts every think value Ollama accepts: a boolean or a level."""
        self.ensure_model_pulled()
        for think in (True, False, "low", "medium", "high", "max"):
            with self.subTest(think=think):
                response = requests.post(
                    f"{OLLAMA_BASE_URL}/api/chat",
                    json={
                        "model": ENDPOINT_TEST_MODEL,
                        "messages": [{"role": "user", "content": "Hi"}],
                        "stream": False,
                        "think": think,
                        "options": {"num_predict": 1},
                    },
                    timeout=TIMEOUT_MODEL_OPERATION,
                )
                self.assertEqual(response.status_code, 200, response.text)
                self.assertTrue(response.json()["done"])

    # Runs last, so the model it removes is not needed again.

    def test_099_delete_go_client_request(self):
        """`ollama rm X` sends /api/delete with name set and model empty."""
        pull_model_with_retry(DELETE_TEST_MODEL)
        response = requests.delete(
            f"{OLLAMA_BASE_URL}/api/delete",
            json={"model": "", "name": DELETE_TEST_MODEL},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)

        tags = requests.get(f"{OLLAMA_BASE_URL}/api/tags", timeout=TIMEOUT_DEFAULT)
        names = [m["name"] for m in tags.json()["models"]]
        self.assertFalse(
            any(n.split(":")[0] == DELETE_TEST_MODEL for n in names), names
        )


if __name__ == "__main__":
    run_server_tests(OllamaTests, "OLLAMA API TESTS")
