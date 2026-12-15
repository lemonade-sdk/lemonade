"""Golden-app flows: replay each downstream app's real call sequence.

Each flow mirrors the consumer source named in consumers/<app>.json, including
the fallbacks and failure rules the app applies, so a server change that keeps
every individual shape but breaks the sequence still fails here.

Requires the test server on port 13305 and a lemond binary for the launch
flows (--lemond-binary or lemond on PATH).

Usage:
    python test/contract/consumer_flows.py
"""

import glob
import json
import os
import secrets
import sys
import unittest
from urllib.parse import urlsplit

CONTRACT_DIR = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, CONTRACT_DIR)
sys.path.insert(0, os.path.dirname(CONTRACT_DIR))

import requests  # noqa: E402
from openai import OpenAI  # noqa: E402

from contract_lib import error_text, launched_lemond, parse_sse  # noqa: E402
from server_contract import (  # noqa: E402
    CTX,
    MODEL,
    VARIANTS_REPO,
    ContractCase,
    call,
    require_lemond,
)
from utils.server_base import _auth_headers, parse_args  # noqa: E402
from utils.test_models import PORT, TIMEOUT_MODEL_OPERATION  # noqa: E402

GIB = 1024**3


def anythingllm_base(user_url):
    """parseLemonadeServerEndpoint: keep scheme://host:port, force /api/v1."""
    parts = urlsplit(user_url)
    return f"{parts.scheme}://{parts.netloc}/api/v1"


def anythingllm_error(body, fallback="unknown error"):
    """embeddedLemonade: error.message || message || error || statusText."""
    return error_text(body) or fallback


def unsloth_failed(response):
    """lemonade_server._failed: non-200, or a 200 body with error / status=error."""
    if response.status_code != 200:
        return True
    try:
        body = response.json()
    except ValueError:
        return False
    return isinstance(body, dict) and ("error" in body or body.get("status") == "error")


class AnythingLLMFlows(ContractCase):
    """server/utils/AiProviders/lemonade + embeddedLemonade in anything-llm."""

    def setUp(self):
        super().setUp()
        self.base = anythingllm_base(f"http://localhost:{PORT}/live")
        self.headers = _auth_headers()

    def tearDown(self):
        call("POST", "unload", json={})

    def get(self, path, **kwargs):
        return requests.get(
            f"{self.base}/{path}", headers=self.headers, timeout=60, **kwargs
        )

    def post(self, path, **kwargs):
        kwargs.setdefault("timeout", TIMEOUT_MODEL_OPERATION)
        return requests.post(f"{self.base}/{path}", headers=self.headers, **kwargs)

    def ensure_loaded(self, model, ctx_size):
        """index.js #ensureModelLoaded: skip /load when ctx_size already matches."""
        health = self.get("health").json()
        for entry in health["all_models_loaded"]:
            if (
                entry["model_name"] == model
                and entry.get("recipe_options", {}).get("ctx_size", 8192) == ctx_size
            ):
                return False
        response = self.post("load", json={"model_name": model, "ctx_size": ctx_size})
        self.assertEqual(response.status_code, 200, response.text)
        body = response.json()
        self.assertEqual(body.get("status"), "success", anythingllm_error(body))
        return True

    def test_flow_external_catalog_and_capabilities(self):
        models = self.get("models", params={"show_all": "true"}).json()["data"]
        chat = [
            m
            for m in models
            if not {"embeddings", "reranking", "image"} & set(m["labels"])
        ]
        tiny = next(m for m in chat if m["id"] == MODEL)
        self.assertGreater(int(tiny["size"] * GIB), 0)
        for task, label in (
            ("embedding", "embeddings"),
            ("transcription", "transcription"),
            ("image", "image"),
        ):
            with self.subTest(task=task):
                self.assertTrue(any(label in m["labels"] for m in models), task)
        detail = self.get(f"models/{MODEL}").json()
        capabilities = {
            cap: cap in detail["labels"]
            for cap in ("reasoning", "tool-calling", "vision")
        }
        self.assertIsInstance(capabilities["vision"], bool)

    def test_flow_external_chat(self):
        self.assertTrue(self.ensure_loaded(MODEL, CTX))
        self.assertFalse(self.ensure_loaded(MODEL, CTX), "reload despite same ctx")
        client = OpenAI(
            base_url=self.base,
            api_key=os.environ.get("LEMONADE_API_KEY", "lemonade"),
            timeout=TIMEOUT_MODEL_OPERATION,
        )
        stream = client.chat.completions.create(
            model=MODEL,
            messages=[{"role": "user", "content": "Say hi"}],
            max_tokens=8,
            stream=True,
            stream_options={"include_usage": True},
            extra_body={"chat_template_kwargs": {"enable_thinking": False}},
        )
        text, usage = "", None
        for chunk in stream:
            if chunk.choices and chunk.choices[0].delta.content:
                text += chunk.choices[0].delta.content
            usage = chunk.usage or usage
        self.assertTrue(text)
        self.assertGreater(usage.total_tokens, 0)

        reply = client.chat.completions.create(
            model=MODEL,
            messages=[{"role": "user", "content": "Say hi"}],
            max_tokens=8,
            extra_body={"chat_template_kwargs": {"enable_thinking": False}},
        )
        self.assertIsNotNone(reply.choices[0].message.content)
        self.assertGreater(reply.usage.prompt_tokens, 0)

    def test_flow_builtin_pull_load_chat_stop_delete(self):
        variants = self.get(
            "pull/variants",
            params={"checkpoint": VARIANTS_REPO, "source": "huggingface"},
        )
        self.assertTrue(variants.ok, anythingllm_error(variants.json()))
        info = variants.json()
        self.assertEqual(info["recipe"], "llamacpp")
        names = [v["name"] for v in info["variants"]]
        quant = (
            "Q2_K" if "Q2_K" in names else ("Q4_K_M" if "Q4_K_M" in names else names[0])
        )
        public = f"ContractBuiltin-{quant}"
        body = {
            "model_name": f"user.{public}",
            "checkpoint": f"{VARIANTS_REPO}:{quant}",
            "recipe": "llamacpp",
            "labels": info["suggested_labels"],
            "registry_source": "huggingface",
            "stream": True,
        }
        try:
            with self.post("pull", json=body, stream=True) as response:
                events = parse_sse(response.iter_lines(decode_unicode=True))
            for name, data in events:
                if name == "error":
                    payload = json.loads(data)
                    self.fail(payload.get("error") or payload.get("message"))
            self.assertIn("complete", [n for n, _ in events], "no complete event")

            detail = self.get(f"models/{public}").json()
            checkpoint = detail.get("checkpoint") or detail["checkpoints"]["main"]
            storage = call("GET", "system-info").json()["model_storage"]["path"]
            repo = checkpoint.split(":", 1)[0]
            self.assertTrue(
                glob.glob(os.path.join(storage, "models--" + repo.replace("/", "--"))),
                "repo folder is not at <models_dir>/models--owner--repo",
            )
            ctx = min(
                detail.get("max_context_window") or detail["context_length"], 1024
            )
            self.ensure_loaded(public, ctx)
            chat = self.post(
                "chat/completions",
                json={
                    "model": public,
                    "messages": [{"role": "user", "content": "hi"}],
                    "max_tokens": 4,
                },
            )
            self.assertEqual(chat.status_code, 200, chat.text)
            stop = requests.post(f"{self.base}/unload", headers=self.headers, timeout=5)
            self.assertTrue(stop.ok, stop.text)
        finally:
            deleted = self.post("delete", json={"model_name": public})
        self.assertTrue(
            deleted.ok and deleted.json().get("status") != "error",
            anythingllm_error(deleted.json()),
        )

    def test_flow_builtin_launch_and_backend_selection(self):
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        config = {
            "models_dir": storage,
            "no_fetch_executables": False,
            "disable_model_filtering": True,
            "llamacpp": {"prefer_system": False},
        }
        with launched_lemond(
            require_lemond(),
            config,
            ["--host", "127.0.0.1", "--no-broadcast"],
            drop_env=("LEMONADE_API_KEY", "LEMONADE_ADMIN_API_KEY"),
        ) as (_, root, _):
            self.assertEqual(
                requests.get(f"{root}/api/v1/health", timeout=10).status_code, 200
            )
            info = requests.get(f"{root}/api/v1/system-info", timeout=30).json()
            has_cuda = any(
                gpu.get("available") for gpu in info["devices"].get("nvidia_gpu", [])
            ) and info["recipes"]["llamacpp"]["backends"]["cuda"]["state"] in (
                "installed",
                "installable",
            )
            backend = "cuda" if has_cuda else "cpu"
            response = requests.post(
                f"{root}/internal/set",
                json={"llamacpp": {"backend": backend}},
                timeout=10,
            )
            self.assertEqual(response.status_code, 200, response.text)
            config_now = requests.get(f"{root}/internal/config", timeout=10).json()
            self.assertEqual(config_now["llamacpp"]["backend"], backend)
            models = requests.get(
                f"{root}/api/v1/models", params={"show_all": "true"}, timeout=30
            ).json()["data"]
            self.assertTrue([m for m in models if m["recipe"] == "llamacpp"])

    def test_flow_desktop_local_import(self):
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        detail = self.get(f"models/{MODEL}").json()
        repo, filename = detail["checkpoint"].split(":", 1)
        source = glob.glob(
            os.path.join(
                storage,
                "models--" + repo.replace("/", "--"),
                "snapshots",
                "*",
                filename,
            )
        )[0]
        dest = os.path.join(storage, "models--ContractDesktop")
        os.makedirs(dest, exist_ok=True)
        with open(source, "rb") as src, open(os.path.join(dest, filename), "wb") as out:
            out.write(src.read())
        try:
            response = self.post(
                "pull",
                json={
                    "model_name": "user.ContractDesktop",
                    "recipe": "llamacpp",
                    "local_import": True,
                    "labels": ["custom"],
                },
            )
            self.assertEqual(response.status_code, 200, response.text)
            self.assertEqual(response.json().get("status"), "success", response.text)
            self.ensure_loaded("ContractDesktop", 1024)
        finally:
            call("POST", "unload", json={})
            self.post("delete", json={"model_name": "ContractDesktop"})


class UnslothFlows(ContractCase):
    """studio/lemonade_server.py + studio/npu_backend.py in unslothai/unsloth."""

    def test_flow_embedded_lifecycle(self):
        key = secrets.token_hex(16)
        storage = call("GET", "system-info").json()["model_storage"]["path"]
        config = {
            "broadcast": False,
            "auto_check_model_updates": False,
            "auto_update_models": False,
            "log_file": "disabled",
            "log_level": "info",
            "host": "127.0.0.1",
            "max_loaded_models": 1,
            "models_dir": storage,
            "flm": {"prefer_system": False},
        }
        with launched_lemond(
            require_lemond(),
            config,
            ["--host", "127.0.0.1", "--no-broadcast", "--log-file", "disabled"],
            env_overrides={"LEMONADE_API_KEY": key},
            drop_env=("LEMONADE_CI_MODE", "LEMONADE_ADMIN_API_KEY"),
        ) as (_, root, _):
            auth = {"Authorization": f"Bearer {key}"}

            def v1(method, path, **kwargs):
                kwargs.setdefault("timeout", TIMEOUT_MODEL_OPERATION)
                return requests.request(
                    method, f"{root}/v1/{path}", headers=auth, **kwargs
                )

            self.assertEqual(v1("GET", "health").status_code, 200)
            self.assertFalse(
                unsloth_failed(
                    requests.post(
                        f"{root}/internal/set",
                        json={"log_level": "info"},
                        headers=auth,
                        timeout=10,
                    )
                )
            )
            catalog = v1("GET", "models", params={"show_all": "true"}).json()["data"]
            excluded = {"embeddings", "transcription", "single-turn", "decision"}
            flm = [
                m
                for m in catalog
                if m["recipe"] == "flm"
                and "chat" in m["labels"]
                and not excluded & set(m["labels"])
            ]
            for model in flm:
                for field in ("id", "checkpoint", "downloaded", "labels"):
                    self.assertIn(field, model)
            npu_ready = [m for m in flm if m["downloaded"]]
            model = npu_ready[0]["id"] if npu_ready else MODEL
            if npu_ready:
                self.assertFalse(
                    unsloth_failed(
                        v1(
                            "POST",
                            "install",
                            json={"recipe": "flm", "backend": "npu", "stream": False},
                        )
                    )
                )

            with v1(
                "POST",
                "pull",
                json={"model_name": model, "stream": True, "do_not_upgrade": True},
                stream=True,
            ) as response:
                events = parse_sse(response.iter_lines(decode_unicode=True))
            self.assertIn("complete", [n for n, _ in events], events[-3:])
            self.assertNotIn("error", [n for n, _ in events])

            options = v1("GET", f"models/{model}/options").json()["effective"]
            load_body = {"model_name": model, "ctx_size": 1024, "save_options": False}
            if "flm_args" in options:
                load_body["flm_args"] = options["flm_args"]
            loaded = v1("POST", "load", json=load_body)
            self.assertFalse(unsloth_failed(loaded), loaded.text)

            entry = next(
                e
                for e in v1("GET", "health").json()["all_models_loaded"]
                if e["model_name"] == model
            )
            self.assertTrue(entry.get("loaded", True))
            self.assertEqual(entry["recipe_options"]["ctx_size"], 1024)
            if npu_ready:
                self.assertEqual(entry["device"], "npu")

            chat = OpenAI(base_url=f"{root}/v1", api_key=key).chat.completions.create(
                model=model,
                messages=[{"role": "user", "content": "hi"}],
                max_tokens=4,
            )
            self.assertTrue(chat.choices)

            self.assertFalse(
                unsloth_failed(v1("POST", "unload", json={"model_name": model}))
            )
            self.assertFalse(unsloth_failed(v1("POST", "unload", json={})))
            self.assertEqual(
                requests.get(f"{root}/v1/health", timeout=10).status_code,
                401,
                "per-launch API key was not enforced",
            )


if __name__ == "__main__":
    parse_args()
    suite = unittest.TestSuite()
    loader = unittest.TestLoader()
    for case in (AnythingLLMFlows, UnslothFlows):
        suite.addTests(loader.loadTestsFromTestCase(case))
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
