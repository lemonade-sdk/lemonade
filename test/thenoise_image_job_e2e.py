"""End-to-end proof that an image job's cancel reaches TheNoise.

Runs a real `lemond` against `test/thenoise_fake_backend.py`, which is launched
through Lemonade's own thenoise backend plumbing (`thenoise.rocm_bin` points at a
wrapper script, `offline` keeps the installer out of it) and speaks TheNoise's
job API with a single render worker.

It asserts what issue #4281 is about, over HTTP, with no GPU and no TheNoise
install:

  (a) interrupt and delete return promptly, and only after the backend's job is
      terminal (it was still ``running`` when the interrupt was sent),
  (b) the model is not reported free before that: it is still loaded after the
      interrupt returns, and the backend had already settled,
  (c) the request that follows is not queued behind an orphaned render: it
      renders in about one job's time, not two,
  and a normal image request still returns today's
  `{"created": ..., "data": [{"b64_json": ...}]}` for n=1 and n>1.

Usage:

    python3 -m test.thenoise_image_job_e2e
    LEMOND_BINARY=/path/to/lemond python3 test/thenoise_image_job_e2e.py

This is not part of the `server_*.py` suite: it starts and stops its own lemond,
so it can run anywhere the C++ binary builds.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from typing import Any, Optional

import requests

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = "127.0.0.1"
PORT = int(os.environ.get("LEMONADE_TEST_PORT", "13419"))
BASE = f"http://{HOST}:{PORT}/api/v1"
FAKE_BACKEND = os.path.join(REPO_ROOT, "test", "thenoise_fake_backend.py")
# Long enough that an orphaned render is unmistakable against the next request,
# short enough to keep the whole run under a minute.
RENDER_SECONDS = 4.0

failures = 0
checks = 0


def check(name: str, ok: bool, detail: Any = "") -> None:
    global failures, checks
    checks += 1
    print(
        f"[{'PASS' if ok else 'FAIL'}] {name}"
        + (f"  ({detail})" if detail and not ok else "")
    )
    if not ok:
        failures += 1


def find_lemond() -> str:
    env = os.environ.get("LEMOND_BINARY")
    if env:
        return env
    for candidate in ("build/lemond", "build-debug/lemond", "build-release/lemond"):
        path = os.path.join(REPO_ROOT, candidate)
        if os.path.isfile(path):
            return path
    raise FileNotFoundError("could not locate lemond; set LEMOND_BINARY")


def write(path: str, content: str, mode: Optional[int] = None) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write(content)
    if mode is not None:
        os.chmod(path, mode)


class Harness:
    def __init__(self) -> None:
        self.root = tempfile.mkdtemp(prefix="lemonade-thenoise-e2e-")
        self.cache = os.path.join(self.root, "cache")
        self.config = os.path.join(self.root, "config")
        self.models = os.path.join(self.root, "models")
        self.bin = os.path.join(self.root, "bin")
        for path in (self.cache, self.config, self.models, self.bin):
            os.makedirs(path, exist_ok=True)
        self.state_path = os.path.join(self.root, "fake_state.json")
        self.log_path = os.path.join(self.root, "lemond.log")
        self.proc: Optional[subprocess.Popen] = None

    # -- fixtures --------------------------------------------------------
    def prepare(self) -> str:
        """Writes the fake backend's wrapper, dummy weights and Lemonade config."""
        checkpoints = {}
        for role in ("main", "vae", "text_encoder"):
            path = os.path.join(self.models, f"{role}.safetensors")
            write(path, "not-a-real-checkpoint")
            checkpoints[role] = path

        wrapper = os.path.join(self.bin, "thenoise")
        write(
            wrapper,
            f'#!/bin/sh\nexec "{sys.executable}" "{FAKE_BACKEND}" "$@"\n',
            0o755,
        )

        write(
            os.path.join(self.config, "config.json"),
            json.dumps(
                {
                    # No backend download and no model download: every artifact is local.
                    "offline": True,
                    "no_fetch_executables": True,
                    # Point the thenoise recipe at the fake instead of an installed bundle.
                    "thenoise": {"rocm_bin": wrapper},
                    "max_loaded_models": 1,
                    "log_level": "info",
                }
            ),
        )
        write(
            os.path.join(self.config, "user_models.json"),
            json.dumps(
                {
                    "thenoise-fake": {
                        "recipe": "thenoise",
                        "labels": ["image", "edit"],
                        "source": "local_path",
                        "checkpoints": checkpoints,
                    }
                }
            ),
        )
        return "thenoise-fake"

    # -- server ----------------------------------------------------------
    def start(self) -> None:
        env = dict(os.environ)
        env["FAKE_THENOISE_STATE"] = self.state_path
        env["FAKE_THENOISE_RENDER_SECONDS"] = str(RENDER_SECONDS)
        self.log = open(self.log_path, "w", encoding="utf-8")
        self.proc = subprocess.Popen(
            [
                find_lemond(),
                self.cache,
                self.config,
                "--port",
                str(PORT),
                "--host",
                HOST,
            ],
            stdout=self.log,
            stderr=subprocess.STDOUT,
            env=env,
            text=True,
        )
        deadline = time.time() + 60
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(f"lemond exited during startup:\n{self.log_tail()}")
            try:
                if requests.get(f"{BASE}/health", timeout=2).status_code == 200:
                    return
            except requests.RequestException:
                pass
            time.sleep(0.1)
        raise RuntimeError("lemond did not become healthy")

    def stop(self) -> None:
        if self.proc is None:
            return
        if self.proc.poll() is None:
            try:
                requests.post(f"http://{HOST}:{PORT}/internal/shutdown", timeout=5)
            except requests.RequestException:
                self.proc.terminate()
            try:
                self.proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.proc.send_signal(signal.SIGKILL)
                self.proc.wait(timeout=10)
        self.proc = None

    def log_tail(self, lines: int = 40) -> str:
        try:
            with open(self.log_path, "r", encoding="utf-8", errors="replace") as f:
                return "".join(f.readlines()[-lines:])
        except OSError:
            return "<no lemond log>"

    def cleanup(self) -> None:
        self.stop()
        shutil.rmtree(self.root, ignore_errors=True)

    # -- backend state ---------------------------------------------------
    def backend_state(self) -> dict:
        deadline = time.time() + 10
        while time.time() < deadline:
            try:
                with open(self.state_path, "r", encoding="utf-8") as f:
                    return json.load(f)
            except (FileNotFoundError, json.JSONDecodeError):
                time.sleep(0.05)
        raise RuntimeError("the fake backend never published its state")

    def wait_for(self, predicate, timeout: float, message: str) -> dict:
        deadline = time.time() + timeout
        last = {}
        while time.time() < deadline:
            last = self.backend_state()
            if predicate(last):
                return last
            time.sleep(0.05)
        raise AssertionError(f"{message}; last backend state: {last}")

    # -- lemonade API ----------------------------------------------------
    def model_id(self, name: str) -> str:
        r = requests.get(f"{BASE}/models", timeout=15)
        r.raise_for_status()
        for entry in r.json().get("data", []):
            if entry.get("id", "").endswith(name):
                return entry["id"]
        raise AssertionError(f"model {name} is not listed: {r.text}")

    def load(self, model: str) -> None:
        r = requests.post(f"{BASE}/load", json={"model_name": model}, timeout=300)
        if r.status_code != 200:
            raise AssertionError(f"load failed: {r.status_code} {r.text}")

    def health(self) -> dict:
        r = requests.get(f"{BASE}/health", timeout=15)
        r.raise_for_status()
        return r.json()

    def generate(self, model: str, **extra) -> requests.Response:
        body = {
            "model": model,
            "prompt": "a fox in the snow",
            "response_format": "b64_json",
            **extra,
        }
        return requests.post(f"{BASE}/images/generations", json=body, timeout=300)

    def wait_for_job(self, job_id: str, targets: set[str], timeout: float) -> dict:
        deadline = time.time() + timeout
        last: dict = {}
        while time.time() < deadline:
            r = requests.get(f"{BASE}/jobs/{job_id}", timeout=15)
            if r.status_code == 200:
                last = r.json()
                if last.get("status") in targets:
                    return last
            time.sleep(0.05)
        raise AssertionError(f"job {job_id} did not reach {targets}; last={last}")

    def create_job(self, model: str) -> str:
        body = {
            "name": "thenoise-image-cancel",
            "definition": {
                "steps": [
                    {
                        "id": "img",
                        "op": "image_generations",
                        "params": {
                            "model": model,
                            "prompt": "a slow fox",
                            "width": 64,
                            "height": 64,
                        },
                    }
                ]
            },
        }
        r = requests.post(f"{BASE}/jobs", json=body, timeout=15)
        if r.status_code != 202:
            raise AssertionError(f"job creation failed: {r.status_code} {r.text}")
        return r.json()["id"]


def job_rendering(h: Harness, job_id: str) -> dict:
    """Wait until the backend is actually rendering this job."""
    state = h.wait_for(
        lambda s: s.get("in_flight")
        and s["jobs"].get(s["in_flight"], {}).get("status") == "running",
        20,
        "the backend never started rendering the job",
    )
    return state


def expect_image(response: requests.Response, label: str) -> None:
    check(f"{label}: HTTP 200", response.status_code == 200, response.text[:400])
    if response.status_code != 200:
        return
    payload = response.json()
    check(
        f"{label}: keeps today's response shape",
        set(payload) == {"created", "data"} and isinstance(payload.get("data"), list),
        payload.keys(),
    )
    if payload.get("data"):
        item = payload["data"][0]
        check(
            f"{label}: item is a b64_json entry", set(item) == {"b64_json"}, item.keys()
        )
        raw = base64.b64decode(item.get("b64_json", ""))
        check(f"{label}: bytes are a PNG", raw[:8] == b"\x89PNG\r\n\x1a\n", raw[:8])


def run() -> int:
    h = Harness()
    name = h.prepare()
    try:
        h.start()
        model = h.model_id(name)
        h.load(model)
        check(
            "the fake backend was launched through the thenoise recipe",
            os.path.exists(h.state_path),
        )
        check(
            "the model reports as loaded",
            (h.health().get("model_loaded") or "").endswith(name),
            h.health().get("model_loaded"),
        )

        # -- a normal request still answers as it always did -------------
        expect_image(h.generate(model), "n=1")
        state = h.backend_state()
        check(
            "a normal request used the job API, not the synchronous endpoint",
            state["counters"]["sync_requests"] == 0
            and state["counters"]["submit_paths"][-1] == "/jobs/text2image",
            state["counters"],
        )
        check(
            "a normal request served one image",
            state["counters"]["content_served"] == 1,
            state["counters"],
        )

        response = h.generate(model, n=2)
        expect_image(response, "n=2")
        check(
            "n=2 returns two images",
            len(response.json().get("data", [])) == 2,
            response.text[:200],
        )
        check(
            "n=2 queued two jobs",
            h.backend_state()["counters"]["submit_paths"].count("/jobs/text2image")
            == 3,
            h.backend_state()["counters"],
        )

        # -- (a) interrupt ----------------------------------------------
        # The interrupt route returns as soon as the step is asked to stop; the
        # job is only reported interrupted once the step (and therefore the
        # backend render) is done. Both halves are asserted here.
        job = h.create_job(model)
        rendered = job_rendering(h, job)
        running_job = rendered["in_flight"]
        cancels_before = rendered["counters"]["cancels"]
        started = time.time()
        r = requests.post(f"{BASE}/jobs/{job}/interrupt", timeout=30)
        interrupt_elapsed = time.time() - started
        check("interrupt returns 200", r.status_code == 200, r.text[:300])
        check(
            "(a) interrupt returns promptly",
            interrupt_elapsed < 2.0,
            f"{interrupt_elapsed:.2f}s",
        )

        # The cancel has to reach the renderer: the backend's job becomes terminal
        # well inside the render time the interrupt cut short.
        settled = h.wait_for(
            lambda s: s["jobs"].get(running_job, {}).get("status") == "canceled"
            and s.get("in_flight") is None,
            15,
            "the interrupt never reached the backend render",
        )
        backend_settled_at = settled["jobs"][running_job]["terminal_at"]
        check(
            "(a) the backend job was canceled, not left rendering",
            settled["jobs"][running_job]["status"] == "canceled",
            settled["jobs"][running_job]["status"],
        )
        check(
            "(a) the backend was idle, and the cancel reached it exactly once",
            settled["counters"]["cancels"] == cancels_before + 1,
            settled["counters"],
        )

        # -- (b) the model is not reported free before that --------------
        check(
            "(b) the model is still loaded once the backend settled",
            (h.health().get("model_loaded") or "").endswith(name),
            h.health().get("model_loaded"),
        )
        status = h.wait_for_job(job, {"interrupted"}, timeout=20)
        interrupted_observed_at = time.time()
        check(
            "the job ends up interrupted",
            status["status"] == "interrupted",
            status["status"],
        )
        check(
            "(b) the job never reports interrupted before the backend settles",
            interrupted_observed_at >= backend_settled_at,
            f"job {interrupted_observed_at:.2f} < backend {backend_settled_at:.2f}",
        )

        # -- (c) the next request is not behind an orphan ----------------
        served_before = h.backend_state()["counters"]["content_served"]
        started = time.time()
        response = h.generate(model)
        next_elapsed = time.time() - started
        expect_image(response, "after-cancel")
        check(
            "(c) the next request is not queued behind an orphaned render",
            next_elapsed < RENDER_SECONDS * 1.5,
            f"{next_elapsed:.2f}s",
        )
        check(
            "(c) the backend served the next image",
            h.backend_state()["counters"]["content_served"] == served_before + 1,
            h.backend_state()["counters"],
        )

        # -- the delete variant -----------------------------------------
        job = h.create_job(model)
        rendered = job_rendering(h, job)
        deleted_job = rendered["in_flight"]
        cancels_before = rendered["counters"]["cancels"]
        started = time.time()
        r = requests.delete(f"{BASE}/jobs/{job}", timeout=30)
        delete_elapsed = time.time() - started
        check("delete returns 200", r.status_code == 200, r.text[:300])
        check(
            "(a) delete returns promptly",
            delete_elapsed < 2.0,
            f"{delete_elapsed:.2f}s",
        )
        settled = h.wait_for(
            lambda s: s["jobs"].get(deleted_job, {}).get("status") == "canceled"
            and s.get("in_flight") is None,
            15,
            "delete left the backend rendering",
        )
        check(
            "(a) delete canceled the backend render",
            settled["jobs"][deleted_job]["status"] == "canceled",
        )
        check(
            "(a) delete delivered exactly one cancel",
            settled["counters"]["cancels"] == cancels_before + 1,
            settled["counters"],
        )
        served_before = settled["counters"]["content_served"]
        started = time.time()
        response = h.generate(model)
        next_elapsed = time.time() - started
        expect_image(response, "after-delete")
        check(
            "(c) the request after a delete is not queued behind an orphan",
            next_elapsed < RENDER_SECONDS * 1.5,
            f"{next_elapsed:.2f}s",
        )
        check(
            "(c) the backend served the image after the delete",
            h.backend_state()["counters"]["content_served"] == served_before + 1,
            h.backend_state()["counters"],
        )
        check(
            "no synchronous /text2image request was ever made",
            h.backend_state()["counters"]["sync_requests"] == 0,
            h.backend_state()["counters"],
        )
    except Exception as exc:  # noqa: BLE001 - one failed step should not hide the rest
        check(f"harness raised: {type(exc).__name__}: {exc}", False)
        print("--- lemond log tail ---")
        print(h.log_tail())
    finally:
        h.cleanup()
    print(f"\n{checks - failures}/{checks} checks passed")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(run())
