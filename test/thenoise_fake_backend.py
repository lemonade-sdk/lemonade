"""A stand-in for TheNoise's HTTP API, for testing Lemonade without a GPU.

It implements the surface Lemonade's thenoise backend talks to:

  GET  /health                    backend readiness (Lemonade polls this)
  POST /jobs/text2image           202 {"id","kind","status","model","created_at"}
  POST /jobs/edit                 202, same envelope, on a reference image
  GET  /jobs/{id}                 status, progress.stage, resolved, mime_type
  GET  /jobs/{id}/content         the encoded image, handed out once
  POST /jobs/{id}/cancel          {"status":"canceling"}, or 409 when terminal

Renders are serialized onto one worker, as the real TheNoise queue is. A render
takes `--render-seconds` and only stops early when a cancel arrives, so an image
whose request was merely abandoned keeps the worker busy and the next request
waits behind it. That is the failure this fake exists to make visible.

Counters are written to `--state` (or $FAKE_THENOISE_STATE) so a test can read
what the backend was actually asked to do, including whether a render was still
in flight when a call returned.

Run it standalone to poke at it:

    python3 test/thenoise_fake_backend.py --port 8080 --render-seconds 2
    curl -s -XPOST localhost:8080/jobs/text2image -d '{"prompt":"a cat"}'
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import sys
import threading
import time
import uuid
import zlib
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Optional


def png_bytes(width: int = 8, height: int = 8) -> bytes:
    """A real, small PNG: Lemonade's own image tests check the PNG signature."""

    def chunk(kind: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + kind
            + data
            + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
        )

    raw = b"".join(
        b"\x00" + bytes([(x * 32) % 256, 0, 0] * width) for x in range(height)
    )
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )


class Job:
    def __init__(self, kind: str, body: dict, render_seconds: float, mode: str) -> None:
        self.id = "job_" + uuid.uuid4().hex
        self.kind = kind
        self.body = body
        self.render_seconds = render_seconds
        self.created_at = time.time()
        self.status = "queued"
        self.stage = "queued"
        self.step = 0
        self.of = max(1, int(render_seconds * 10))
        self.error: Optional[str] = None
        self.cancel_requested = False
        self.terminal_at: Optional[float] = None
        width = body.get("width") or 64
        height = body.get("height") or 64
        self.resolved = {
            "mode": mode,
            "width": int(width),
            "height": int(height),
            "steps": body.get("steps"),
            "sampler": body.get("sampler"),
            "seed": body.get("seed", 0),
            "ref_method": "vision" if mode == "i2i" else None,
        }

    def snapshot(self) -> dict:
        out: dict[str, Any] = {
            "id": self.id,
            "kind": self.kind,
            "status": self.status,
            "model": "fake-thenoise",
            "created_at": self.created_at,
            "resolved": self.resolved,
            "progress": {"stage": self.stage, "step": self.step, "of": self.of},
        }
        if self.status == "completed":
            out["mime_type"] = "image/png"
        if self.error:
            out["error"] = self.error
        return out


class FakeTheNoise:
    """A single-worker job queue, like the backend this stands in for."""

    QUEUE_LIMIT = 4

    def __init__(self, render_seconds: float, state_path: Optional[str]) -> None:
        self.render_seconds = render_seconds
        self.state_path = state_path
        self.lock = threading.Condition()
        # Every thread publishes; the rename below must not race itself.
        self.publish_lock = threading.Lock()
        self.jobs: dict[str, Job] = {}
        self.queued: deque[str] = deque()
        self.worker: Optional[threading.Thread] = None
        self.current: Optional[str] = None
        self.counters = {
            "submits": 0,
            "submit_paths": [],
            "polls": 0,
            "cancels": 0,
            "content_served": 0,
            "renders_completed": 0,
            "renders_canceled": 0,
            "rejections": 0,
            "sync_requests": 0,
        }
        self.port = 0

    # -- state -----------------------------------------------------------
    def publish(self) -> None:
        if not self.state_path:
            return
        with self.lock:
            payload = {
                "port": self.port,
                "counters": dict(self.counters),
                "in_flight": self.current,
                "queued": list(self.queued),
                "jobs": {
                    k: v.snapshot()
                    | {
                        "terminal_at": v.terminal_at,
                        "cancel_requested": v.cancel_requested,
                    }
                    for k, v in self.jobs.items()
                },
            }
        with self.publish_lock:
            tmp = self.state_path + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(payload, f)
            os.replace(tmp, self.state_path)

    # -- queue -----------------------------------------------------------
    def submit(self, body: dict, mode: str) -> Job:
        job = Job("image", body, self.render_seconds, mode)
        with self.lock:
            if len(self.queued) >= self.QUEUE_LIMIT:
                self.counters["rejections"] += 1
                self.publish()
                raise OverflowError("job queue is full")
            self.jobs[job.id] = job
            self.queued.append(job.id)
            self.counters["submits"] += 1
            self.counters["submit_paths"].append(
                "/jobs/edit" if mode == "i2i" else "/jobs/text2image"
            )
            if self.worker is None:
                self.worker = threading.Thread(
                    target=self._work, name="fake-jobs", daemon=True
                )
                self.worker.start()
            self.lock.notify()
        self.publish()
        return job

    def cancel(self, job_id: str) -> bool:
        with self.lock:
            self.counters["cancels"] += 1
            job = self.jobs.get(job_id)
            if (
                job is None
                or job.status in ("completed", "failed", "canceled")
                or job.cancel_requested
            ):
                self.publish()
                return False
            job.cancel_requested = True
            if job.status == "queued":
                self.queued.remove(job_id)
                job.status = "canceled"
                job.stage = "canceled"
                job.terminal_at = time.time()
                self.counters["renders_canceled"] += 1
        self.publish()
        return True

    def _work(self) -> None:
        while True:
            with self.lock:
                self.lock.wait_for(lambda: bool(self.queued))
                job_id = self.queued.popleft()
                job = self.jobs[job_id]
                if job.cancel_requested:
                    job.status = "canceled"
                    job.stage = "canceled"
                    job.terminal_at = time.time()
                    self.counters["renders_canceled"] += 1
                    continue
                job.status = "running"
                job.stage = "loading"
                self.current = job_id
            self.publish()
            # One step per 100 ms: a real renderer checks its token per step.
            deadline = time.monotonic() + job.render_seconds
            canceled = False
            while time.monotonic() < deadline:
                time.sleep(0.1)
                with self.lock:
                    if job.cancel_requested:
                        canceled = True
                        break
                    job.stage = "sampling"
                    job.step = min(job.of, job.step + 1)
                self.publish()
            with self.lock:
                job.status = "canceled" if canceled else "completed"
                job.stage = job.status
                job.terminal_at = time.time()
                self.counters[
                    "renders_canceled" if canceled else "renders_completed"
                ] += 1
                self.current = None
            self.publish()


def make_handler(app: FakeTheNoise):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: Any) -> None:  # noqa: A002
            pass

        def _port(self) -> int:
            return int(self.server.server_address[1])  # type: ignore[index]

        def _send(self, status: int, body: bytes, content_type: str) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            try:
                self.wfile.write(body)
            except BrokenPipeError:
                pass

        def _json(self, status: int, payload: dict) -> None:
            self._send(status, json.dumps(payload).encode(), "application/json")

        def _body(self) -> dict:
            length = int(self.headers.get("Content-Length") or 0)
            if not length:
                return {}
            return json.loads(self.rfile.read(length) or b"{}")

        def do_GET(self) -> None:
            app.port = self._port()
            path = self.path.split("?")[0]
            if path == "/health":
                self._json(
                    200,
                    {
                        "status": "ok",
                        "models": ["fake-thenoise"],
                        "capabilities": {"image": True, "video": True},
                    },
                )
                return
            if path.startswith("/jobs/") and path.endswith("/content"):
                job_id = path[len("/jobs/") : -len("/content")]
                with app.lock:
                    job = app.jobs.get(job_id)
                    if job is None:
                        self._json(404, {"error": "unknown job"})
                        return
                    if job.status != "completed":
                        self._json(409, {"error": f"job is {job.status}"})
                        return
                    app.counters["content_served"] += 1
                app.publish()
                # The real content route hands the artifact out once.
                self._send(200, png_bytes(), "image/png")
                return
            if path.startswith("/jobs/"):
                job_id = path[len("/jobs/") :]
                with app.lock:
                    app.counters["polls"] += 1
                    job = app.jobs.get(job_id)
                    snapshot = job.snapshot() if job else None
                app.publish()
                if snapshot is None:
                    self._json(404, {"error": "unknown job"})
                    return
                self._json(200, snapshot)
                return
            if path == "/_test/state":
                with app.lock:
                    self._json(
                        200,
                        {
                            "counters": dict(app.counters),
                            "in_flight": app.current,
                            "queued": list(app.queued),
                            "jobs": {
                                k: v.snapshot() | {"terminal_at": v.terminal_at}
                                for k, v in app.jobs.items()
                            },
                        },
                    )
                return
            self._json(404, {"error": "not found"})

        def do_POST(self) -> None:
            app.port = self._port()
            path = self.path.split("?")[0]
            body = self._body()
            if path in ("/jobs/text2image", "/jobs/edit"):
                # A job's content route serves PNG bytes, so `out=json` is a
                # synchronous-only selector and the real server refuses it here.
                if body.get("out") not in (None, "png"):
                    with app.lock:
                        app.counters["rejections"] += 1
                    app.publish()
                    self._json(400, {"error": "out=json is synchronous only"})
                    return
                try:
                    job = app.submit(body, "i2i" if path.endswith("edit") else "t2i")
                except OverflowError:
                    self._json(429, {"error": "job queue is full"})
                    return
                self._json(
                    202,
                    {
                        "id": job.id,
                        "kind": "image",
                        "status": "queued",
                        "model": "fake-thenoise",
                        "created_at": job.created_at,
                    },
                )
                return
            if path in ("/text2image", "/edit"):
                # The synchronous endpoints Lemonade used to call. Nothing tells
                # these to stop, so a regression that goes back to them shows up
                # here as a request no cancel can reach.
                with app.lock:
                    app.counters["sync_requests"] += 1
                app.publish()
                time.sleep(app.render_seconds)
                self._json(200, {"b64_json": "c3luYw=="})
                return
            if path.startswith("/jobs/") and path.endswith("/cancel"):
                job_id = path[len("/jobs/") : -len("/cancel")]
                if app.cancel(job_id):
                    self._json(200, {"status": "canceling"})
                else:
                    self._json(409, {"error": "job not found or not cancellable"})
                return
            self._json(404, {"error": "not found"})

    return Handler


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="A fake TheNoise server.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument(
        "--render-seconds",
        type=float,
        default=float(os.environ.get("FAKE_THENOISE_RENDER_SECONDS", 3.0)),
    )
    parser.add_argument("--state", default=os.environ.get("FAKE_THENOISE_STATE"))
    # Lemonade launches a backend as `thenoise serve --dit ... --host ... --port ...`,
    # so accept and ignore the launcher's own arguments.
    parser.add_argument("rest", nargs="*")
    args, unknown = parser.parse_known_args(argv)
    _ = (args.rest, unknown)

    app = FakeTheNoise(args.render_seconds, args.state)
    httpd = ThreadingHTTPServer((args.host, args.port), make_handler(app))
    app.port = int(httpd.server_address[1])
    print(
        f"fake thenoise on http://{args.host}:{app.port} "
        f"(render {args.render_seconds}s)",
        file=sys.stderr,
        flush=True,
    )
    app.publish()
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
