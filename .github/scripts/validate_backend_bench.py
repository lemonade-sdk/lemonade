#!/usr/bin/env python3
"""
Lemonade nightly backend perf regression runner.

Uses `lemonade bench` against each tracked fork's prebuilt binary.
The fork binary is downloaded, then routed into lemond via
`lemonade config set llamacpp.<backend>_bin <dir>` (done by the workflow
before lemond starts). lemond then serves --backend <backend> from that
binary instead of downloading its own. There is no LEMONADE_*_BIN env var.

Usage:
  python .github/scripts/validate_backend_bench.py --forks src/cpp/resources/benchmark_forks.json --output ci/results
  python .github/scripts/validate_backend_bench.py --fork-filter llamacpp-rocm-nightly --model-filter Qwen3.5-4B-GGUF
  python .github/scripts/validate_backend_bench.py --fork-filter llamacpp-rocm-nightly --dry-run
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path

IS_WINDOWS = platform.system() == "Windows"
BACKEND_VERSIONS_PATH = Path("src/cpp/resources/backend_versions.json")
LEMOND_BACKEND_VERSIONS_PATH = Path("build/resources/backend_versions.json")
SCENARIO_FILE = Path("src/cpp/resources/bench_scenarios.json")
# ctx window -> scenarios run at it. Forks override via "scenario_ctx".
SCENARIO_CTX = {
    4096: ["context-4k"],
    32768: ["context-32k"],
}
WARMUP_RUNS = 1
MEASUREMENT_RUNS = 3
THRESHOLDS = {
    "tps_warn": -0.05,
    "tps_critical": -0.15,
    "ttft_warn": +0.10,
}
# Pre-fix bench runs divided a one-token reply by the clamped 1 us decode
# interval, producing exactly this TPS value.
LEGACY_CLAMPED_TPS = 1_000_000.0


# ---------------------------------------------------------------------------
# Utilities
# ---------------------------------------------------------------------------


def get_therock_ver() -> str:
    """Read therock major.minor from backend_versions.json — mirrors llamacpp_server.cpp."""
    data = json.loads(BACKEND_VERSIONS_PATH.read_text())
    v = data["therock"]["version"].lstrip("v").split(".")
    return ".".join(v[:2])


def gh_api(path: str, token: str | None = None) -> dict:
    url = f"https://api.github.com/{path.lstrip('/')}"
    headers = {
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
    }
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.loads(r.read())


def resolve_latest_version(
    repo: str,
    token: str | None,
    tag_prefix: str = "",
    pinned: str = "",
    fallback: str = "",
) -> str:
    if pinned:
        return pinned
    if tag_prefix:
        releases = gh_api(f"repos/{repo}/releases?per_page=10", token)
        for r in releases:
            if r["tag_name"].startswith(tag_prefix):
                return r["tag_name"]
        raise RuntimeError(f"No release with prefix {tag_prefix!r} in {repo}")
    try:
        # /releases/latest can be a binary-less semver tag; require assets so a
        # binary-less tag is never picked. Prefer a stable release, else newest bNNNN.
        releases = gh_api(f"repos/{repo}/releases?per_page=20", token)
        for r in releases:
            if not r.get("draft") and not r.get("prerelease") and r.get("assets"):
                return r["tag_name"]
        for r in releases:
            tag = r.get("tag_name", "")
            if (
                not r.get("draft")
                and r.get("assets")
                and tag.startswith("b")
                and tag[1:].isdigit()
            ):
                return tag
    except Exception as e:
        if fallback:
            print(
                f"  [WARN] Could not resolve latest release for {repo} ({e}); using fallback {fallback}"
            )
            return fallback
        raise
    if fallback:
        print(
            f"  [WARN] No suitable release found for {repo}; using fallback {fallback}"
        )
        return fallback
    raise RuntimeError(f"No suitable release found for {repo}")


def download_file(url: str, dest: Path, token: str | None = None) -> None:
    print(f"  Downloading {url}")
    headers = {}
    parsed = urllib.parse.urlparse(url)
    host = (parsed.hostname or "").lower()
    if token and (host == "github.com" or host.endswith(".github.com")):
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(url, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=300) as r, open(dest, "wb") as f:
            shutil.copyfileobj(r, f)
    except urllib.error.HTTPError as e:
        raise RuntimeError(f"Download failed ({e.code}): {url}") from e


def _ensure_executable(root: Path) -> None:
    """chmod +x every regular file under root (Linux/macOS only).

    zipfile.extractall drops the Unix execute bit, so the extracted
    llama-server is not runnable and lemond's exec() fails with EACCES ->
    /load returns HTTP 500. lemond's own installer chmods 0755 after extract
    (backend_utils.cpp); mirror that here.
    """
    if IS_WINDOWS:
        return
    for p in root.rglob("*"):
        if p.is_file():
            p.chmod(p.stat().st_mode | 0o755)


def extract_archive(archive: Path, dest: Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    if archive.suffix == ".zip" or archive.name.endswith(".zip"):
        with zipfile.ZipFile(archive) as z:
            z.extractall(dest)
    elif ".tar" in archive.name:
        with tarfile.open(archive) as t:
            t.extractall(dest)
    else:
        raise RuntimeError(f"Unknown archive format: {archive}")

    _ensure_executable(dest)


def find_binary(install_dir: Path, exe_name: str) -> Path | None:
    for p in install_dir.rglob(exe_name):
        if p.is_file():
            return p
    return None


def find_lemonade_bin() -> str:
    # CI sets LEMONADE_EXE from the locate step
    if os.environ.get("LEMONADE_EXE"):
        return os.environ["LEMONADE_EXE"]
    # CI artifacts (build job path)
    for c in [
        Path("build/Release/lemonade.exe"),
        Path("build/lemonade"),
        Path("build/Release/lemonade"),
    ]:
        if c.exists():
            return str(c)
    # Local dev: lemonade_server install has the C++ CLI
    if IS_WINDOWS:
        local = (
            Path(os.environ.get("LOCALAPPDATA", ""))
            / "lemonade_server/bin/lemonade.exe"
        )
        if local.exists():
            return str(local)
    return "lemonade"


# ---------------------------------------------------------------------------
# Registry
# ---------------------------------------------------------------------------


def get_models_from_registry(
    base_url: str, recipe: str = "llamacpp", require_hot: bool = True
) -> list[str]:
    """Live-registry models for `recipe`. Production forks want the curated hot
    set; experimental forks (require_hot=False) take every model on their recipe,
    so a new hrx model needs only a server_models.json entry."""
    try:
        req = urllib.request.Request(f"{base_url}/api/v1/models?show_all=true")
        with urllib.request.urlopen(req, timeout=30) as r:
            data = json.loads(r.read())
        models = [
            m["id"]
            for m in data.get("data", [])
            if m.get("recipe") == recipe
            and (not require_hot or "hot" in m.get("labels", []))
        ]
        return sorted(models)
    except Exception as e:
        print(f"  [WARN] Could not fetch models from registry: {e}")
        return []


# ---------------------------------------------------------------------------
# Binary acquisition
# ---------------------------------------------------------------------------


def resolve_binary_url(fork: dict, version: str) -> str:
    key = "binary_url_windows" if IS_WINDOWS else "binary_url_linux"
    url = fork.get(key, "")
    if not url:
        return ""
    arch = fork.get("arch")
    if not arch:
        raise RuntimeError(
            f"Fork {fork.get('fork_id')} is missing required 'arch' field in benchmark_forks.json"
        )
    therock_ver = ""
    if "{therock_ver}" in url and BACKEND_VERSIONS_PATH.exists():
        therock_ver = get_therock_ver()
    url = url.replace("{version}", version)
    url = url.replace("{arch}", arch)
    if therock_ver:
        url = url.replace("{therock_ver}", therock_ver)
    else:
        url = url.replace("-{therock_ver}", "").replace("{therock_ver}", "")
    return url


def install_fork_binary(
    fork: dict, version: str, binaries_dir: Path, token: str | None, dry_run: bool
) -> Path | None:
    fork_id = fork["fork_id"]
    exe_name = fork["binary_exe_windows"] if IS_WINDOWS else fork["binary_exe_linux"]
    if not exe_name:
        print(f"  [skip] No binary for this platform")
        return None

    # One slot per fork — overwrite on version change, no disk accumulation
    install_dir = binaries_dir / fork_id
    version_file = install_dir / "version.txt"
    installed_version = (
        version_file.read_text().strip() if version_file.exists() else None
    )

    if installed_version == version:
        binary_path = find_binary(install_dir, exe_name)
        if binary_path and binary_path.exists():
            print(f"  [cache] {version} already installed: {binary_path}")
            # Binaries cached by an earlier run may predate the chmod fix (or
            # were extracted without the exec bit), so lemond's exec() would
            # fail with EACCES -> /load 500. Re-ensure the bit on the cache hit.
            _ensure_executable(install_dir)
            return binary_path

    url = resolve_binary_url(fork, version)
    if not url:
        print(f"  [skip] No binary URL for {fork_id} on this platform")
        return None

    if dry_run:
        print(f"  [dry-run] Would download: {url}")
        return install_dir / exe_name

    if installed_version and installed_version != version:
        print(f"  Replacing {installed_version} → {version}")
        shutil.rmtree(install_dir, ignore_errors=True)

    staging_dir = binaries_dir / f"{fork_id}.staging"
    shutil.rmtree(staging_dir, ignore_errors=True)
    staging_dir.mkdir(parents=True, exist_ok=True)

    archive_path = staging_dir / url.split("/")[-1]
    download_file(url, archive_path, token)
    print(f"  Extracting to {staging_dir}")
    extract_archive(archive_path, staging_dir)
    archive_path.unlink()

    if install_dir.exists():
        shutil.rmtree(install_dir)
    staging_dir.rename(install_dir)
    version_file.write_text(version)

    binary_path = find_binary(install_dir, exe_name)
    if not binary_path:
        raise RuntimeError(f"Binary {exe_name!r} not found in {install_dir}")
    print(f"  Installed: {binary_path}")
    return binary_path


ROCM_VERSION_RE = re.compile(r"\*\*ROCm Version\*\*:\s*(\S+)")
ROCM_VERSION_FILES = (
    Path(".info/version"),
    Path("share/rocm/version"),
    Path("version"),
)


def resolve_rocm_version(
    fork: dict, version: str, binary_path: Path, binaries_dir: Path, token: str | None
) -> str | None:
    if fork.get("install_as", fork["backend"]) == "vulkan":
        return None

    try:
        body = gh_api(f"repos/{fork['repo']}/releases/tags/{version}", token).get(
            "body"
        )
        m = ROCM_VERSION_RE.search(body or "")
        if m:
            return m.group(1)
    except Exception as e:
        print(
            f"  [WARN] Could not read release notes for {fork['repo']}@{version}: {e}"
        )

    # These builds carry no bundled runtime; lemond supplies its pinned TheRock one.
    # Prefer the pin shipped with the running lemond release over the checkout's.
    url_key = "binary_url_windows" if IS_WINDOWS else "binary_url_linux"
    if "{therock_ver}" in fork.get(url_key, ""):
        for pin_file in (LEMOND_BACKEND_VERSIONS_PATH, BACKEND_VERSIONS_PATH):
            if pin_file.exists():
                data = json.loads(pin_file.read_text())
                return data["therock"]["version"].lstrip("v")

    install_dir = (binaries_dir / fork["fork_id"]).resolve()
    d = binary_path.resolve().parent
    while d == install_dir or install_dir in d.parents:
        for rel in ROCM_VERSION_FILES:
            f = d / rel
            if f.is_file():
                line = f.read_text(errors="replace").strip().splitlines()
                if line and line[0].strip():
                    return line[0].strip()
        if d == install_dir:
            break
        d = d.parent
    return None


# ---------------------------------------------------------------------------
# Bench runner
# ---------------------------------------------------------------------------


def install_backend(base_url: str, recipe: str, backend: str) -> None:
    """Install backend via POST /install — mirrors validate_llamacpp.py:install_backend()."""
    print(f"  Installing backend {recipe}/{backend} via /install...")
    data = json.dumps({"recipe": recipe, "backend": backend, "stream": False}).encode()
    req = urllib.request.Request(
        f"{base_url}/api/v1/install",
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=1800) as r:
            body = json.loads(r.read())
            print(f"  Install response: {body.get('status', 'ok')}")
    except urllib.error.HTTPError as e:
        body = e.read().decode()
        raise RuntimeError(f"Backend install failed ({e.code}): {body}") from e


def merge_bench_outputs(base: dict | None, incoming: dict) -> dict:
    """Merge per-ctx bench outputs by appending results per model."""
    if base is None:
        return incoming
    base_models = {m.get("model"): m for m in base.get("models", [])}
    for m in incoming.get("models", []):
        name = m.get("model")
        if name in base_models:
            base_models[name].setdefault("results", []).extend(m.get("results", []))
        else:
            base.setdefault("models", []).append(m)
    return base


def run_bench(
    fork: dict,
    version: str,
    binary_path: Path,
    model: str,
    output_file: Path,
    compare_file: Path | None,
    dry_run: bool,
    lemonade_bin: str,
    rocm_version: str | None = None,
) -> dict | None:
    backend = fork["backend"]
    # bench_as: the real llamacpp backend key lemond recognises for --backend.
    # llamacpp exposes {system, cuda, vulkan, rocm, cpu} — "rocm-nightly" and
    # "rocm-gfx11" are NOT backend keys (nightly/stable are rocm *channels*), so
    # forks declare install_as to map to the real key. The fork binary itself is
    # routed via `lemonade config set llamacpp.<key>_bin <dir>` (done by the
    # workflow before lemond starts); there is no LEMONADE_*_BIN env var —
    # lemond never reads one.
    bench_as = fork.get("install_as", backend)

    if not SCENARIO_FILE.exists():
        raise RuntimeError(f"{SCENARIO_FILE} not found — run from the repo root")

    ctx_groups = fork.get("scenario_ctx") or SCENARIO_CTX

    recipe = fork.get("recipe", "llamacpp")
    cfg_section = fork.get("config_section", recipe)
    print(
        f"    backend key: {bench_as}  (binary routed via {cfg_section}.{bench_as}_bin)"
    )
    output_file.parent.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()

    # One bench invocation per ctx group, then merge.
    merged = None
    for ctx_size, group_scenarios in sorted(ctx_groups.items()):
        group_out = output_file.with_suffix(f".ctx{ctx_size}.json")
        cmd = [
            lemonade_bin,
            "bench",
            model,
            "--backend",
            bench_as,
            "--scenarios",
            *group_scenarios,
            "--runs",
            str(MEASUREMENT_RUNS),
            "--warmup",
            str(WARMUP_RUNS),
            "--auto-pull",
            "--json",
            "--output",
            str(group_out),
            "--scenario-file",
            str(SCENARIO_FILE),
            "--ctx-size",
            str(ctx_size),
        ]
        if compare_file and compare_file.exists():
            cmd += ["--compare", str(compare_file)]

        print(f"    cmd (ctx={ctx_size}): {' '.join(cmd)}")
        if dry_run:
            print("    [dry-run] skipping execution")
            continue

        print("    [running — streaming output below]", flush=True)
        proc = subprocess.Popen(
            cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        )
        for line in proc.stdout:
            print(f"    {line}", end="", flush=True)
        proc.wait()

        if proc.returncode != 0:
            print(
                f"    [ERROR] lemonade bench failed (ctx={ctx_size}, exit {proc.returncode})"
            )
            continue
        if not group_out.exists():
            print(f"    [ERROR] output file not created: {group_out}")
            continue

        with open(group_out) as f:
            group_data = json.load(f)
        group_out.unlink(missing_ok=True)
        merged = merge_bench_outputs(merged, group_data)

    if dry_run:
        return None
    if merged is None:
        print(f"    [ERROR] no bench output produced for {model}")
        return None

    data = merged
    with open(output_file, "w") as f:
        json.dump(data, f, indent=2)

    annotate_pp(data)
    for br in backend_results(data, model):
        for sc in br.get("scenarios", []):
            prefill = prefill_tps_mean(sc)
            print(
                f"    [{model} / {sc.get('name')}] "
                f"TG = {sc.get('tps', {}).get('mean', 'n/a')} tok/s  |  "
                f"PP = {prefill if prefill is not None else 'n/a'} tok/s  "
                f"(best TTFT {round(sc.get('ttft_ms', {}).get('min', 0), 1)} ms, "
                f"in={sc.get('input_tokens')} out={sc.get('output_tokens')})",
                flush=True,
            )

    data.update(
        {
            "fork_id": fork["fork_id"],
            "fork_label": fork["label"],
            "fork_repo": fork["repo"],
            "fork_version": version,
            "rocm_version": rocm_version,
            "fork_backend": backend,
            "experimental": fork.get("experimental", False),
        }
    )
    # CI provenance so the dashboard can link each number back to its run.
    # These env vars are set by GitHub Actions; absent in local runs (None).
    run_id = os.environ.get("GITHUB_RUN_ID")
    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    if run_id:
        data["run_id"] = run_id
        if repo:
            data["run_url"] = f"{server}/{repo}/actions/runs/{run_id}"
    if os.environ.get("GITHUB_SHA"):
        data["commit"] = os.environ["GITHUB_SHA"]
    if os.environ.get("LEMONADE_VERSION"):
        data["lemonade_version"] = os.environ["LEMONADE_VERSION"]
    with open(output_file, "w") as f:
        json.dump(data, f, indent=2)
    return data


# ---------------------------------------------------------------------------
# Regression detection
# ---------------------------------------------------------------------------


def find_previous_results(
    results_dir: Path, fork_id: str, model: str, limit: int = 5
) -> list[Path]:
    model_dir = results_dir / fork_id / model
    if not model_dir.exists():
        return []
    runs = sorted(
        [p for p in model_dir.glob("run-*.json") if "regression" not in p.name],
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return runs[:limit]


def find_previous_result(results_dir: Path, fork_id: str, model: str) -> Path | None:
    runs = find_previous_results(results_dir, fork_id, model, limit=1)
    return runs[0] if runs else None


def bench_models(data: dict, model: str | None = None) -> list[dict]:
    """Return matching model entries, including the legacy flat format."""
    entries = data.get("models")
    if isinstance(entries, list):
        return [me for me in entries if model is None or me.get("model") == model]
    return [data] if model is None or data.get("model", model) == model else []


def backend_results(data: dict, model: str | None = None) -> list[dict]:
    return [row for me in bench_models(data, model) for row in me.get("results", [])]


def annotate_pp(data: dict) -> None:
    """Fill in missing prefill throughput only for legacy benchmark results."""
    for model in bench_models(data):
        version = model.get("metrics_version")
        if isinstance(version, int) and version >= 2:
            continue
        for br in model.get("results", []):
            for sc in br.get("scenarios", []):
                in_tok = sc.get("input_tokens")
                best_ttft = (sc.get("ttft_ms") or {}).get("min")
                if sc.get("pp_tps") is None and in_tok and best_ttft and best_ttft > 0:
                    sc["pp_tps"] = round(in_tok * 1000.0 / best_ttft, 2)


def prefill_tps_mean(scenario: dict) -> float | None:
    metric = scenario.get("pp_tps")
    return metric.get("mean") if isinstance(metric, dict) else metric


def _measurable_metric(scenario: dict, metric: str) -> bool:
    block = scenario.get(metric)
    if not isinstance(block, dict):
        return False
    method = block.get("method")
    if not isinstance(method, str) or not method or method == "mixed":
        return False
    mean = block.get("mean")
    return type(mean) in (int, float) and 0 < mean < float("inf")


def check_regression_detail(
    current: dict,
    previous: dict,
    fork_id: str,
    model: str,
    older: list[dict] | tuple[dict, ...] = (),
) -> tuple[list[dict], list[dict]]:
    alerts = []
    unavailable = []

    def by_backend_scenario(data):
        out = {}
        for me in bench_models(data, model):
            for r in me.get("results", []):
                for sc in r.get("scenarios", []):
                    key = (
                        r.get("recipe"),
                        r["backend"],
                        r.get("ctx_size"),
                        r.get("backend_args", ""),
                        sc["name"],
                    )
                    out[key] = (me.get("metrics_version"), sc)
        return out

    def metric_means(current_scenario, previous_scenario, metric):
        curr = current_scenario.get(metric)
        prev = previous_scenario.get(metric)
        if not isinstance(curr, dict) or not isinstance(prev, dict):
            return None
        method = curr.get("method")
        if not isinstance(method, str) or not method or method == "mixed":
            return None
        if method != prev.get("method"):
            return None
        means = (curr.get("mean"), prev.get("mean"))
        if not all(
            type(mean) in (int, float) and 0 < mean < float("inf") for mean in means
        ):
            return None
        return means

    def baseline_usable(previous_scenario, metric):
        if metric != "tps":
            return True
        # Pre-fix runs derived a one-token TPS estimate from a clamped decode
        # duration and labeled it "backend"; never compare against it.
        # output_tokens only holds the first run's count, so an aggregate
        # whose stats reach the clamped value is contaminated as well.
        output_tokens = previous_scenario.get("output_tokens")
        if type(output_tokens) is int and 0 < output_tokens <= 1:
            return False
        tps = previous_scenario.get("tps")
        if isinstance(tps, dict):
            for stat in ("min", "max", "mean", "p50", "p95"):
                value = tps.get(stat)
                if type(value) in (int, float) and value >= LEGACY_CLAMPED_TPS:
                    return False
        return True

    prev_layers = [by_backend_scenario(p) for p in (previous, *older)]
    curr_scenarios = by_backend_scenario(current)
    for key, (curr_version, curr_sc) in curr_scenarios.items():
        if type(curr_version) is int:
            baseline_scs = [
                layer[key][1]
                for layer in prev_layers
                if key in layer
                and type(layer[key][0]) is int
                and layer[key][0] == curr_version
            ]
        else:
            baseline_scs = []
        sc_name = key[-1]
        for metric in ("tps", "ttft_ms"):
            if not _measurable_metric(curr_sc, metric):
                unavailable.append(
                    {
                        "fork_id": fork_id,
                        "model": model,
                        "scenario": sc_name,
                        "metric": metric,
                        "reason": "current measurement missing",
                    }
                )
                continue
            means = None
            for baseline_sc in baseline_scs:
                if not baseline_usable(baseline_sc, metric):
                    continue
                means = metric_means(curr_sc, baseline_sc, metric)
                if means:
                    break
            if not means:
                unavailable.append(
                    {
                        "fork_id": fork_id,
                        "model": model,
                        "scenario": sc_name,
                        "metric": metric,
                        "reason": "no comparable baseline measurement",
                    }
                )
                continue
            curr_val, prev_val = means
            delta = (curr_val - prev_val) / prev_val
            if metric == "tps":
                sev = (
                    "CRITICAL"
                    if delta <= THRESHOLDS["tps_critical"]
                    else "WARN" if delta <= THRESHOLDS["tps_warn"] else None
                )
            else:
                sev = "WARN" if delta >= THRESHOLDS["ttft_warn"] else None
            if sev:
                alerts.append(
                    {
                        "severity": sev,
                        "fork_id": fork_id,
                        "model": model,
                        "scenario": sc_name,
                        "metric": metric,
                        "delta_pct": round(delta * 100, 2),
                        "prev": round(prev_val, 2),
                        "curr": round(curr_val, 2),
                    }
                )
    return alerts, unavailable


def check_regression(
    current: dict,
    previous: dict,
    fork_id: str,
    model: str,
    older: list[dict] | tuple[dict, ...] = (),
) -> list[dict]:
    alerts, _ = check_regression_detail(current, previous, fork_id, model, older)
    return alerts


def update_leaderboard(
    leaderboard: dict, fork: dict, version: str, model: str, result: dict
) -> None:
    for br in backend_results(result, model):
        for sc in br.get("scenarios", []):
            tps_block = sc.get("tps") or {}
            ttft_block = sc.get("ttft_ms") or {}
            tps_mean = tps_block.get("mean")
            ttft_mean = ttft_block.get("mean")
            if tps_mean is None and ttft_mean is None:
                continue
            key = f"{model}|{sc['name']}"
            entry = {
                "model": model,
                "scenario": sc["name"],
                "fork_id": fork["fork_id"],
                "fork_label": fork["label"],
                "fork_repo": fork["repo"],
                "fork_version": version,
                "rocm_version": result.get("rocm_version"),
                "backend": br.get("backend"),
                "tps_mean": round(tps_mean, 2) if tps_mean is not None else None,
                "tps_p95": (
                    round(tps_block.get("p95", 0), 2) if tps_mean is not None else None
                ),
                "ttft_ms_mean": round(ttft_mean, 2) if ttft_mean is not None else 0,
                "ranked": tps_mean is not None,
                "pp_tps": prefill_tps_mean(sc),
                "vram_peak_gb": sc.get("vram_peak_gb"),
                "timestamp": result.get("timestamp"),
            }
            leaderboard.setdefault(key, [])
            leaderboard[key] = [
                e for e in leaderboard[key] if e["fork_id"] != fork["fork_id"]
            ]
            leaderboard[key].append(entry)
            leaderboard[key].sort(
                key=lambda e: (e["tps_mean"] is not None, e["tps_mean"] or 0.0),
                reverse=True,
            )


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--forks", default="src/cpp/resources/benchmark_forks.json")
    parser.add_argument("--output", default="ci/results")
    parser.add_argument(
        "--binaries-dir",
        default=(
            "C:/lemonade-bench-binaries"
            if IS_WINDOWS
            else "/opt/lemonade-bench-binaries"
        ),
    )
    parser.add_argument("--fork-filter", default="")
    parser.add_argument("--model-filter", default="")
    parser.add_argument(
        "--port", default="", help="lemond port (informational; bench uses UDP beacon)"
    )
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "--download-only",
        action="store_true",
        help="Only download fork binaries, do not run bench (use before lemond starts)",
    )
    parser.add_argument("--token", default=os.environ.get("GH_TOKEN"))
    args = parser.parse_args()

    forks_path = Path(args.forks)
    output_dir = Path(args.output)
    binaries_dir = Path(args.binaries_dir)
    fork_filter = [f.strip() for f in args.fork_filter.split(",") if f.strip()]
    model_filter = [m.strip() for m in args.model_filter.split(",") if m.strip()]
    lemonade_bin = find_lemonade_bin()
    timestamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")

    print("=== Lemonade Perf Regression Runner ===")
    print(f"Forks    : {forks_path}")
    print(f"Output   : {output_dir}")
    print(f"Lemonade : {lemonade_bin}")
    print(f"Dry run  : {args.dry_run}")
    if args.port:
        print(f"Port     : {args.port} (informational)")
    print()

    with open(forks_path) as f:
        forks_config = json.load(f)

    forks = [
        fork
        for fork in forks_config["forks"]
        if fork.get("tracked", True)
        and (not fork_filter or fork["fork_id"] in fork_filter)
    ]

    print(f"Forks ({len(forks)}): {[f['fork_id'] for f in forks]}")

    # Determine model list — from --model-filter or later from registry (after lemond starts)
    models = model_filter
    if models:
        print(f"Models (from filter): {models}")

    print(
        f"Default scenario/ctx map: {SCENARIO_CTX} (forks may override via scenario_ctx)"
    )
    print()

    leaderboard: dict = {}
    all_alerts: list = []
    all_unavailable: list = []
    run_summary: list = []

    # --download-only: just fetch binaries, exit before bench (used before lemond starts)
    if args.download_only:
        for fork in forks:
            fork_id = fork["fork_id"]
            print(f"Downloading binary for {fork_id}...")
            try:
                tag_prefix = fork.get("version_tag_prefix", "")
                pinned = (
                    fork.get("version", "")
                    if fork.get("version_source") == "pinned"
                    else ""
                )
                fallback = fork.get("version_fallback", "")
                version = resolve_latest_version(
                    fork["repo"], args.token, tag_prefix, pinned, fallback
                )
                install_fork_binary(
                    fork, version, binaries_dir, args.token, args.dry_run
                )
            except Exception as e:
                print(f"  [ERROR] {e}")
                return 1
        print("All fork binaries ready.")
        return 0

    for fork in forks:
        fork_id = fork["fork_id"]
        runner_os = fork.get("runner_os", "windows" if IS_WINDOWS else "linux")
        current_os = "windows" if IS_WINDOWS else "linux"
        if runner_os != current_os:
            print(f"[skip] {fork_id} requires {runner_os}, running on {current_os}")
            continue

        print(f"{'='*60}")
        print(f"Fork: {fork_id}  ({fork['label']})")
        print(f"Repo: {fork['repo']}")

        try:
            tag_prefix = fork.get("version_tag_prefix", "")
            pinned = (
                fork.get("version", "")
                if fork.get("version_source") == "pinned"
                else ""
            )
            fallback = fork.get("version_fallback", "")
            version = resolve_latest_version(
                fork["repo"], args.token, tag_prefix, pinned, fallback
            )
            print(f"Version: {version}")
        except Exception as e:
            print(f"  [ERROR] Could not resolve version: {e}")
            continue

        try:
            binary_path = install_fork_binary(
                fork, version, binaries_dir, args.token, args.dry_run
            )
        except Exception as e:
            print(f"  [ERROR] Binary install failed: {e}")
            continue

        if binary_path is None:
            continue

        rocm_version = resolve_rocm_version(
            fork, version, binary_path, binaries_dir, args.token
        )
        print(f"ROCm: {rocm_version or 'n/a'}")

        # Install the fork backend before running any models
        base_url = "http://127.0.0.1:8000"
        if args.port:
            base_url = f"http://127.0.0.1:{args.port}"
        if not args.dry_run:
            # Skip POST /install when fork provides its own prebuilt binary.
            # The binary is already routed via llamacpp.<backend>_bin config —
            # it has ROCm baked in and doesn't need lemond to install anything.
            has_own_binary = bool(
                fork.get("binary_url_linux") or fork.get("binary_url_windows")
            )
            if not has_own_binary:
                try:
                    install_backend_name = fork.get("install_as", fork["backend"])
                    install_backend(base_url, fork["recipe"], install_backend_name)
                except Exception as e:
                    print(f"  [ERROR] Backend install failed: {e}")
                    continue
            else:
                print(
                    f"  Skipping POST /install — fork provides its own prebuilt binary"
                )

        # Precedence: --model-filter, then the fork's model_filter, then registry
        # discovery by the fork's recipe.
        run_models = models
        if not run_models:
            run_models = fork.get("model_filter", [])
            if run_models:
                print(f"  Models (from fork model_filter): {run_models}")
        if not run_models and not args.dry_run:
            fork_recipe = fork.get("recipe", "llamacpp")
            require_hot = not fork.get("experimental", False)
            run_models = get_models_from_registry(
                base_url, recipe=fork_recipe, require_hot=require_hot
            )
            if run_models:
                print(
                    f"  Models from registry ({len(run_models)}, "
                    f"recipe={fork_recipe}, require_hot={require_hot}): {run_models}"
                )
            else:
                print(
                    f"  [ERROR] No {fork_recipe} models in registry and no --model-filter set"
                )
                continue

        for model in run_models:
            print(
                f"\n  Model: {model} (--auto-pull enabled, first run may download weights)"
            )
            run_file = output_dir / fork_id / model / f"run-{timestamp}.json"
            prev_results = find_previous_results(output_dir, fork_id, model)
            prev_result = prev_results[0] if prev_results else None

            result = run_bench(
                fork,
                version,
                binary_path,
                model,
                run_file,
                prev_result,
                args.dry_run,
                lemonade_bin,
                rocm_version,
            )

            if result is None:
                run_summary.append(
                    {"fork_id": fork_id, "model": model, "status": "FAILED"}
                )
                continue

            alerts = []
            unavailable = []
            if prev_result and prev_result.exists():
                with open(prev_result) as f:
                    previous = json.load(f)
                older = []
                for older_path in prev_results[1:]:
                    try:
                        older.append(json.loads(older_path.read_text()))
                    except Exception:
                        continue
                alerts, unavailable = check_regression_detail(
                    result, previous, fork_id, model, older
                )
                all_alerts.extend(alerts)
                all_unavailable.extend(unavailable)

            for a in alerts:
                print(
                    f"    [{a['severity']}] {a['scenario']} {a['metric']}: "
                    f"{a['prev']} → {a['curr']} ({a['delta_pct']:+.1f}%)"
                )
            for u in unavailable:
                print(
                    f"    [UNAVAILABLE] {u['scenario']} {u['metric']}: "
                    f"{u['reason']}"
                )

            update_leaderboard(leaderboard, fork, version, model, result)
            run_summary.append(
                {
                    "fork_id": fork_id,
                    "model": model,
                    "version": version,
                    "status": (
                        "CRITICAL"
                        if any(a["severity"] == "CRITICAL" for a in alerts)
                        else "WARN"
                        if alerts
                        else "INCOMPLETE" if unavailable else "OK"
                    ),
                    "alerts": alerts,
                    "unavailable": unavailable,
                    "result_file": str(run_file),
                }
            )

    output_dir.mkdir(parents=True, exist_ok=True)

    if not args.dry_run:
        lb_out = output_dir / "leaderboard.json"
        lb_out.write_text(
            json.dumps(
                {
                    "generated_at": datetime.now(timezone.utc).isoformat(),
                    "scenarios": [s for g in SCENARIO_CTX.values() for s in g],
                    "by_model_scenario": leaderboard,
                },
                indent=2,
            )
        )
        print(f"\nLeaderboard: {lb_out}")

        rr_out = output_dir / "regression_report.json"
        rr_out.write_text(
            json.dumps(
                {
                    "generated_at": datetime.now(timezone.utc).isoformat(),
                    "run_timestamp": timestamp,
                    "summary": run_summary,
                    "alerts": all_alerts,
                    "unavailable": all_unavailable,
                    "has_critical": any(
                        a["severity"] == "CRITICAL" for a in all_alerts
                    ),
                },
                indent=2,
            )
        )
        print(f"Regression : {rr_out}")

    print(f"\n{'='*60}")
    print("SUMMARY")
    criticals = [a for a in all_alerts if a["severity"] == "CRITICAL"]
    warns = [a for a in all_alerts if a["severity"] == "WARN"]
    print(
        f"  CRITICAL: {len(criticals)}  WARN: {len(warns)}  "
        f"UNAVAILABLE: {len(all_unavailable)}"
    )
    for a in criticals:
        print(
            f"  !! {a['fork_id']} / {a['model']} / {a['scenario']} "
            f"{a['metric']}: {a['delta_pct']:+.1f}%"
        )

    if criticals:
        print("\nCRITICAL regressions detected — exit 1")
        return 1
    if all_unavailable:
        print("\nValidation incomplete — some comparisons were unavailable.")
        return 0
    print("\nAll checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
