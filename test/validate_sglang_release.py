#!/usr/bin/env python3
"""
Release test of sglang:rocm with its suggested model on Strix Halo (gfx1151).

Usage:
    python test/validate_sglang_release.py --logs-dir <dir> [--output <file>]

It runs only on request: the model is 43 GB, too much for every pull request,
and the run takes about five minutes once it is downloaded. It expects `lemond` already running on
LEMONADE_TEST_PORT with sglang:rocm installable, in debug mode (env
`LEMONADE_CI_MODE=1`), with its output saved as `lemond.stdout.log` /
`lemond.stderr.log` in `--logs-dir`.

The model, Qwen4-35B-A3B-W4A16-SGLang, is loaded with its catalog options
(W4A16 MoE); its `mtp` label makes Lemonade add MTP with ReplaySSM. The test
checks that:
1. the lemonade-sglang-rocm plugin applied in the server's processes,
2. greedy answers to fixed questions are right,
3. SGLang accepts MTP drafts: its average accept length reaches
   --min-accept-length,
4. one stream and four streams decode at least --min-tps and --min-tps-4,
5. greedy output with MTP matches the model loaded again with merge_args off,
   which leaves out Lemonade's MTP defaults: token logprobs agree until the
   outputs first differ, and there the token MTP chose is one the reference
   also ranked near its own choice.
   Verifying three tokens at once rounds differently from decoding one, so
   long outputs part at a near tie even with upstream SGLang's kernels; a
   wrong draft acceptance would put MTP's tokens far below the reference's.
The kernels themselves are checked against upstream SGLang by the plugin's
own tests in lemonade-sdk/sglang-build.
"""

import argparse
import concurrent.futures
import json
import math
import os
import re
import shlex
import statistics
import sys
import time

import requests

from utils.server_base import (
    _auth_headers,
    get_model_options,
    load_model,
    unload_all_models,
)
from utils.test_models import PORT, TIMEOUT_DEFAULT

MODEL = "Qwen4-35B-A3B-W4A16-SGLang"
TIMEOUT_LOAD = 3600  # a first run downloads 43 GB
TIMEOUT_INSTALL = 1800
TIMEOUT_REQUEST = 600
BASE_URL = f"http://localhost:{PORT}/api/v1"
LOG_FILES = ("lemond.stdout.log", "lemond.stderr.log")
PLUGIN_LINE = re.compile(r"lemonade-sglang-rocm (\S+) on (gfx\w+): applied (.+)")

QUESTIONS = [
    ("What is the capital of France? Answer with one word.", "paris"),
    ("What is 17 multiplied by 23? Reply with the number only.", "391"),
    ("Which chemical element has the symbol Fe? Reply with one word.", "iron"),
]
EQUIVALENCE_PROMPTS = [question for question, _ in QUESTIONS] + [
    "Explain in one paragraph how a bicycle's gears change the effort of pedalling.",
    "Write a Python function that returns the n-th Fibonacci number iteratively.",
    "Describe the water cycle for a ten-year-old.",
    "List five tips for writing clear technical documentation.",
    "Summarize the plot of Romeo and Juliet in a few sentences.",
    "What are the main differences between TCP and UDP?",
    "Write a haiku about autumn rain, then explain its imagery.",
    "How does a hash table handle collisions? Give two strategies.",
    "Give a short recipe for pancakes.",
    "Explain what a GPU does differently from a CPU.",
    "Write a SQL query that finds the three highest-paid employees per department.",
    "Why is the sky blue? Answer in a short paragraph.",
]
EQUIVALENCE_TOKENS = 128
# In nats, measured on a Radeon 8060S over these prompts. Logprobs of the same
# token differ by at most 0.04 on average between the two paths. Where outputs
# part, MTP's token was a median 0.25 and at most 1.75 below the reference's
# choice; with only the plugin's required features, so upstream kernels, a
# median 0.19 and at most 0.88. Swapping kernels alone moves choices by up to 1.1.
MAX_LOGPROB_DRIFT = 0.1
MAX_MEDIAN_GAP = 0.5
MAX_GAP = 3.0
SPEED_TOKENS = 192


def chat(prompt, max_tokens):
    """Greedy text and, per token, its logprob and the five likeliest tokens."""
    response = requests.post(
        f"{BASE_URL}/chat/completions",
        json={
            "model": MODEL,
            "messages": [{"role": "user", "content": prompt}],
            "temperature": 0,
            "max_tokens": max_tokens,
            "logprobs": True,
            "top_logprobs": 5,
        },
        headers=_auth_headers(),
        timeout=TIMEOUT_REQUEST,
    )
    response.raise_for_status()
    choice = response.json()["choices"][0]
    return choice["message"]["content"] or "", choice["logprobs"]["content"]


def compare(with_mtp, reference):
    """Mean logprob difference where both chose the same tokens, and where they
    first differ, how far MTP's token was below the reference's choice.

    An empty sample proves nothing. Where one output stops first, the logprobs
    do not list its end-of-text token, so that gap counts as unbounded."""
    if not with_mtp or not reference:
        return math.inf, 0, math.inf
    chosen = [t["token"] for t in with_mtp]
    expected = [t["token"] for t in reference]
    shorter = min(len(chosen), len(expected))
    agreed = next(
        (i for i, (a, b) in enumerate(zip(chosen, expected)) if a != b),
        shorter,
    )
    drift = (
        statistics.fmean(
            abs(with_mtp[i]["logprob"] - reference[i]["logprob"]) for i in range(agreed)
        )
        if agreed
        else 0.0
    )
    if len(chosen) == len(expected) == agreed:
        return drift, None, None
    if agreed == shorter:
        return drift, agreed, math.inf
    top = {t["token"]: t["logprob"] for t in reference[agreed]["top_logprobs"]}
    gap = max(top.values()) - top.get(chosen[agreed], float("-inf"))
    return drift, agreed, gap


def stream_decode_rate(index, max_tokens):
    """Tokens per second after the first, for one streamed greedy request."""
    prompt = (
        f"List the integers from {100 + index} to 900 in order, one per line. "
        "Do not abbreviate."
    )
    start = time.perf_counter()
    first = last = None
    usage = {}
    with requests.post(
        f"{BASE_URL}/chat/completions",
        json={
            "model": MODEL,
            "messages": [{"role": "user", "content": prompt}],
            "stream": True,
            "stream_options": {"include_usage": True},
            "temperature": 0,
            "max_tokens": max_tokens,
        },
        headers=_auth_headers(),
        timeout=TIMEOUT_REQUEST,
        stream=True,
    ) as response:
        response.raise_for_status()
        for line in response.iter_lines():
            if not line.startswith(b"data:"):
                continue
            value = line[5:].strip()
            if value == b"[DONE]":
                break
            chunk = json.loads(value)
            usage = chunk.get("usage") or usage
            for choice in chunk.get("choices") or []:
                delta = choice.get("delta") or {}
                if delta.get("content") or delta.get("reasoning_content"):
                    last = time.perf_counter()
                    first = first or last
    tokens = usage.get("completion_tokens") or 0
    if tokens < 2 or first is None or last <= first:
        raise RuntimeError(f"No measurable stream: {usage}")
    return {
        "tokens": tokens,
        "seconds": time.perf_counter() - start,
        "decode_tps": (tokens - 1) / (last - first),
    }


def loaded_model():
    health = requests.get(
        f"{BASE_URL}/health", headers=_auth_headers(), timeout=TIMEOUT_DEFAULT
    ).json()
    return next(m for m in health["all_models_loaded"] if m["model_name"] == MODEL)


def speculative(launch_command):
    return any(arg.startswith("--speculative-") for arg in launch_command) or (
        "--enable-linear-replayssm-spec" in launch_command
    )


def average_accept_length():
    """SGLang's average MTP accept length, read from the backend process."""
    backend = loaded_model()["backend_url"].rstrip("/").removesuffix("/v1")
    info = requests.get(f"{backend}/get_server_info", timeout=TIMEOUT_DEFAULT).json()
    return info["internal_states"][0].get("avg_spec_accept_length")


def log_size(logs_dir):
    return {
        name: os.path.getsize(os.path.join(logs_dir, name))
        for name in LOG_FILES
        if os.path.exists(os.path.join(logs_dir, name))
    }


def new_log_text(logs_dir, sizes):
    text = ""
    for name, offset in sizes.items():
        with open(
            os.path.join(logs_dir, name), encoding="utf-8", errors="replace"
        ) as f:
            f.seek(offset)
            text += f.read()
    return text


def install_backend():
    """sglang:rocm is experimental: its models are listed only once it is installed."""
    response = requests.post(
        f"{BASE_URL}/install",
        json={"recipe": "sglang", "backend": "rocm", "stream": False},
        headers=_auth_headers(),
        timeout=TIMEOUT_INSTALL,
    )
    if response.status_code != 200:
        raise RuntimeError(f"Installing sglang:rocm failed: {response.text}")


def load(options):
    unload_all_models()
    started = time.perf_counter()
    response = load_model(MODEL, timeout=TIMEOUT_LOAD, **options)
    if response.status_code != 200:
        raise RuntimeError(f"Loading {MODEL} failed: {response.text}")
    return time.perf_counter() - started


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--logs-dir", required=True, help="Where lemond's logs are")
    parser.add_argument("--output", help="Write the results here as JSON")
    parser.add_argument("--min-accept-length", type=float, default=1.8)
    parser.add_argument("--min-tps", type=float, default=85.0)
    parser.add_argument("--min-tps-4", type=float, default=160.0)
    args = parser.parse_args()

    results = {"model": MODEL, "checks": {}}
    failures = []

    def check(name, ok, detail):
        results["checks"][name] = {"ok": bool(ok), "detail": detail}
        print(f"{'PASS' if ok else 'FAIL'}: {name}: {detail}", flush=True)
        if not ok:
            failures.append(name)

    install_backend()
    defaults = get_model_options(MODEL)["defaults"]
    catalog = {key: defaults[key] for key in ("ctx_size", "sglang_args")}
    results["catalog_options"] = catalog

    sizes = log_size(args.logs_dir)
    results["load_seconds_mtp"] = load(catalog)
    launch = loaded_model()["launch_command"]
    check(
        "loaded with MTP and ReplaySSM",
        "NEXTN" in launch and "--enable-linear-replayssm-spec" in launch,
        shlex.join(launch[1:]),
    )
    applied = PLUGIN_LINE.findall(new_log_text(args.logs_dir, sizes))
    check(
        "plugin applied",
        bool(applied),
        applied[-1][2] if applied else f"no plugin line in {args.logs_dir}",
    )

    for question, expected in QUESTIONS:
        answer, _ = chat(question, 32)
        check(f"answer: {question}", expected in answer.lower(), answer.strip()[:120])

    with_mtp = {
        prompt: chat(prompt, EQUIVALENCE_TOKENS) for prompt in EQUIVALENCE_PROMPTS
    }

    # The first batch of each size compiles its kernels.
    stream_decode_rate(99, 32)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda i: stream_decode_rate(i, 32), range(90, 94)))
    single = [stream_decode_rate(i, SPEED_TOKENS)["decode_tps"] for i in range(3)]
    single_tps = sorted(single)[1]
    check("one stream decode tok/s", single_tps >= args.min_tps, round(single_tps, 1))
    started = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        runs = list(
            pool.map(lambda i: stream_decode_rate(i, SPEED_TOKENS), range(4, 8))
        )
    four_tps = sum(run["tokens"] for run in runs) / (time.perf_counter() - started)
    check("four streams tok/s", four_tps >= args.min_tps_4, round(four_tps, 1))

    accept = average_accept_length()
    check(
        "MTP accept length",
        accept is not None and accept >= args.min_accept_length,
        None if accept is None else round(accept, 2),
    )

    results["load_seconds_plain"] = load(dict(catalog, merge_args=False))
    launch = loaded_model()["launch_command"]
    check("loaded without MTP", not speculative(launch), shlex.join(launch[1:]))
    results["outputs"] = {}
    gaps = []
    for prompt in EQUIVALENCE_PROMPTS:
        reference = chat(prompt, EQUIVALENCE_TOKENS)
        results["outputs"][prompt] = {"mtp": with_mtp[prompt][0], "plain": reference[0]}
        drift, differs_at, gap = compare(with_mtp[prompt][1], reference[1])
        detail = f"mean logprob drift {drift:.3f}"
        if differs_at is not None:
            gaps.append(gap)
            detail += (
                f", first differs at token {differs_at}, {gap:.2f} below the reference"
            )
        check(
            f"greedy output without MTP: {prompt[:40]}",
            drift <= MAX_LOGPROB_DRIFT and (differs_at is None or gap <= MAX_GAP),
            detail,
        )
    median_gap = statistics.median(gaps) if gaps else 0.0
    check(
        "MTP parts from the reference only at near ties",
        median_gap <= MAX_MEDIAN_GAP,
        f"{len(gaps)} of {len(EQUIVALENCE_PROMPTS)} outputs part, median {median_gap:.2f} below",
    )
    unload_all_models()

    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            json.dump(results, f, indent=2)
    if failures:
        print(f"{len(failures)} check(s) failed", flush=True)
        return 1
    print("All release checks passed", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
