#!/usr/bin/env python3
"""Opt-in real-backend Ultra test. No reload unless --setup was requested."""

import argparse
import concurrent.futures
import json
import os
import threading
import time
import urllib.error
import urllib.request


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", required=True)
    parser.add_argument("--base-url", default="http://127.0.0.1:13305")
    parser.add_argument("--subagents", type=int, choices=(1, 2, 3), default=3)
    parser.add_argument(
        "--setup",
        action="store_true",
        help="Explicitly load/reload this model for Ultra",
    )
    parser.add_argument(
        "--ctx-size", type=int, help="llama.cpp per-slot context, only with --setup"
    )
    parser.add_argument("--probe-tokens", type=int, default=512)
    parser.add_argument(
        "--mcp", action="store_true", help="Also exercise the public MCP tool"
    )
    args = parser.parse_args()
    if args.ctx_size is not None and not args.setup:
        parser.error("--ctx-size requires --setup")
    base = args.base_url.rstrip("/")
    headers = {"Content-Type": "application/json"}
    if os.environ.get("LEMONADE_API_KEY"):
        headers["Authorization"] = "Bearer " + os.environ["LEMONADE_API_KEY"]

    def request(path, body=None):
        data = None if body is None else json.dumps(body).encode()
        req = urllib.request.Request(base + path, data=data, headers=headers)
        try:
            return urllib.request.urlopen(req, timeout=3600)
        except urllib.error.HTTPError as error:
            raise RuntimeError(
                f"{path}: {error.code}: {error.read().decode(errors='replace')}"
            ) from error

    def post(path, body):
        with request(path, body) as response:
            return json.load(response)

    if args.setup:
        body = {"model_name": args.model, "ultra_subagents": args.subagents}
        if args.ctx_size is not None:
            body["ctx_size"] = args.ctx_size
        print("Explicit load:", post("/api/v1/load", body), flush=True)

    def stream(body):
        events, arrivals, calls, text = [], [], [], []
        usage = final = None
        done = False
        start = time.monotonic()
        with request("/api/v1/chat/completions", body) as response:
            for raw in response:
                line = raw.decode("utf-8").strip()
                if not line.startswith("data:"):
                    continue
                payload = line[5:].strip()
                if payload == "[DONE]":
                    done = True
                    break
                chunk = json.loads(payload)
                if "error" in chunk:
                    raise RuntimeError(str(chunk["error"]))
                now = time.monotonic()
                meta = chunk.get("x_lemonade_ultra")
                if isinstance(meta, dict):
                    if "event" in meta:
                        events.append((now, meta))
                    else:
                        final = meta
                if isinstance(chunk.get("usage"), dict):
                    usage = chunk["usage"]
                for choice in chunk.get("choices", []):
                    delta = choice.get("delta", {})
                    if delta.get("content") or delta.get("reasoning_content"):
                        arrivals.append(now)
                    text.append(delta.get("content") or "")
                    calls.extend(delta.get("tool_calls") or [])
        if not done:
            raise RuntimeError("Incomplete SSE: missing [DONE]")
        return {
            "arrivals": arrivals,
            "events": events,
            "usage": usage,
            "final": final,
            "calls": calls,
            "text": "".join(text),
            "seconds": time.monotonic() - start,
        }

    def body(prompt):
        return {
            "model": args.model,
            "messages": [{"role": "user", "content": prompt}],
            "stream": True,
            "stream_options": {"include_usage": True},
        }

    # Probe the configured backend directly via ordinary chat streams before
    # testing model-directed delegation. A serial server must not pass merely
    # because all client requests were submitted at once.
    lanes = args.subagents + 1
    barrier = threading.Barrier(lanes)

    def probe(index):
        query = body(
            f"Stream {index}: write a long numbered list of distinct short technical facts. "
            "Continue listing until the output limit; do not conclude early."
        )
        query.update(enable_thinking=False, max_tokens=args.probe_tokens)
        barrier.wait()
        return stream(query)

    start = time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(max_workers=lanes) as pool:
        results = list(pool.map(probe, range(lanes)))
    elapsed = time.monotonic() - start
    if any(len(r["arrivals"]) < 2 for r in results):
        raise RuntimeError(
            "Insufficient visible chunks to establish concurrent decoding"
        )
    lo = max(r["arrivals"][0] for r in results)
    hi = min(r["arrivals"][-1] for r in results)
    # Require each stream to make progress while every stream is live. This is
    # external evidence of interleaving, not a hardware kernel trace.
    overlap = max(0.0, hi - lo)
    interleaved = [sum(lo <= t <= hi for t in r["arrivals"]) for r in results]
    tokens = [
        r["usage"].get("completion_tokens") if r["usage"] else None for r in results
    ]
    print(
        json.dumps(
            {
                "probe_lanes": lanes,
                "common_output_interval_seconds": overlap,
                "chunks_in_common_interval": interleaved,
                "seconds": elapsed,
                "aggregate_wall_tokens_per_second": (
                    sum(tokens) / elapsed
                    if all(isinstance(t, int) for t in tokens)
                    else None
                ),
            },
            indent=2,
        ),
        flush=True,
    )
    if overlap <= 0 or min(interleaved) < 2:
        raise RuntimeError(
            "Backend did not demonstrate concurrent stream progress; do not claim parallel Ultra support"
        )

    roles = ["planner", "reviewer", "critic"][: args.subagents]
    query = body(
        "Design a bounded producer-consumer queue with shutdown and cancellation. "
        f"Use your Ultra delegate tool early to start {args.subagents} independent specialist tasks "
        f"with these roles: {', '.join(roles)}. Work on the implementation while they run, "
        "then join their reports and finalize a concise, correct design."
    )
    query.update(x_lemonade_thinking="ultra", enable_thinking=True)
    result = stream(query)
    meta = result["final"]
    starts = [e for _, e in result["events"] if e["event"] == "worker_started"]
    ends = [e for _, e in result["events"] if e["event"] == "worker_completed"]
    print(
        json.dumps(
            {
                "started": starts,
                "completed": ends,
                "ultra": meta,
                "aggregate_usage": result["usage"],
                "seconds": result["seconds"],
            },
            indent=2,
        ),
        flush=True,
    )
    if (
        not meta
        or len(starts) < args.subagents
        or len(ends) < args.subagents
        or meta.get("failed")
    ):
        raise RuntimeError(
            "Model did not successfully execute the requested delegation test"
        )
    if result["calls"] or not result["text"].strip():
        raise RuntimeError("Unexpected public tool calls or missing final answer")
    if args.mcp:
        envelope = post(
            "/mcp",
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "tools/call",
                "params": {
                    "name": "lemonade_think_ultra",
                    "arguments": {
                        "model": args.model,
                        "messages": [
                            {
                                "role": "user",
                                "content": "Explain how to avoid deadlocks with two locks.",
                            }
                        ],
                    },
                },
            },
        )
        if "error" in envelope or envelope.get("result", {}).get("isError", True):
            raise RuntimeError(f"MCP Ultra failed: {envelope}")
        print("Public MCP Ultra: PASS", flush=True)
    print(
        "PASS: concurrent output progress and model-directed Ultra delegation",
        flush=True,
    )


if __name__ == "__main__":
    main()
