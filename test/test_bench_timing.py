import argparse
import http.server
import json
from pathlib import Path
import subprocess
import tempfile
import threading
import time

CASES = [
    "usage-only",
    "backend-timings",
    "backend-durations",
    "no-counts",
    "incomplete",
    "framing",
    "late-zero",
    "cached",
    "coalesced",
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
        if self.path != "/api/v1/chat/completions":
            self.send_error(404)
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
            return
        if case == "framing":
            self.wfile.write(b'data:ping\r\n\r\ndata:{"choices":\r')
            self.wfile.flush()
            time.sleep(0.02)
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
        if case == "coalesced":
            packet = [
                delta(content="First batch"),
                delta(content="Second batch"),
                {"usage": USAGE},
                "[DONE]",
            ]
            self.wfile.write(
                "".join(
                    f"data: {x if isinstance(x, str) else json.dumps(x)}\n\n"
                    for x in packet
                ).encode()
            )
            return
        if case == "done-open":
            event({"timings": TIMINGS})
            event("[DONE]")
            time.sleep(1.3)
            return
        if case == "mixed":
            self.server.mixed_runs += 1
            event(delta(content="answer"))
            if self.server.mixed_runs % 2:
                event({"timings": TIMINGS})
            event("[DONE]")
            return
        if case in {"backend-timings", "backend-durations", "no-counts", "incomplete"}:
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
            if case != "incomplete":
                event("[DONE]")
            return
        event(delta(role="assistant", content=""))
        time.sleep(0.30)
        event(delta(reasoning_content="Thinking"))
        time.sleep(0.10)
        event(delta(content="Hello"))
        time.sleep(0.15)
        event(delta(content=" there"))
        time.sleep(0.18)
        event({"choices": [], "usage": USAGE})
        event("[DONE]")


def run(binary):
    with tempfile.TemporaryDirectory() as work, http.server.ThreadingHTTPServer(
        ("127.0.0.1", 0), Handler
    ) as server:
        server.mixed_runs = 0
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
                }
            ),
            encoding="utf-8",
        )
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()

        def bench(*options):
            result = subprocess.run(
                [
                    binary,
                    "--host",
                    "127.0.0.1",
                    "--port",
                    str(server.server_port),
                    "bench",
                    "test-model",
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
                timeout=30,
                check=False,
            )
            print(result.stdout, end="")
            assert result.returncode == 0, result.returncode
            return json.loads(output.read_text(encoding="utf-8"))

        try:
            data = bench("--runs", "2", "--response-log", str(responses))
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
            assert 230 < usage["ttft_ms"]["mean"] < 370, usage
            assert 155 < usage["pp_tps"]["mean"] < 245, usage
            assert 37 < logged["usage-only"]["tps"] < 63, logged
            assert (
                logged["usage-only"]["tps_method"] == "client_arrival_estimate"
            ), logged
            assert logged["usage-only"]["response"] == "Hello there", logged
            assert logged["usage-only"]["output_tokens"] == 21, logged
            backend = logged["backend-timings"]
            assert backend["tps"] == 123 and backend["pp_tps"] == 800, backend
            assert (
                backend["input_tokens"] == 60 and backend["output_tokens"] == 21
            ), backend
            durations = logged["backend-durations"]
            assert durations["tps"] == 200 and durations["pp_tps"] == 800, durations
            assert logged["no-counts"]["tps"] is None, logged
            assert "tps" not in results["no-counts"], results
            assert "tps" not in results["coalesced"], results
            assert "pp_tps" not in results["no-counts"], results
            assert results["incomplete"]["all_runs_failed"], results
            assert results["heartbeat-timeout"]["all_runs_failed"], results
            assert results["wire-error"]["all_runs_failed"], results
            assert results["done-open"]["duration_ms"]["max"] < 950, results[
                "done-open"
            ]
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
            matched = bench(
                "--runs", "2", "--scenarios", "mixed", "--compare", str(baseline)
            )
            matched_comparison = next(
                row
                for row in matched["models"][0]["comparison"]
                if row["scenario"] == "mixed"
            )
            assert matched_comparison["tps_pct_change"] == 0, matched_comparison

            server.mixed_runs = 1
            missing = bench(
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
            legacy = bench(
                "--runs", "1", "--scenarios", "mixed", "--compare", str(baseline)
            )
            legacy_comparison = next(
                row
                for row in legacy["models"][0]["comparison"]
                if row["scenario"] == "mixed"
            )
            assert legacy_comparison["status"] == "different_metrics", legacy_comparison
            assert legacy_comparison["tps_pct_change"] is None, legacy_comparison
        finally:
            server.shutdown()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--cli-binary", required=True)
    run(parser.parse_args().cli_binary)
