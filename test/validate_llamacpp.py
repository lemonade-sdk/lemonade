#!/usr/bin/env python3
"""
Validate a llama.cpp backend release against all "hot" llamacpp models.

Usage:
    python test/validate_llamacpp.py --backend cpu
    python test/validate_llamacpp.py --backend vulkan --logs-dir <dir>
    python test/validate_llamacpp.py --backend rocm --channel stable --logs-dir <dir>

This script expects `lemond` to already be running on the target port, in debug
mode (env `LEMONADE_CI_MODE=1`, or `log_level=debug`), with its stdout and stderr
saved as `lemond.stdout.log` / `lemond.stderr.log` inside `--logs-dir`.

GPU backends (vulkan, rocm, cuda, metal) REQUIRE `--logs-dir`: the per-model GPU
offload check scans those logs for llama-server's device lines (which lemond
captures and re-emits to its stdout), and the script exits 1 if the flag is
unset or no log file is found. Debug mode is required so the device lines,
raised to verbosity `-lv 4`, are actually emitted.

This script:
1. Queries `/api/v1/models?show_all=true` and selects models with recipe
   `llamacpp` and label `hot`
2. Installs the requested llamacpp backend via `POST /api/v1/install`
3. For each hot model, loads it with the requested backend, sends a
   `chat/completions` request, queries `/api/v1/stats`, and unloads it
4. Outputs a JSON results file for CI consumption
"""

import argparse
import glob
import json
import os
import re
import shutil
import sys
import tempfile

import requests

from utils.gpu_offload import (
    GPU_LOG_FILENAMES,
    gpu_offload_confirmed,
    read_new_log_text,
)
from utils.server_base import _auth_headers, unload_all_models, wait_for_server
from utils.test_models import PORT, TIMEOUT_DEFAULT

TIMEOUT_HEALTH = 60
TIMEOUT_INFERENCE = 1800  # 30 minutes; large models may need 60+ GB download
CHAT_PROMPT = [
    {"role": "user", "content": "What is 2+2? Reply in one sentence."},
]

# Token that must appear in the llama-server device log when a GPU backend
# actually runs on the GPU. Absence signals a silent CPU fallback.
GPU_DEVICE_TOKENS = {
    "vulkan": "Vulkan",
    "rocm": "ROCm",
    "cuda": "CUDA",
    "metal": "Metal",
}


def gpu_offload_patterns(gpu_token):
    """Device/offload lines that confirm llama-server placed work on the GPU.

    Either the device-selection line ("using device ROCm0") or
    a layer-offload line with a non-zero count (e.g., "offloaded 33/33 layers to GPU").
    Partial offload is acceptable.
    """
    return (
        re.compile(rf"using device {re.escape(gpu_token)}"),
        re.compile(r"offloaded\s+[1-9]\d*/\d+\s+layers to GPU"),
    )


def collect_server_logs(output_dir):
    """Collect Lemonade log files into the output directory."""
    os.makedirs(output_dir, exist_ok=True)
    temp_dir = tempfile.gettempdir()
    patterns = ["lemonade*.log", "lemond*.log", "lemonade-server*.log"]
    copied = []
    for pattern in patterns:
        for log_file in glob.glob(os.path.join(temp_dir, pattern)):
            dest = os.path.join(output_dir, os.path.basename(log_file))
            try:
                shutil.copy2(log_file, dest)
                size = os.path.getsize(dest)
                copied.append(f"{os.path.basename(log_file)} ({size} bytes)")
            except Exception as exc:
                print(f"  Warning: Failed to copy {log_file}: {exc}", flush=True)
    if copied:
        print(f"Collected server logs: {', '.join(copied)}", flush=True)
    else:
        print("No server log files found to collect.", flush=True)
    return copied


def request_json(method, url, timeout, **kwargs):
    """Perform an HTTP request and parse the JSON response when present."""
    auth_headers = _auth_headers()
    headers = {**(kwargs.get("headers") or {}), **auth_headers}
    request_kwargs = {**kwargs, "headers": headers}
    response = requests.request(method, url, timeout=timeout, **request_kwargs)
    body = {}
    if response.content:
        try:
            body = response.json()
        except ValueError:
            body = {"raw_text": response.text}
    return response, body


def require_running_server(base_url, port):
    """Wait for a running server and confirm the health endpoint responds."""
    wait_for_server(port=port, timeout=TIMEOUT_HEALTH)
    response, body = request_json(
        "GET",
        f"{base_url}/health",
        timeout=TIMEOUT_DEFAULT,
    )
    if response.status_code != 200:
        raise RuntimeError(
            f"Server health check failed: HTTP {response.status_code} - {body}"
        )
    print(
        f"Server is reachable on port {port} (status={body.get('status', 'unknown')})",
        flush=True,
    )


def get_hot_llamacpp_models(base_url):
    """Return the catalog entries for hot llamacpp models from the API."""
    response, body = request_json(
        "GET",
        f"{base_url}/models?show_all=true",
        timeout=TIMEOUT_DEFAULT,
    )
    if response.status_code != 200:
        raise RuntimeError(
            f"Failed to query model catalog: HTTP {response.status_code} - {body}"
        )

    hot_models = []
    for model in body.get("data", []):
        labels = model.get("labels", [])
        if model.get("recipe") == "llamacpp" and "hot" in labels:
            hot_models.append(model)

    hot_models.sort(key=lambda model: model["id"])
    return hot_models


def set_rocm_channel(base_url, channel):
    """Configure the ROCm channel in lemond via the internal config API."""
    print(f"Setting rocm_channel={channel} via /internal/set", flush=True)
    response, body = request_json(
        "POST",
        f"{base_url.rsplit('/api/v1', 1)[0]}/internal/set",
        timeout=TIMEOUT_DEFAULT,
        json={"rocm_channel": channel},
    )
    if response.status_code != 200:
        raise RuntimeError(
            f"Failed to set rocm_channel: HTTP {response.status_code} - {body}"
        )
    print(f"Params response: {body}", flush=True)


def install_backend(base_url, backend):
    """Install or update the requested llama.cpp backend through the API."""
    print(f"Installing llamacpp backend via /install: {backend}", flush=True)
    response, body = request_json(
        "POST",
        f"{base_url}/install",
        timeout=TIMEOUT_INFERENCE,
        json={"recipe": "llamacpp", "backend": backend, "stream": False},
    )
    if response.status_code != 200:
        raise RuntimeError(
            f"Backend install failed: HTTP {response.status_code} - {body}"
        )
    print(f"Install response: {body}", flush=True)


def unload_model(base_url, model_name=None):
    """Unload a specific model or all models."""
    payload = {}
    if model_name:
        payload["model_name"] = model_name
    response, body = request_json(
        "POST",
        f"{base_url}/unload",
        timeout=TIMEOUT_DEFAULT,
        json=payload,
    )
    if response.status_code not in (200, 404):
        print(
            f"  Warning: unload returned HTTP {response.status_code}: {body}",
            flush=True,
        )


def check_memory_used(loaded_model, size_gib):
    """Return (stats, error) for the loaded model's memory_used_bytes."""
    used = loaded_model.get("memory_used_bytes")
    print(f"  memory_used_bytes: {used}  size: {size_gib} GiB", flush=True)
    if sys.platform == "win32":  # DEBUG: temporary, remove before merge
        import subprocess, time

        pid = loaded_model.get("pid")
        ps = (
            f"(Get-Process -Id {pid}).WorkingSet64; "
            f"(Get-Counter '\\GPU Process Memory(pid_{pid}_*)\\*').CounterSamples"
            " | % { $_.Path + ' = ' + $_.CookedValue }; "
            "(Get-Counter '\\GPU Adapter Memory(*)\\*').CounterSamples"
            " | % { $_.Path + ' = ' + $_.CookedValue }"
        )
        for label in ("now", "after 10s"):
            if label != "now":
                time.sleep(10)
                health = requests.get(
                    f"http://127.0.0.1:{PORT}/api/v1/health", timeout=30
                ).json()
                again = [
                    m.get("memory_used_bytes")
                    for m in health.get("all_models_loaded", [])
                ]
                print(f"  DEBUG memory_used_bytes {label}: {again}", flush=True)
            out = subprocess.run(
                ["powershell", "-NoProfile", "-Command", ps],
                capture_output=True,
                text=True,
                timeout=120,
            )
            print(f"  DEBUG counters {label}:\n{out.stdout}{out.stderr}", flush=True)
    stats = {"memory_used_bytes": used, "size_gib": size_gib}
    if size_gib is None:
        return stats, None
    if used is None:
        return stats, "memory_used_bytes is null"
    if used <= size_gib * 2**30:
        return stats, f"memory_used_bytes {used} is not above size {size_gib} GiB"
    return stats, None


def test_model(base_url, model_name, backend, size_gib=None, max_tokens=50):
    """Send a chat/completions request and return (success, response_text, stats)."""
    print(f"  Loading model: {model_name} (backend={backend})", flush=True)
    memory_stats = {}
    memory_error = None
    if sys.platform == "win32":  # DEBUG: temporary
        import subprocess

        def sysmem(label):
            ps = (
                "(Get-Counter '\\Memory\\Available Bytes').CounterSamples[0].CookedValue; "
                "(Get-Counter '\\GPU Adapter Memory(*)\\Dedicated Usage').CounterSamples"
                " | % { $_.Path + ' = ' + $_.CookedValue }"
            )
            out = subprocess.run(
                ["powershell", "-NoProfile", "-Command", ps],
                capture_output=True,
                text=True,
                timeout=120,
            )
            print(f"  DEBUG sysmem {label}:\n{out.stdout}{out.stderr}", flush=True)

        sysmem("before load")
    try:
        load_resp, load_body = request_json(
            "POST",
            f"{base_url}/load",
            timeout=TIMEOUT_INFERENCE,
            json={"model_name": model_name, "llamacpp_backend": backend},
        )
        if load_resp.status_code != 200:
            return (
                False,
                f"Load failed: HTTP {load_resp.status_code} - {load_body}",
                {},
            )

        health_resp, health_body = request_json(
            "GET",
            f"{base_url}/health",
            timeout=TIMEOUT_DEFAULT,
        )
        if health_resp.status_code == 200:
            loaded = {
                model["model_name"]: model
                for model in health_body.get("all_models_loaded", [])
            }
            loaded_model = loaded.get(model_name, {})
            recipe_options = loaded_model.get("recipe_options", {})
            actual_backend = recipe_options.get("llamacpp_backend")
            if actual_backend and actual_backend != backend:
                return (
                    False,
                    f"Model loaded with backend '{actual_backend}' instead of '{backend}'",
                    {},
                )
            if sys.platform == "win32":  # DEBUG: temporary
                sysmem("after load")
            memory_stats, memory_error = check_memory_used(loaded_model, size_gib)
            if memory_error and sys.platform != "win32":  # DEBUG: temporary
                return False, memory_error, memory_stats

        print("  Sending chat/completions request...", flush=True)
        chat_resp, chat_body = request_json(
            "POST",
            f"{base_url}/chat/completions",
            timeout=TIMEOUT_INFERENCE,
            json={
                "model": model_name,
                "messages": CHAT_PROMPT,
                "max_completion_tokens": max_tokens,
            },
        )
        if chat_resp.status_code != 200:
            return False, f"HTTP {chat_resp.status_code}: {chat_body}", {}

        message = chat_body["choices"][0]["message"]
        content = message.get("content") or ""
        reasoning = message.get("reasoning_content") or ""
        combined = content + reasoning
        if not combined:
            return False, "Empty response (no content or reasoning_content)", {}

        if sys.platform == "win32":  # DEBUG: temporary
            sysmem("after inference")
            _, h = request_json("GET", f"{base_url}/health", timeout=TIMEOUT_DEFAULT)
            print(
                "  DEBUG memory_used_bytes after inference: "
                f"{[m.get('memory_used_bytes') for m in h.get('all_models_loaded', [])]}",
                flush=True,
            )
            if memory_error:
                return False, memory_error, memory_stats

        stats = dict(memory_stats)
        stats_resp, stats_body = request_json(
            "GET",
            f"{base_url}/stats",
            timeout=TIMEOUT_DEFAULT,
        )
        if stats_resp.status_code == 200:
            stats.update(stats_body)
            print(f"  Stats: {json.dumps(stats)}", flush=True)
        else:
            print(
                f"  Warning: stats returned HTTP {stats_resp.status_code}: {stats_body}",
                flush=True,
            )

        response_text = content if content else f"[reasoning] {reasoning}"
        return True, response_text, stats
    except (KeyError, IndexError, TypeError, ValueError) as exc:
        return False, f"Bad response format: {exc}", {}
    except requests.RequestException as exc:
        return False, f"Request failed: {exc}", {}
    finally:
        try:
            unload_model(base_url, model_name)
        except requests.RequestException as exc:
            print(f"  Warning: failed to unload {model_name}: {exc}", flush=True)


def main():
    parser = argparse.ArgumentParser(
        description="Validate a llama.cpp backend against hot Lemonade models"
    )
    parser.add_argument(
        "--backend",
        required=True,
        choices=[
            "vulkan",
            "rocm",
            "cuda",
            "cpu",
            "metal",
            "system",
        ],
        help="Backend to test (vulkan, rocm, cuda, cpu, metal, system)",
    )
    parser.add_argument(
        "--channel",
        default=None,
        choices=["stable", "nightly"],
        help="Channel for backends that support multiple releases (e.g. rocm)",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=PORT,
        help=f"Server port (default: {PORT})",
    )
    parser.add_argument(
        "--output",
        default=None,
        help="Path to write JSON results file",
    )
    parser.add_argument(
        "--skip-install",
        action="store_true",
        help="Skip backend installation step",
    )
    parser.add_argument(
        "--logs-dir",
        default=None,
        help=(
            "Directory (NOT a file path) where lemond's captured logs are saved as lemond.stdout.log and lemond.stderr.log."
            "REQUIRED for GPU backends: vulkan, rocm, cuda, metal. "
            "The GPU-offload check scans those logs and the script exits 1 if this is unset or no log file is found there."
        ),
    )
    parser.add_argument(
        "--lite",
        action="store_true",
        help="Lite mode: only test the smallest hot model",
    )
    args = parser.parse_args()

    # Label used for output filenames and artifact names
    label = f"{args.backend}-{args.channel}" if args.channel else args.backend

    base_url = f"http://localhost:{args.port}/api/v1"
    output_path = args.output or f"llamacpp_validation_{label}.json"

    require_running_server(base_url, args.port)

    if args.channel:
        set_rocm_channel(base_url, args.channel)

    print("Unloading all models for clean state...", flush=True)
    try:
        unload_all_models(port=args.port)
    except requests.RequestException as exc:
        print(f"Warning: failed to unload pre-existing models: {exc}", flush=True)

    hot_models = get_hot_llamacpp_models(base_url)
    print(f"Found {len(hot_models)} hot llamacpp models:", flush=True)
    for model in hot_models:
        print(f"  - {model['id']} ({model.get('size', '?')} GB)", flush=True)

    if not hot_models:
        print("ERROR: No hot llamacpp models found!", file=sys.stderr, flush=True)
        sys.exit(1)

    if args.lite and len(hot_models) > 1:
        smallest = min(hot_models, key=lambda m: m.get("size", float("inf")))
        print(
            f"Lite mode: testing only smallest model: "
            f"{smallest['id']} ({smallest.get('size', '?')} GB)",
            flush=True,
        )
        hot_models = [smallest]

    if not args.skip_install:
        install_backend(base_url, args.backend)

    results = []
    all_passed = True
    gpu_token = GPU_DEVICE_TOKENS.get(args.backend)
    gpu_patterns = gpu_offload_patterns(gpu_token) if gpu_token else None
    # llama-server's device lines are captured by lemond and re-emitted through
    # lemond's own logger, which writes to stdout. stderr is read too as a fallback.
    gpu_log_paths = (
        [os.path.join(args.logs_dir, name) for name in GPU_LOG_FILENAMES]
        if args.logs_dir
        else []
    )
    log_offsets = {path: 0 for path in gpu_log_paths}
    if gpu_token:
        if not args.logs_dir:
            print(
                f"ERROR: '{args.backend}' runs on the GPU, so --logs-dir is required "
                "to verify GPU offload.\n"
                f"Pass the DIRECTORY that holds lemond's captured logs.\n"
                "Make sure to start lemond in debug mode (set env LEMONADE_CI_MODE=1, or log_level=debug) "
                "with its output (stdout/stderr) saved into that directory, e.g.:\n"
                f"  lemond <cache_dir> --port {args.port} "
                "1><dir>/lemond.stdout.log 2><dir>/lemond.stderr.log\n"
                "Then re-run this script with: --logs-dir <dir>",
                file=sys.stderr,
                flush=True,
            )
            sys.exit(1)
        if not any(os.path.isfile(path) for path in gpu_log_paths):
            joined = " or ".join(os.path.basename(p) for p in gpu_log_paths)
            print(
                f"ERROR: --logs-dir is '{args.logs_dir}' but no {joined} was found "
                "there, so GPU offload cannot be verified.\n"
                f"Start lemond in debug mode (set env LEMONADE_CI_MODE=1, or "
                "log_level=debug) with its stdout/stderr saved into that directory, e.g.:\n"
                f"  lemond <cache_dir> --port {args.port} "
                f'1>{os.path.join(args.logs_dir, "lemond.stdout.log")} '
                f'2>{os.path.join(args.logs_dir, "lemond.stderr.log")}',
                file=sys.stderr,
                flush=True,
            )
            sys.exit(1)
    try:
        for model in hot_models:
            model_name = model["id"]
            print(f"\nTesting: {model_name}", flush=True)
            success, response_text, stats = test_model(
                base_url, model_name, args.backend, size_gib=model.get("size")
            )
            gpu_status = "N/A"
            if gpu_patterns is not None:
                log_chunk = ""
                for path in gpu_log_paths:
                    chunk, log_offsets[path] = read_new_log_text(
                        path, log_offsets[path]
                    )
                    log_chunk += chunk
                gpu_status = (
                    "PASS" if gpu_offload_confirmed(log_chunk, gpu_patterns) else "FAIL"
                )
            result = {
                "model": model_name,
                "pass": success,
                "gpu": gpu_status,
                "response": response_text,
                "input_tokens": stats.get("input_tokens", "N/A"),
                "output_tokens": stats.get("output_tokens", "N/A"),
                "time_to_first_token": stats.get("time_to_first_token", "N/A"),
                "tokens_per_second": stats.get("tokens_per_second", "N/A"),
                "memory_used_bytes": stats.get("memory_used_bytes"),
                "size_gib": stats.get("size_gib"),
            }
            results.append(result)
            status = "PASS" if success else "FAIL"
            print(f"  Inference: {status}  GPU Offload: {gpu_status}", flush=True)
            if gpu_status == "FAIL":
                print(
                    f"  [WARN] {model_name} on {label}: requested backend "
                    f"'{args.backend}' but no GPU device banner appeared in the "
                    "server logs for this model (possible silent CPU fallback).",
                    file=sys.stderr,
                    flush=True,
                )
            if not success:
                all_passed = False
                print(f"  Error: {response_text}", flush=True)
    finally:
        try:
            unload_all_models(port=args.port)
        except requests.RequestException as exc:
            print(f"Warning: failed to unload models during cleanup: {exc}", flush=True)
        if args.logs_dir:
            collect_server_logs(args.logs_dir)

    with open(output_path, "w", encoding="utf-8") as output_file:
        json.dump(results, output_file, indent=2)
    print(f"\nResults written to {output_path}", flush=True)

    print(f"\n{'=' * 60}", flush=True)
    passed = sum(1 for result in results if result["pass"])
    print(f"Results: {passed}/{len(results)} models passed", flush=True)
    for result in results:
        status = "PASS" if result["pass"] else "FAIL"
        print(f"  [{status}] {result['model']}", flush=True)
    print(f"{'=' * 60}", flush=True)

    if not all_passed:
        sys.exit(1)


if __name__ == "__main__":
    main()
