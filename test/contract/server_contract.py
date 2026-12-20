"""Live checks for every active row of the downstream API contract.

Requires a Lemonade server on the test port (13305 by default). Shapes come
from contract.json, so this file asserts behaviour and contract.json owns the
field lists.

Tiers:
  core   always runs
  heavy  embeddings / transcription / image generation; set
         LEMONADE_CONTRACT_HEAVY=1 (the release gate does)
C-09 and C-15 launch their own lemond; pass --lemond-binary or put lemond on
PATH. In CI (LEMONADE_CI_MODE) a missing binary fails instead of skipping.

Usage:
    python test/contract/server_contract.py
"""

import glob
import json
import os
import shutil
import sys
import tempfile
import time
import unittest

CONTRACT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, CONTRACT_DIR)
sys.path.insert(0, os.path.dirname(CONTRACT_DIR))

import requests  # noqa: E402

from contract_lib import (  # noqa: E402
    check_shape,
    error_text,
    find_lemond,
    launched_lemond,
    load_contract,
    parse_sse,
    rows_by_id,
)
from utils.server_base import (  # noqa: E402
    ServerTestBase,
    _auth_headers,
    parse_args,
    pull_model_with_retry,
)
from utils.test_models import (  # noqa: E402
    ENDPOINT_TEST_MODEL,
    ENDPOINT_TEST_MODEL_CTX_SIZE,
    PORT,
    SD_MODEL,
    TIMEOUT_DEFAULT,
    TIMEOUT_MODEL_OPERATION,
    WHISPER_MODEL,
    get_default_lemond_binary,
)

CONTRACT = load_contract()
ROWS = rows_by_id(CONTRACT)
PREFIXES = CONTRACT["prefixes"]
ROOT = f"http://localhost:{PORT}"
MODEL = ENDPOINT_TEST_MODEL
CTX = ENDPOINT_TEST_MODEL_CTX_SIZE
EMBEDDING_MODEL = "nomic-embed-text-v1-GGUF"
VARIANTS_REPO = "unsloth/SmolLM2-135M-Instruct-GGUF"
PULL_CHECKPOINT = f"{VARIANTS_REPO}:SmolLM2-135M-Instruct-Q2_K.gguf"
CANCEL_REPO = "bartowski/SmolLM2-360M-Instruct-GGUF"
CANCEL_FILE = "SmolLM2-360M-Instruct-f16.gguf"
HEAVY = os.environ.get("LEMONADE_CONTRACT_HEAVY") == "1"
IN_CI = bool(os.environ.get("LEMONADE_CI_MODE"))


def url(path, prefix="/api/v1", root=ROOT):
    if path.startswith("/"):
        return f"{root}{path}"
    return f"{root}{prefix}/{path}"


def call(method, path, prefix="/api/v1", headers=None, **kwargs):
    kwargs.setdefault("timeout", TIMEOUT_DEFAULT)
    merged = _auth_headers()
    merged.update(headers or {})
    return requests.request(method, url(path, prefix), headers=merged, **kwargs)


def structure(value):
    if isinstance(value, dict):
        return {key: structure(item) for key, item in value.items()}
    if isinstance(value, list):
        return [structure(value[0])] if value else []
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return "number"
    return type(value).__name__


def model_row(model_id):
    data = call("GET", "models", params={"show_all": "true"}).json()["data"]
    return next((m for m in data if m["id"] == model_id), None)


class ContractCase(ServerTestBase):
    def assert_shape(self, row_id, shape_name, body):
        errors = check_shape(body, ROWS[row_id]["shapes"][shape_name])
        self.assertEqual(errors, [], f"{row_id} '{shape_name}' shape broke")

    def assert_error(self, response, status, row_id):
        self.assertEqual(response.status_code, status, f"{row_id}: {response.text}")
        try:
            body = response.json()
        except ValueError:
            self.fail(f"{row_id}/C-10: error body is not JSON: {response.text[:200]}")
        self.assertIsNotNone(
            error_text(body),
            f"{row_id}/C-10: no error.message, error or message in {body}",
        )

    def load(self, model, ctx_size=CTX, **extra):
        response = call(
            "POST",
            "load",
            json={"model_name": model, "ctx_size": ctx_size, **extra},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        return response.json()

    def sse(self, response):
        return parse_sse(response.iter_lines(decode_unicode=True))


class CoreContract(ContractCase):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        pull_model_with_retry(MODEL)

    def tearDown(self):
        call("POST", "unload", json={})

    def test_c01_health_reports_loaded_model_ctx_size(self):
        self.load(MODEL)
        for prefix in PREFIXES:
            with self.subTest(prefix=prefix):
                body = call("GET", "health", prefix).json()
                self.assert_shape("C-01", "ok", body)
                entry = next(
                    (e for e in body["all_models_loaded"] if e["model_name"] == MODEL),
                    None,
                )
                self.assertIsNotNone(entry, f"{MODEL} missing from all_models_loaded")
                self.assertTrue(entry["loaded"])
                self.assertEqual(entry["recipe_options"]["ctx_size"], CTX)

    def test_c02_model_catalog_shape(self):
        full = call("GET", "models", params={"show_all": "true"}).json()
        self.assert_shape("C-02", "list", full)
        self.assertTrue(full["data"], "show_all=true returned an empty catalog")
        default = call("GET", "models").json()
        self.assert_shape("C-02", "list", default)
        self.assertLessEqual(
            {m["id"] for m in default["data"]}, {m["id"] for m in full["data"]}
        )

    def test_c03_install_envelopes(self):
        recipes = call("GET", "system-info").json()["recipes"]
        installed = [
            (recipe, backend)
            for recipe, info in recipes.items()
            for backend, state in info.get("backends", {}).items()
            if state.get("state") == "installed"
        ]
        if not installed:
            self.skipTest("no installed backend to re-install")
        recipe, backend = installed[0]
        response = call(
            "POST",
            "install",
            json={"recipe": recipe, "backend": backend, "stream": False},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assert_shape("C-03", "ok", response.json())
        self.assertEqual(response.json()["status"], "success")

        with call(
            "POST",
            "install",
            json={"recipe": recipe, "backend": backend, "stream": True},
            stream=True,
            timeout=TIMEOUT_MODEL_OPERATION,
        ) as streamed:
            events = self.sse(streamed)
        names = [name for name, _ in events]
        self.assertLessEqual(set(names), {"progress", "complete", "error"}, names)
        self.assertEqual(names.count("complete"), 1, names)

        self.assertGreaterEqual(
            call(
                "POST", "install", json={"recipe": "contract-nope", "backend": "cpu"}
            ).status_code,
            400,
        )

    def test_c04_pull_stream_events(self):
        name = "user.ContractPull"
        try:
            with call(
                "POST",
                "pull",
                json={
                    "model_name": name,
                    "checkpoint": PULL_CHECKPOINT,
                    "recipe": "llamacpp",
                    "labels": ["custom"],
                    "registry_source": "huggingface",
                    "stream": True,
                },
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            ) as response:
                self.assertEqual(response.status_code, 200)
                events = self.sse(response)
            names = [n for n, _ in events]
            self.assertNotIn("error", names, events[-3:])
            self.assertEqual(names.count("complete"), 1)
            self.assertEqual(names[-1], "complete")
            for event, data in events:
                if event == "progress":
                    self.assert_shape("C-04", "progress", json.loads(data))
            self.assertIsInstance(json.loads(events[-1][1]), dict)

            with call(
                "POST",
                "pull",
                json={"model_name": MODEL, "stream": True, "do_not_upgrade": True},
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            ) as response:
                again = [n for n, _ in self.sse(response)]
            self.assertEqual(again.count("complete"), 1, again)

            plain = call(
                "POST",
                "pull",
                json={"model_name": MODEL},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            self.assertEqual(plain.status_code, 200, plain.text)
            self.assert_shape("C-04", "ok", plain.json())
        finally:
            call("POST", "delete", json={"model_name": "ContractPull"})

    def test_c04_pull_error_event(self):
        with call(
            "POST",
            "pull",
            json={"model_name": "Contract-Nope-Model", "stream": True},
            stream=True,
        ) as response:
            events = self.sse(response)
        errors = [json.loads(d) for n, d in events if n == "error"]
        self.assertTrue(errors, f"expected an error event, got {events[:3]}")
        self.assertIsNotNone(error_text(errors[0]))

    def test_c04_closing_pull_stream_cancels_download(self):
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        repo_dir = os.path.join(storage, "models--" + CANCEL_REPO.replace("/", "--"))
        if glob.glob(os.path.join(repo_dir, "snapshots", "*", CANCEL_FILE)):
            self.skipTest(f"{CANCEL_FILE} is already cached; nothing to cancel")
        name = "ContractCancel"
        try:
            response = call(
                "POST",
                "pull",
                json={
                    "model_name": f"user.{name}",
                    "checkpoint": f"{CANCEL_REPO}:{CANCEL_FILE}",
                    "recipe": "llamacpp",
                    "stream": True,
                },
                stream=True,
                timeout=TIMEOUT_MODEL_OPERATION,
            )
            for line in response.iter_lines(decode_unicode=True):
                if line.startswith("data:"):
                    data = json.loads(line[5:])
                    if (
                        data.get("file") == CANCEL_FILE
                        and (data.get("bytes_downloaded") or 0) > 2_000_000
                    ):
                        break
            response.close()

            def partial_size():
                return sum(
                    os.path.getsize(p)
                    for p in glob.glob(
                        os.path.join(repo_dir, "**", "*"), recursive=True
                    )
                    if os.path.isfile(p)
                )

            deadline = time.time() + 30
            last, stable = -1, 0
            while time.time() < deadline and stable < 5:
                time.sleep(1)
                size = partial_size()
                stable = stable + 1 if size == last else 0
                last = size
            self.assertGreaterEqual(
                stable, 5, "download kept growing after the stream closed"
            )
            row = model_row(name)
            self.assertFalse(row and row["downloaded"], "cancelled pull completed")
        finally:
            call("POST", "delete", json={"model_name": name})

    def test_c05_load_envelopes(self):
        body = self.load(MODEL, save_options=False)
        self.assert_shape("C-05", "ok", body)
        self.assertEqual(body["status"], "success")
        self.assert_error(
            call("POST", "load", json={"model_name": "Contract-Nope", "ctx_size": 512}),
            404,
            "C-05",
        )
        self.assert_error(call("POST", "load", json={}), 400, "C-05")

    def test_c06_unload_envelopes(self):
        self.load(MODEL)
        one = call("POST", "unload", json={"model_name": MODEL})
        self.assertEqual(one.status_code, 200, one.text)
        self.assert_shape("C-06", "ok", one.json())
        loaded = call("GET", "health").json()["all_models_loaded"]
        self.assertNotIn(MODEL, [e["model_name"] for e in loaded])

        self.load(MODEL)
        everything = call("POST", "unload", json={})
        self.assertEqual(everything.status_code, 200, everything.text)
        self.assert_shape("C-06", "ok", everything.json())
        self.assertEqual(call("GET", "health").json()["all_models_loaded"], [])

        self.assert_error(
            call("POST", "unload", json={"model_name": "Contract-Nope"}), 404, "C-06"
        )

    def test_c07_delete_envelopes(self):
        registered = call(
            "POST",
            "models/register",
            json={
                "model_name": "user.ContractDelete",
                "recipe": "llamacpp",
                "checkpoint": PULL_CHECKPOINT,
            },
        )
        self.assertEqual(registered.status_code, 200, registered.text)
        deleted = call("POST", "delete", json={"model_name": "ContractDelete"})
        self.assertEqual(deleted.status_code, 200, deleted.text)
        self.assert_shape("C-07", "ok", deleted.json())
        self.assertEqual(deleted.json()["status"], "success")
        self.assert_error(
            call("POST", "delete", json={"model_name": "Contract-Nope"}), 422, "C-07"
        )

    def test_c08_chat_stream_and_message_shapes(self):
        self.load(MODEL)
        messages = [{"role": "user", "content": "Say hi"}]
        with call(
            "POST",
            "chat/completions",
            json={
                "model": MODEL,
                "messages": messages,
                "stream": True,
                "max_tokens": 8,
                "stream_options": {"include_usage": True},
                "chat_template_kwargs": {"enable_thinking": False},
            },
            stream=True,
            timeout=TIMEOUT_MODEL_OPERATION,
        ) as response:
            self.assertEqual(response.status_code, 200)
            frames = [d for _, d in self.sse(response)]
        self.assertEqual(frames[-1], "[DONE]")
        chunks = [json.loads(f) for f in frames[:-1]]
        for chunk in chunks:
            if chunk.get("choices"):
                self.assert_shape("C-08", "chunk", chunk)
        finishes = [
            c["choices"][0].get("finish_reason") for c in chunks if c.get("choices")
        ]
        self.assertTrue(any(finishes), "no chunk carried a finish_reason")
        usage = [c for c in chunks if c.get("usage")]
        self.assertTrue(usage, "include_usage produced no usage chunk")
        self.assert_shape("C-08", "usage", usage[-1])

        response = call(
            "POST",
            "chat/completions",
            json={
                "model": MODEL,
                "messages": messages,
                "max_tokens": 8,
                "reasoning_effort": "low",
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assert_shape("C-08", "message", response.json())

    def test_c10_error_bodies(self):
        failures = {
            "load unknown": call("POST", "load", json={"model_name": "Contract-Nope"}),
            "load no name": call("POST", "load", json={}),
            "load bad json": call(
                "POST",
                "load",
                data="{not json",
                headers={"Content-Type": "application/json"},
            ),
            "unload unknown": call(
                "POST", "unload", json={"model_name": "Contract-Nope"}
            ),
            "delete unknown": call(
                "POST", "delete", json={"model_name": "Contract-Nope"}
            ),
            "detail unknown": call("GET", "models/Contract-Nope"),
            "chat unknown": call(
                "POST",
                "chat/completions",
                json={"model": "Contract-Nope", "messages": []},
            ),
            "install unknown": call(
                "POST", "install", json={"recipe": "contract-nope", "backend": "cpu"}
            ),
            "variants unknown": call(
                "GET",
                "pull/variants",
                params={"checkpoint": "contract-nobody/none", "source": "huggingface"},
            ),
            "edit without image": call(
                "POST", "images/edits", data={"model": SD_MODEL, "prompt": "x"}
            ),
        }
        for label, response in failures.items():
            with self.subTest(case=label):
                self.assertGreaterEqual(response.status_code, 400, response.text)
                self.assertIsNotNone(
                    error_text(response.json()), f"C-10 {label}: {response.text}"
                )

    def test_c11_prefixes_answer_identically(self):
        for path in (
            "health",
            "models",
            "system-info",
            f"models/{MODEL}",
            f"models/{MODEL}/options",
        ):
            bodies = {}
            for prefix in PREFIXES:
                response = call("GET", path, prefix)
                self.assertEqual(response.status_code, 200, f"{prefix}/{path}")
                bodies[prefix] = response.json()
            first, *rest = bodies.values()
            for other in rest:
                self.assertEqual(
                    structure(first), structure(other), f"C-11 {path} shape differs"
                )
        listed = call("GET", "/internal/routes").json()
        declared = {
            (method, path): route["prefixes"]
            for route in listed
            for method in route["methods"]
            for path in route["paths"]
        }
        for row in CONTRACT["rows"]:
            for route in row.get("routes", []):
                method, path = route.split(" ", 1)
                if path.startswith("/internal/"):
                    continue
                with self.subTest(route=route):
                    self.assertEqual(declared.get((method, path)), "Quad", route)

    def test_c12_internal_config_and_set(self):
        config = call("GET", "/internal/config").json()
        self.assert_shape("C-12", "config", config)
        for body in (
            {"log_level": config["log_level"]},
            {"llamacpp": {"backend": config["llamacpp"]["backend"]}},
        ):
            with self.subTest(body=body):
                response = call("POST", "/internal/set", json=body)
                self.assertEqual(response.status_code, 200, response.text)
                self.assert_shape("C-12", "set_ok", response.json())

    def test_c17_model_detail_shape(self):
        for prefix in PREFIXES:
            body = call("GET", f"models/{MODEL}", prefix).json()
            self.assert_shape("C-17", "ok", body)
            self.assertTrue(
                "max_context_window" in body or "context_length" in body,
                "C-17: LLM exposes neither max_context_window nor context_length",
            )

    def test_c18_system_info_shape(self):
        body = call("GET", "system-info").json()
        self.assert_shape("C-18", "ok", body)
        states = {
            backend["state"]
            for recipe in body["recipes"].values()
            for backend in recipe.get("backends", {}).values()
        }
        self.assertTrue(states & {"installed", "installable"}, states)

    def test_c19_pull_variants(self):
        response = call(
            "GET",
            "pull/variants",
            params={"checkpoint": VARIANTS_REPO, "source": "huggingface"},
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assert_shape("C-19", "ok", response.json())
        self.assertTrue(response.json()["variants"])

        missing = call(
            "GET",
            "pull/variants",
            params={"checkpoint": "contract-nobody/none", "source": "huggingface"},
        )
        self.assertGreaterEqual(missing.status_code, 400)
        self.assert_shape("C-19", "error", missing.json())

        modelscope = call(
            "GET",
            "pull/variants",
            params={"checkpoint": VARIANTS_REPO, "source": "modelscope"},
        )
        if modelscope.status_code == 200:
            self.assert_shape("C-19", "ok", modelscope.json())
        else:
            self.assert_shape("C-19", "error", modelscope.json())

    def test_c22_image_edit_errors_are_json(self):
        response = call("POST", "images/edits", data={"model": SD_MODEL, "prompt": "x"})
        self.assertIn("application/json", response.headers.get("Content-Type", ""))

    def test_c23_labels(self):
        data = call("GET", "models", params={"show_all": "true"}).json()["data"]
        live = {label for m in data for label in m["labels"]}
        protected = set(ROWS["C-23"]["protected_labels"])
        self.assertTrue(live & protected, "no protected label in the live catalog")
        flm_labels = {
            label for m in data if m["recipe"] == "flm" for label in m["labels"]
        }
        if flm_labels:
            missing = set(ROWS["C-23"]["flm_passthrough_labels"]) - flm_labels
            self.assertEqual(missing, set(), "FLM labels were not passed through")

    def test_c24_recipe_names(self):
        recipes = call("GET", "system-info").json()["recipes"]
        for recipe in ROWS["C-24"]["stable_recipes"]:
            with self.subTest(recipe=recipe):
                self.assertIn(recipe, recipes)
        self.assertEqual(model_row(MODEL)["recipe"], "llamacpp")

    def test_c25_units(self):
        row = model_row(MODEL)
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        repo, filename = row["checkpoint"].split(":", 1)
        files = glob.glob(
            os.path.join(
                storage,
                "models--" + repo.replace("/", "--"),
                "snapshots",
                "*",
                filename,
            )
        )
        self.assertTrue(files, f"downloaded {filename} not found under {storage}")
        ratio = row["size"] * 1e9 / os.path.getsize(files[0])
        self.assertTrue(0.5 < ratio < 2, f"size {row['size']} is not GB")

        info = call("GET", "system-info").json()
        for kind in ("nvidia_gpu", "amd_gpu"):
            for gpu in info["devices"].get(kind, []):
                if "vram_gb" in gpu:
                    self.assertLess(gpu["vram_gb"], 4096, "vram_gb is not GB")

        variants = call(
            "GET",
            "pull/variants",
            params={"checkpoint": VARIANTS_REPO, "source": "huggingface"},
        ).json()["variants"]
        for variant in variants:
            self.assertGreater(variant["size_bytes"], 1_000_000, "size_bytes not bytes")

    def test_c26_user_namespace(self):
        registered = call(
            "POST",
            "models/register",
            json={
                "model_name": "user.ContractNs",
                "recipe": "llamacpp",
                "checkpoint": PULL_CHECKPOINT,
            },
        )
        self.assertEqual(registered.status_code, 200, registered.text)
        try:
            ids = [
                m["id"]
                for m in call("GET", "models", params={"show_all": "true"}).json()[
                    "data"
                ]
            ]
            self.assertIn("ContractNs", ids)
            self.assertNotIn("user.ContractNs", ids)
            for name in ("ContractNs", "user.ContractNs"):
                self.assertEqual(call("GET", f"models/{name}").status_code, 200, name)
        finally:
            deleted = call("POST", "delete", json={"model_name": "ContractNs"})
        self.assertEqual(deleted.json().get("status"), "success", deleted.text)
        self.assertIsNone(model_row("ContractNs"))

    def test_c27_local_import(self):
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        repo, filename = model_row(MODEL)["checkpoint"].split(":", 1)
        source = glob.glob(
            os.path.join(
                storage,
                "models--" + repo.replace("/", "--"),
                "snapshots",
                "*",
                filename,
            )
        )[0]
        dest = os.path.join(storage, "models--ContractImport")
        os.makedirs(dest, exist_ok=True)
        shutil.copy(source, dest)
        try:
            response = call(
                "POST",
                "pull",
                json={
                    "model_name": "user.ContractImport",
                    "recipe": "llamacpp",
                    "local_import": True,
                    "labels": ["custom"],
                },
            )
            self.assertEqual(response.status_code, 200, response.text)
            self.assert_shape("C-27", "ok", response.json())
            self.assertEqual(response.json()["status"], "success")
            self.assertTrue(model_row("ContractImport")["downloaded"])
            self.load("ContractImport", ctx_size=1024)
            call("POST", "unload", json={})
        finally:
            call("POST", "delete", json={"model_name": "ContractImport"})
            shutil.rmtree(dest, ignore_errors=True)

    def test_c28_model_options(self):
        body = call("GET", f"models/{MODEL}/options").json()
        self.assert_shape("C-28", "ok", body)
        flm = next(
            (
                m["id"]
                for m in call("GET", "models", params={"show_all": "true"}).json()[
                    "data"
                ]
                if m["recipe"] == "flm"
            ),
            None,
        )
        if flm:
            self.assert_shape(
                "C-28", "flm", call("GET", f"models/{flm}/options").json()
            )


@unittest.skipUnless(HEAVY, "set LEMONADE_CONTRACT_HEAVY=1 for the heavy tier")
class HeavyContract(ContractCase):
    # whisper.cpp's Vulkan build needs libvulkan.so.1, which hosted runners lack.
    additional_server_args = ["--whispercpp", "cpu"]

    def tearDown(self):
        call("POST", "unload", json={})

    def test_c20_embeddings(self):
        pull_model_with_retry(EMBEDDING_MODEL)
        response = call(
            "POST",
            "embeddings",
            json={"model": EMBEDDING_MODEL, "input": "contract"},
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assert_shape("C-20", "ok", response.json())
        self.assertTrue(response.json()["data"][0]["embedding"])

    def test_c21_transcription(self):
        pull_model_with_retry(WHISPER_MODEL)
        audio = os.path.join(os.path.dirname(CONTRACT_DIR), "test_speech.wav")
        with open(audio, "rb") as handle:
            response = call(
                "POST",
                "audio/transcriptions",
                files={"file": ("test_speech.wav", handle, "audio/wav")},
                data={"model": WHISPER_MODEL},
                timeout=TIMEOUT_MODEL_OPERATION,
            )
        self.assertEqual(response.status_code, 200, response.text)
        self.assert_shape("C-21", "ok", response.json())

    def test_c22_image_generation(self):
        pull_model_with_retry(SD_MODEL)
        response = call(
            "POST",
            "images/generations",
            json={
                "model": SD_MODEL,
                "prompt": "a lemon",
                "size": "256x256",
                "steps": 2,
                "n": 1,
            },
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        self.assertEqual(response.status_code, 200, response.text)
        self.assertIn("application/json", response.headers.get("Content-Type", ""))
        body = response.json()
        self.assert_shape("C-22", "ok", body)
        first = body["data"][0]
        self.assertTrue(first.get("b64_json") or first.get("url"))


def require_lemond():
    binary = find_lemond(get_default_lemond_binary())
    if binary:
        return binary
    if IN_CI:
        raise RuntimeError("lemond binary not found; launched-server checks cannot run")
    raise unittest.SkipTest("lemond binary not found; pass --lemond-binary")


class LaunchedServerContract(unittest.TestCase):
    """C-09 and C-15 against a lemond launched the way embedders launch it."""

    API_KEY = "contract-test-key"

    @classmethod
    def setUpClass(cls):
        binary = require_lemond()
        cls.log_dir = tempfile.mkdtemp(prefix="lemond_contract_log_")
        cls.log_path = os.path.join(cls.log_dir, "lemond.log")
        cls.launch = launched_lemond(
            binary,
            {},
            ["--host", "127.0.0.1", "--no-broadcast", "--log-file", cls.log_path],
            env_overrides={"LEMONADE_API_KEY": cls.API_KEY},
            drop_env=("LEMONADE_ADMIN_API_KEY",),
        )
        cls.proc, cls.root, _ = cls.launch.__enter__()
        cls.port = int(cls.root.rsplit(":", 1)[1])

    @classmethod
    def tearDownClass(cls):
        cls.launch.__exit__(None, None, None)
        shutil.rmtree(cls.log_dir, ignore_errors=True)

    def test_c09_api_key_enforced_on_every_gated_route(self):
        bearer = {"Authorization": f"Bearer {self.API_KEY}"}
        ok = requests.get(f"{self.root}/v1/health", headers=bearer, timeout=10)
        self.assertEqual(ok.status_code, 200)
        self.assertEqual(requests.get(f"{self.root}/live", timeout=10).status_code, 200)
        for row in CONTRACT["rows"]:
            if row["control"] != "gated":
                continue
            for route in row.get("routes", []):
                method, path = route.split(" ", 1)
                if path.startswith("/internal/"):
                    continue
                path = path.replace("{id}", MODEL)
                for prefix in PREFIXES:
                    for headers in ({}, {"Authorization": "Bearer wrong"}):
                        with self.subTest(route=f"{method} {prefix}/{path}", h=headers):
                            response = requests.request(
                                method,
                                url(path, prefix, self.root),
                                headers=headers,
                                timeout=10,
                            )
                            self.assertEqual(response.status_code, 401)

    def test_c15_launch_interface(self):
        self.assertIsNone(self.proc.poll(), "lemond exited")
        self.assertTrue(
            os.path.exists(self.log_path) and os.path.getsize(self.log_path) > 0,
            "--log-file did not write the requested file",
        )
        with self.assertRaises(requests.RequestException):
            requests.get(f"http://[::1]:{self.port}/live", timeout=2)


if __name__ == "__main__":
    parse_args()
    suite = unittest.TestSuite()
    loader = unittest.TestLoader()
    for case in (CoreContract, HeavyContract, LaunchedServerContract):
        suite.addTests(loader.loadTestsFromTestCase(case))
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
