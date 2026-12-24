import argparse
import http.server
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time

CASES = [
    "usage-only",
    "backend-timings",
    "backend-durations",
    "single-token",
    "no-counts",
    "incomplete",
    "framing",
    "late-zero",
    "cached",
    "heartbeat-timeout",
    "done-open",
    "wire-error",
    "mixed",
]
USAGE = {"prompt_tokens": 60, "completion_tokens": 21, "total_tokens": 81}
TIMINGS = {
    "prompt_n": 40,
    "prompt_ms": 50,
    "prompt_per_second": 800,
    "predicted_n": 21,
    "predicted_per_second": 123,
}


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass

    def reply(self, body):
        payload = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        if self.path == "/api/v1/models/test-model":
            self.reply({"id": "test-model", "recipe": "llamacpp", "downloaded": True})
        elif self.path == "/api/v1/models/test-embed":
            self.reply(
                {
                    "id": "test-embed",
                    "recipe": "llamacpp",
                    "downloaded": True,
                    "labels": ["embeddings"],
                }
            )
        elif self.path == "/api/v1/system-info":
            self.reply(
                {"recipes": {"llamacpp": {"backends": {"cpu": {"state": "installed"}}}}}
            )
        elif self.path == "/api/v1/health":
            self.reply({"status": "ok", "version": "test"})
        else:
            self.send_error(404)

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path in {"/api/v1/load", "/api/v1/unload"}:
            self.reply({})
            return
        if self.path == "/api/v1/embeddings":
            body = {"data": [{"embedding": [0.25, 0.75]}]}
            if request["input"] == ["with-usage"]:
                body["usage"] = {"prompt_tokens": 30, "total_tokens": 40}
            self.reply(body)
            return
        if self.path != "/api/v1/chat/completions":
            self.send_error(404)
            return
        if self.headers.get("Authorization") != "Bearer bench-test-key":
            self.send_error(401, "benchmark request must carry the CLI key")
            return
        case = request["messages"][0]["content"]
        if request.get("stream") is not True:
            self.send_error(400, "streaming must be requested")
            return
        if request.get("stream_options", {}).get("include_usage") is not True:
            self.send_error(400, "usage must be requested")
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        try:
            self.stream_case(case)
        except (BrokenPipeError, ConnectionResetError):
            if case not in {"heartbeat-timeout", "done-open", "wire-error"}:
                raise

    def stream_case(self, case):
        def event(value):
            data = value if isinstance(value, str) else json.dumps(value)
            self.wfile.write(f"data: {data}\n\n".encode())
            self.wfile.flush()

        def delta(**fields):
            return {"choices": [{"delta": fields}]}

        if case == "heartbeat-timeout":
            for _ in range(10):
                self.wfile.write(b": heartbeat\n\n")
                self.wfile.flush()
                time.sleep(0.15)
            event({"timings": TIMINGS})
            event("[DONE]")
            return
        if case == "wire-error":
            self.wfile.write(b"event:error\r\ndata:backend error text\r\n\r\n")
            event({"timings": TIMINGS})
            event("[DONE]")
            return
        if case == "framing":
            self.wfile.write(b'data:ping\r\n\r\ndata:{"choices":\r')
            self.wfile.flush()
            self.wfile.write(b'\ndata:[{"delta":{"content":"framed"}}]}\r\n\r\n')
            self.wfile.write(
                b'data:{"timings":{"predicted_per_second":123}}\r\rdata:[DONE]\r\r'
            )
            return
        if case == "late-zero":
            event(delta(reasoning_content="Thinking"))
            event(
                delta(
                    tool_calls=[
                        {
                            "index": 0,
                            "id": "call",
                            "function": {"name": "lookup", "arguments": "{"},
                        }
                    ]
                )
            )
            event(delta(tool_calls=[{"index": 0, "function": {"arguments": "}"}}]))
            event({"timings": {"predicted_n": 21.0, "predicted_ms": 100}})
            event(
                {
                    "usage": {"prompt_tokens": 60.0, "completion_tokens": 0},
                    "timings": {"predicted_ms": None},
                }
            )
            event("[DONE]")
            return
        if case == "cached":
            event(delta(content="answer"))
            event(
                {
                    "usage": {
                        "prompt_tokens": 1000,
                        "prefill_duration_ttft": 0.05,
                        "prompt_tokens_details": {"cached_tokens": 960},
                    }
                }
            )
            event("[DONE]")
            return
        if case == "done-open":
            event({"timings": TIMINGS})
            event("[DONE]")
            self.server.release_done_open.wait()
            return
        if case == "mixed":
            self.server.mixed_runs += 1
            event(delta(content="answer"))
            if self.server.mixed_runs % 2:
                event({"timings": TIMINGS})
            event("[DONE]")
            return
        if case in {
            "backend-timings",
            "backend-durations",
            "single-token",
            "no-counts",
            "incomplete",
        }:
            event(delta(content="Hello there"))
            if case == "backend-timings":
                event({"timings": TIMINGS, "usage": USAGE})
            if case == "backend-durations":
                event(
                    {
                        "timings": {
                            "prompt_n": 40,
                            "prompt_ms": 50,
                            "predicted_n": 20,
                            "predicted_ms": 100,
                        },
                        "usage": USAGE,
                    }
                )
            if case == "single-token":
                time.sleep(0.005)
                event(delta(content=" there"))
                event(
                    {
                        "timings": {
                            "prompt_n": 40,
                            "prompt_ms": 50,
                            "predicted_n": 1,
                            "predicted_per_second": 0,
                            "predicted_ms": 0.001,
                        },
                        "usage": {
                            "prompt_tokens": 60,
                            "completion_tokens": 1,
                            "total_tokens": 61,
                        },
                    }
                )
            if case != "incomplete":
                event("[DONE]")
            return
        event(delta(role="assistant", content=""))
        event(delta(reasoning_content="Thinking"))
        event(delta(content="Hello"))
        event(delta(content=" there"))
        event({"choices": [], "usage": USAGE})
        event("[DONE]")


def run(binary):
    with tempfile.TemporaryDirectory() as work, http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), Handler
    ) as server:
        server.mixed_runs = 0
        server.release_done_open = threading.Event()
        scenarios = Path(work) / "scenarios.json"
        output = Path(work) / "results.json"
        responses = Path(work) / "responses.jsonl"
        scenarios.write_text(
            json.dumps(
                {
                    "scenarios": [
                        {"name": case, "messages": [{"role": "user", "content": case}]}
                        for case in CASES
                    ]
                    + [
                        {"name": case, "category": "embed", "input": [case]}
                        for case in ("with-usage", "without-usage")
                    ],
                }
            ),
            encoding="utf-8",
        )
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        env = os.environ.copy()
        env.pop("LEMONADE_ADMIN_API_KEY", None)

        def bench(*options, model_name="test-model"):
            result = subprocess.run(
                [
                    binary,
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(server.server_port),
                    "--api-key",
                    "bench-test-key",
                    "bench",
                    model_name,
                    "--no-memory",
                    "--no-reload",
                    "--scenario-file",
                    str(scenarios),
                    "--timeout",
                    "1",
                    "--json",
                    "--output",
                    str(output),
                    *options,
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                env=env,
                timeout=30,
                check=False,
            )
            print(result.stdout, end="")
            assert result.returncode == 0, result.returncode
            return json.loads(output.read_text(encoding="utf-8")), result.stdout

        try:
            data, stdout = bench("--runs", "2", "--response-log", str(responses))
            model = data["models"][0]
            assert model["metrics_version"] == 2, model
            results = {case["name"]: case for case in model["results"][0]["scenarios"]}
            logged = {
                row["scenario"]: row
                for row in map(
                    json.loads, responses.read_text(encoding="utf-8").splitlines()
                )
            }
            usage = results["usage-only"]
            assert usage["ttft_ms"]["method"] == "client_ttft", usage
            assert usage["pp_tps"]["method"] == "client_ttft", usage
            assert logged["usage-only"]["response"] == "Hello there", logged
            assert logged["usage-only"]["output_tokens"] == 21, logged
            backend = logged["backend-timings"]
            assert backend["tps"] == 123 and backend["pp_tps"] == 800, backend
            assert (
                backend["input_tokens"] == 60 and backend["output_tokens"] == 21
            ), backend
            durations = logged["backend-durations"]
            assert durations["tps"] == 200 and durations["pp_tps"] == 800, durations
            single = logged["single-token"]
            assert (
                single["tps"] is None
                and single["output_tokens"] == 1
                and single["ttft_ms"] == 50
            ), single
            assert "tps" not in results["single-token"], results["single-token"]
            assert logged["no-counts"]["tps"] is None, logged
            assert "tps" not in results["no-counts"], results
            assert "pp_tps" not in results["no-counts"], results
            assert results["incomplete"]["all_runs_failed"], results
            assert results["heartbeat-timeout"]["all_runs_failed"], results
            assert results["wire-error"]["all_runs_failed"], results
            assert results["wire-error"]["failed_runs"] == 2, results["wire-error"]
            assert stdout.count("Benchmark run failed: backend error text") == 2, stdout
            assert results["done-open"]["failed_runs"] == 0, results["done-open"]
            assert (
                logged["framing"]["tps"] == 123
                and logged["framing"]["response"] == "framed"
            ), logged
            late = logged["late-zero"]
            assert (
                late["tps"] == 210
                and late["output_tokens"] == 21
                and late["input_tokens"] == 60
            ), late
            assert late["reasoning_content"] == "Thinking", late
            assert late["tool_calls"][0]["function"] == {
                "name": "lookup",
                "arguments": "{}",
            }, late
            assert logged["cached"]["pp_tps"] == 800, logged["cached"]
            mixed = results["mixed"]
            assert mixed["tps"]["mean"] == 123 and mixed["tps"]["samples"] == 1, mixed
            assert (
                mixed["pp_tps"]["mean"] == 800 and mixed["pp_tps"]["samples"] == 1
            ), mixed
            assert mixed["failed_runs"] == 0, mixed

            baseline = Path(work) / "baseline.json"
            baseline.write_text(json.dumps(data), encoding="utf-8")
            matched, _ = bench(
                "--runs", "2", "--scenarios", "mixed", "--compare", str(baseline)
            )
            matched_comparison = next(
                row
                for row in matched["models"][0]["comparison"]
                if row["scenario"] == "mixed"
            )
            assert matched_comparison["tps_pct_change"] == 0, matched_comparison

            server.mixed_runs = 1
            missing, _ = bench(
                "--runs", "1", "--scenarios", "mixed", "--compare", str(baseline)
            )
            missing_comparison = next(
                row
                for row in missing["models"][0]["comparison"]
                if row["scenario"] == "mixed"
            )
            assert missing_comparison["tps_pct_change"] is None, missing_comparison

            model.pop("metrics_version")
            baseline.write_text(json.dumps(data), encoding="utf-8")
            legacy, _ = bench(
                "--runs", "1", "--scenarios", "mixed", "--compare", str(baseline)
            )
            legacy_comparison = next(
                row
                for row in legacy["models"][0]["comparison"]
                if row["scenario"] == "mixed"
            )
            assert legacy_comparison["status"] == "different_metrics", legacy_comparison
            assert legacy_comparison["tps_pct_change"] is None, legacy_comparison

            embed, _ = bench(
                "--runs", "1", "--scenarios", "embed", model_name="test-embed"
            )
            embeddings = {
                case["name"]: case
                for case in embed["models"][0]["results"][0]["scenarios"]
            }
            measured = embeddings["with-usage"]
            assert measured["output_tokens"] == 40, measured
            assert measured["tps"]["method"] == "request_duration", measured
            assert measured["tps"]["samples"] == 1, measured
            assert math.isclose(
                measured["tps"]["mean"], 40000 / measured["duration_ms"]["mean"]
            ), measured
            assert "tps" not in embeddings["without-usage"], embeddings
        finally:
            server.release_done_open.set()
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli-binary", required=True)
    run(parser.parse_args().cli_binary)
