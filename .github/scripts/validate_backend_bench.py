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
import secrets
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unicodedata
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path

IS_WINDOWS = platform.system() == "Windows"
BACKEND_VERSIONS_PATH = Path("src/cpp/resources/backend_versions.json")
LEMOND_BACKEND_VERSIONS_PATH = Path("build/resources/backend_versions.json")
# The release scenarios end in a one-word question, which models that do not reason
# answer in ~2 tokens: too few to measure decode on backends that report no timings.
SCENARIO_FILE = Path(".github/scripts/bench_scenarios.json")
ACCURACY_FILE = Path(__file__).with_name("accuracy_questions.json")
# Each chat request may wait 600 s, so a hung server could otherwise eat the whole group job.
# Stop asking after this many requests in a row get no reply.
MAX_TRANSPORT_FAILURES = 3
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
    asset_for=None,
) -> str:
    if pinned:
        return pinned

    def usable(r: dict) -> bool:
        if r.get("draft") or not r.get("assets"):
            return False
        name = asset_for(r["tag_name"]) if asset_for else None
        return not name or name in {a["name"] for a in r["assets"]}

    if tag_prefix:
        releases = gh_api(f"repos/{repo}/releases?per_page=10", token)
        for r in releases:
            if r["tag_name"].startswith(tag_prefix) and usable(r):
                return r["tag_name"]
        raise RuntimeError(f"No release with prefix {tag_prefix!r} in {repo}")
    try:
        # A repo's "latest" release can be a binary-less tag (ggml-org's v0.8.0),
        # so only accept releases that ship this fork's asset. Prefer stable, else
        # the newest bNNNN build.
        releases = gh_api(f"repos/{repo}/releases?per_page=20", token)
        for r in releases:
            if not r.get("prerelease") and usable(r):
                return r["tag_name"]
        for r in releases:
            tag = r.get("tag_name", "")
            if tag.startswith("b") and tag[1:].isdigit() and usable(r):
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


def lemond_native(fork: dict) -> bool:
    return not fork.get("binary_url_linux") and not fork.get("binary_url_windows")


def lemond_backend_version() -> str:
    # lemond picks the backend version itself (per model for Loom).
    return os.environ.get("LEMONADE_VERSION") or "lemond-managed"


def runnable_models(fork: dict, models: list[str], all_forks: list[dict]) -> list[str]:
    aliases = fork.get("model_aliases")
    if aliases:
        to_alias = {gguf: m for m, gguf in aliases.items()}
        return [
            m if m in aliases else to_alias[m]
            for m in models
            if m in aliases or m in to_alias
        ]
    alias_only = {m for f in all_forks for m in f.get("model_aliases", {})}
    return [m for m in models if m not in alias_only]


def run_bench(
    fork: dict,
    version: str,
    binary_path: Path,
    model: str,
    output_file: Path,
    dry_run: bool,
    lemonade_bin: str,
    port: str = "",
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
        target = ["--host", "127.0.0.1", "--port", port] if port else []
        cmd = [
            lemonade_bin,
            *target,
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
    if os.environ.get("RUNNER_NAME"):
        data["runner"] = os.environ["RUNNER_NAME"]
    with open(output_file, "w") as f:
        json.dump(data, f, indent=2)
    return data


# ---------------------------------------------------------------------------
# Regression detection
# ---------------------------------------------------------------------------


def find_previous_result(results_dir: Path, fork_id: str, model: str) -> Path | None:
    model_dir = results_dir / fork_id / model
    if not model_dir.exists():
        return None
    runs = sorted(
        [p for p in model_dir.glob("run-*.json") if "regression" not in p.name],
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return runs[1] if len(runs) > 1 else None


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


def _lemond_post(base_url: str, path: str, body: dict, timeout: int) -> dict:
    req = urllib.request.Request(
        f"{base_url}{path}",
        data=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read())


def _clean(text: str) -> str:
    text = unicodedata.normalize("NFKC", text or "")
    return re.sub(r"<think>.*?</think>", "", text, flags=re.S).strip()


def _final_answer(text: str) -> str:
    text = _clean(text)
    # Graded text is whatever follows the last "Answer:"; models that skip the
    # convention are graded on their whole reply.
    marks = list(re.finditer(r"answer\s*[:：]", text, re.I))
    if marks:
        tail = text[marks[-1].end() :].strip()
        text = tail.splitlines()[0] if tail else ""
    text = re.sub(r"^```[a-zA-Z]*\s*|\s*```$", "", text.strip())
    return text.strip().strip("*_`\"' ").rstrip(".").strip()


def _norm(s: str) -> str:
    return re.sub(r"[^a-z0-9 ]", "", s.lower()).strip()


def _first_json(text: str):
    text = re.sub(r"```[a-zA-Z]*", "", _clean(text))
    dec = json.JSONDecoder()
    for i, ch in enumerate(text):
        if ch in "[{":
            try:
                return dec.raw_decode(text[i:])[0]
            except ValueError:
                continue
    raise ValueError("no JSON value found")


def _python_block(text: str) -> str:
    blocks = re.findall(r"```(?:python|py)?\s*\n(.*?)```", _clean(text), re.S)
    return blocks[-1] if blocks else _clean(text)


_CODE_ENV_KEEP = ("PATH", "LANG", "LC_ALL", "SYSTEMROOT")


def _limit_resources() -> None:
    import resource

    for limit, value in (
        (resource.RLIMIT_CPU, 10),
        (resource.RLIMIT_AS, 1 << 30),
        (resource.RLIMIT_FSIZE, 10 << 20),
    ):
        resource.setrlimit(limit, (value, value))


def _run_python_tests(code: str, tests: list[str]) -> bool:
    # Exit code 0 alone is not enough: generated code that calls sys.exit(0) or
    # unittest.main() ends before the tests run. Only a marker the code cannot
    # predict, written after the last test, proves every test ran.
    marker = f"tests-done-{secrets.token_hex(16)}"
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "solution.py"
        footer = f"__import__('os').write(1, b'\\n{marker}\\n')"
        path.write_text(
            "\n".join([code, "", *tests, footer, ""]),
            encoding="utf-8",
            errors="replace",
        )
        env = {k: os.environ[k] for k in _CODE_ENV_KEEP if k in os.environ}
        env.update(HOME=tmp, TMPDIR=tmp)
        try:
            r = subprocess.run(
                [sys.executable, "-I", str(path)],
                cwd=tmp,
                stdin=subprocess.DEVNULL,
                capture_output=True,
                timeout=10,
                env=env,
                preexec_fn=None if IS_WINDOWS else _limit_resources,
            )
        except subprocess.TimeoutExpired:
            return False
        return r.returncode == 0 and marker.encode() in r.stdout


def _arg_matches(expected, actual) -> bool:
    if isinstance(expected, dict) and "contains" in expected:
        return (
            isinstance(actual, str) and expected["contains"].lower() in actual.lower()
        )
    if isinstance(expected, bool) or isinstance(actual, bool):
        return expected is actual
    if isinstance(expected, (int, float)):
        try:
            return abs(float(actual) - expected) < 1e-9
        except (TypeError, ValueError):
            return False
    if isinstance(expected, list):
        return isinstance(actual, list) and sorted(
            str(x).strip().lower() for x in expected
        ) == sorted(str(x).strip().lower() for x in actual)
    return (
        isinstance(actual, str)
        and actual.strip().lower() == str(expected).strip().lower()
    )


def grade_answer(text: str, grade: dict, tool_calls: list | None = None) -> bool:
    kind = grade["type"]
    if kind == "tool_call":
        if not tool_calls or len(tool_calls) != 1:
            return False
        fn = tool_calls[0].get("function", {})
        try:
            args = fn.get("arguments") or {}
            args = json.loads(args) if isinstance(args, str) else args
            if not isinstance(args, dict):
                return False
        except ValueError:
            return False
        return fn.get("name") == grade["name"] and all(
            _arg_matches(v, args.get(k)) for k, v in grade["args"].items()
        )
    if kind == "no_tool_call":
        return not tool_calls and grade_answer(text, grade["answer"])
    if kind == "python_tests":
        raise ValueError("python_tests are graded only by --grade-code")
    if kind == "json":
        try:
            return _first_json(text) == grade["value"]
        except ValueError:
            return False
    ans = _final_answer(text)
    if kind == "number":
        nums = re.findall(r"-?\d+(?:\.\d+)?", ans.replace(",", ""))
        return bool(nums) and abs(float(nums[-1]) - grade["value"]) <= grade.get(
            "tolerance", 1e-9
        )
    if kind == "one_of":
        a = _norm(ans)
        short = len(a.split()) <= 12
        return any(
            a == _norm(v) or (short and re.search(rf"\b{re.escape(_norm(v))}\b", a))
            for v in grade["values"]
        )
    if kind == "regex":
        return re.fullmatch(grade["pattern"], ans) is not None
    raise ValueError(f"unknown grade type {kind}")


def _needle_document(needle: dict) -> str:
    # Sized at ~22 tokens per line (digit-heavy text tokenizes densely) so the
    # prompt stays well inside the load ctx; lines differ so retrieval is real.
    lines = [
        f"Entry {i:05d}: section {i % 97} checked at "
        f"{(i * 7) % 24:02d}:{(i * 13) % 60:02d}, all nominal."
        for i in range(max(1, needle["target_tokens"] // 22))
    ]
    lines.insert(int(len(lines) * needle["depth"]), needle["sentence"])
    return "\n".join(lines)


def _accuracy_messages(q: dict, suite: dict) -> list[dict]:
    msgs = [{"role": "system", "content": q.get("system", suite["system_prompt"])}]
    if "messages" in q:
        return msgs + q["messages"]
    prompt = q["prompt"]
    if "needle" in q:
        prompt = f"{_needle_document(q['needle'])}\n\n{prompt}"
    return msgs + [{"role": "user", "content": prompt}]


def _load_suite() -> tuple[dict, str]:
    raw = ACCURACY_FILE.read_bytes()
    return json.loads(raw), hashlib.sha256(raw).hexdigest()[:12]


def run_accuracy(base_url: str, fork: dict, model: str) -> dict | None:
    """Ask the fixed accuracy suite on this fork's backend; deterministic, thinking off."""
    suite, version = _load_suite()
    defaults = suite.get("defaults", {})
    by_ctx: dict[int, list[dict]] = {}
    for q in suite["questions"]:
        by_ctx.setdefault(q.get("ctx", defaults.get("ctx", 4096)), []).append(q)
    repeat = set(suite.get("health_checks", {}).get("repeat", []))

    passed, failures, errors, pending_code = 0, [], [], []
    replies, nondeterministic, repeat_errors, empty, cut = {}, [], [], 0, 0
    transport_failures = 0

    def stalled() -> bool:
        return transport_failures >= MAX_TRANSPORT_FAILURES

    def skip(items: list[dict]) -> None:
        errors.extend(
            {"id": q["id"], "error": "skipped: server stopped responding"}
            for q in items
        )

    def ask(q: dict) -> dict:
        body = {
            "model": model,
            "messages": _accuracy_messages(q, suite),
            "temperature": 0,
            "seed": 42,
            "max_tokens": q.get("max_tokens", defaults.get("max_tokens", 1024)),
            "enable_thinking": False,
        }
        if "tools" in q:
            body["tools"] = suite["tool_sets"][q["tools"]]
        return _lemond_post(base_url, "/api/v1/chat/completions", body, 600)

    for ctx, items in sorted(by_ctx.items()):
        if stalled():
            skip(items)
            continue
        load = {"model_name": model, "save_options": False, "ctx_size": ctx}
        if fork.get("recipe", "llamacpp") == "llamacpp":
            load["llamacpp_backend"] = fork.get("install_as", fork["backend"])
        try:
            _lemond_post(base_url, "/api/v1/load", load, 3600)
        except Exception as e:
            print(f"    [accuracy] load at ctx {ctx} failed for {model}: {e}")
            errors.extend(
                {"id": q["id"], "error": f"load failed: {e}"[:200]} for q in items
            )
            continue
        for i, q in enumerate(items):
            if stalled():
                print(
                    f"    [accuracy] {model}: {transport_failures} requests in a row "
                    f"got no response; skipping the remaining questions"
                )
                skip(items[i:])
                break
            try:
                r = ask(q)
                transport_failures = 0
            except urllib.error.HTTPError as e:
                transport_failures = 0
                if e.code >= 500:
                    errors.append({"id": q["id"], "error": f"HTTP {e.code}"})
                    continue
                r = {"choices": [{"message": {"content": f"<HTTP {e.code} rejected>"}}]}
            except Exception as e:
                transport_failures += 1
                errors.append({"id": q["id"], "error": str(e)[:200]})
                continue
            choice = (r.get("choices") or [{}])[0]
            msg = choice.get("message", {})
            # Reasoning models (e.g. gpt-oss) can ignore enable_thinking and leave
            # content empty; their final answer is then in the reasoning field.
            text = msg.get("content") or msg.get("reasoning_content") or ""
            calls = msg.get("tool_calls") or []
            is_cut = choice.get("finish_reason") == "length"
            empty += not text.strip() and not calls
            cut += is_cut
            if q["id"] in repeat:
                replies[q["id"]] = (text, json.dumps(calls, sort_keys=True))
            if q["grade"]["type"] == "python_tests":
                pending_code.append(
                    {
                        "id": q["id"],
                        "code": _python_block(text),
                        "response": text[-300:],
                        "cut_off": is_cut,
                    }
                )
            elif grade_answer(text, q["grade"], calls):
                passed += 1
            else:
                shown = text or json.dumps([c.get("function") for c in calls])
                failures.append(
                    {"id": q["id"], "response": shown[-300:], "cut_off": is_cut}
                )
            if q["id"] in repeat:
                try:
                    again = ask(q)["choices"][0].get("message", {})
                    second = (
                        again.get("content") or again.get("reasoning_content") or "",
                        json.dumps(again.get("tool_calls") or [], sort_keys=True),
                    )
                    if second != replies[q["id"]]:
                        nondeterministic.append(q["id"])
                except Exception as e:
                    repeat_errors.append(q["id"])
                    if not isinstance(e, urllib.error.HTTPError):
                        transport_failures += 1

    total = len(suite["questions"])
    note = f" ({len(errors)} request errors, counted as not passed)" if errors else ""
    print(
        f"    [{model}] accuracy = {passed}/{total}{note}, "
        f"{len(pending_code)} code tests graded separately",
        flush=True,
    )
    return {
        "passed": passed,
        "total": total,
        "score": round(passed / total, 4) if total else None,
        "questions_version": version,
        "failures": failures,
        "errors": errors,
        "pending_code": pending_code,
        "health": {
            "nondeterministic": nondeterministic,
            "repeat_errors": repeat_errors,
            "empty_replies": empty,
            "cut_off": cut,
        },
    }


def grade_pending_code(root: Path) -> None:
    suite, version = _load_suite()
    tests = {
        q["id"]: q["grade"]["tests"]
        for q in suite["questions"]
        if q["grade"]["type"] == "python_tests"
    }
    for f in sorted(root.rglob("run-*.json")):
        try:
            data = json.loads(f.read_text())
        except ValueError:
            continue
        changed = False
        for me in data.get("models") or []:
            acc = me.get("accuracy")
            if not acc or not acc.get("pending_code"):
                continue
            if acc.get("questions_version") != version:
                # Answers from an older suite stay pending (shown as unavailable)
                # rather than being graded against tests they were never asked.
                print(
                    f"{f}: {me.get('model')} left ungraded: suite "
                    f"{acc.get('questions_version')} != current {version}"
                )
                continue
            for item in acc.pop("pending_code"):
                try:
                    ok = item["id"] in tests and _run_python_tests(
                        item["code"], tests[item["id"]]
                    )
                except Exception as e:
                    print(f"{f}: grading {item['id']} crashed ({e}); counted as failed")
                    ok = False
                if ok:
                    acc["passed"] += 1
                else:
                    acc["failures"].append(
                        {k: item[k] for k in ("id", "response", "cut_off")}
                    )
            acc["score"] = (
                round(acc["passed"] / acc["total"], 4) if acc["total"] else None
            )
            print(f"{f}: {me.get('model')} accuracy = {acc['passed']}/{acc['total']}")
            changed = True
        if changed:
            f.write_text(json.dumps(data, indent=2))


def prefill_tps_mean(scenario: dict) -> float | None:
    metric = scenario.get("pp_tps")
    return metric.get("mean") if isinstance(metric, dict) else metric


def check_regression(
    current: dict, previous: dict, fork_id: str, model: str
) -> list[dict]:
    alerts = []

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

    curr_scenarios = by_backend_scenario(current)
    prev_scenarios = by_backend_scenario(previous)
    for key, (curr_version, curr_sc) in curr_scenarios.items():
        if key not in prev_scenarios:
            continue
        prev_version, prev_sc = prev_scenarios[key]
        if (
            type(curr_version) is not int
            or type(prev_version) is not int
            or curr_version != prev_version
        ):
            continue
        sc_name = key[-1]
        if tps := metric_means(curr_sc, prev_sc, "tps"):
            curr_tps, prev_tps = tps
            delta = (curr_tps - prev_tps) / prev_tps
            sev = (
                "CRITICAL"
                if delta <= THRESHOLDS["tps_critical"]
                else "WARN" if delta <= THRESHOLDS["tps_warn"] else None
            )
            if sev:
                alerts.append(
                    {
                        "severity": sev,
                        "fork_id": fork_id,
                        "model": model,
                        "scenario": sc_name,
                        "metric": "tps",
                        "delta_pct": round(delta * 100, 2),
                        "prev": round(prev_tps, 2),
                        "curr": round(curr_tps, 2),
                    }
                )
        if ttft := metric_means(curr_sc, prev_sc, "ttft_ms"):
            curr_ttft, prev_ttft = ttft
            delta = (curr_ttft - prev_ttft) / prev_ttft
            if delta >= THRESHOLDS["ttft_warn"]:
                alerts.append(
                    {
                        "severity": "WARN",
                        "fork_id": fork_id,
                        "model": model,
                        "scenario": sc_name,
                        "metric": "ttft_ms",
                        "delta_pct": round(delta * 100, 2),
                        "prev": round(prev_ttft, 2),
                        "curr": round(curr_ttft, 2),
                    }
                )
    return alerts


def update_leaderboard(
    leaderboard: dict, fork: dict, version: str, model: str, result: dict
) -> None:
    for br in backend_results(result, model):
        for sc in br.get("scenarios", []):
            tps_mean = sc.get("tps", {}).get("mean")
            if tps_mean is None:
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
                "tps_mean": round(tps_mean, 2),
                "tps_p95": round(sc.get("tps", {}).get("p95", 0), 2),
                "ttft_ms_mean": round(sc.get("ttft_ms", {}).get("mean", 0), 2),
                "pp_tps": prefill_tps_mean(sc),
                "vram_peak_gb": sc.get("vram_peak_gb"),
                "timestamp": result.get("timestamp"),
            }
            leaderboard.setdefault(key, [])
            leaderboard[key] = [
                e for e in leaderboard[key] if e["fork_id"] != fork["fork_id"]
            ]
            leaderboard[key].append(entry)
            leaderboard[key].sort(key=lambda e: e["tps_mean"], reverse=True)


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
        "--port", default="", help="lemond port; pins lemonade bench to this server"
    )
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument(
        "--use-installed",
        action="store_true",
        help="bench the binary already installed by --download-only; never re-resolve",
    )
    parser.add_argument(
        "--skip-accuracy",
        action="store_true",
        help="skip the answer-key accuracy check",
    )
    parser.add_argument(
        "--download-only",
        action="store_true",
        help="Only download fork binaries, do not run bench (use before lemond starts)",
    )
    parser.add_argument("--token", default=os.environ.get("GH_TOKEN"))
    parser.add_argument(
        "--grade-code",
        metavar="DIR",
        help="grade pending code-test answers in run files under DIR, then exit",
    )
    args = parser.parse_args()
    if args.grade_code:
        grade_pending_code(Path(args.grade_code))
        return 0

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
        print(f"Port     : {args.port}")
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
    run_summary: list = []

    # --download-only: just fetch binaries, exit before bench (used before lemond starts)
    if args.download_only:
        failed = []
        for fork in forks:
            fork_id = fork["fork_id"]
            if lemond_native(fork):
                print(f"{fork_id}: lemond installs this backend itself")
                continue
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
                    fork["repo"],
                    args.token,
                    tag_prefix,
                    pinned,
                    fallback,
                    asset_for=lambda tag, f=fork: resolve_binary_url(f, tag).rsplit(
                        "/", 1
                    )[-1]
                    or None,
                )
                install_fork_binary(
                    fork, version, binaries_dir, args.token, args.dry_run
                )
            except Exception as e:
                print(f"  [ERROR] {fork_id}: {e} (skipping this fork)")
                failed.append(fork_id)
                # A binary left from an earlier job would otherwise be benched
                # by --use-installed as if this download had succeeded.
                shutil.rmtree(binaries_dir / fork_id, ignore_errors=True)
        if len(failed) == len(forks):
            return 1
        print(f"Fork binaries ready; failed: {failed or 'none'}")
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
            if lemond_native(fork):
                version = lemond_backend_version()
            elif args.use_installed:
                version_file = binaries_dir / fork_id / "version.txt"
                if not version_file.exists():
                    raise RuntimeError(
                        f"no installed binary under {version_file.parent}"
                    )
                version = version_file.read_text().strip()
            else:
                tag_prefix = fork.get("version_tag_prefix", "")
                pinned = (
                    fork.get("version", "")
                    if fork.get("version_source") == "pinned"
                    else ""
                )
                fallback = fork.get("version_fallback", "")
                version = resolve_latest_version(
                    fork["repo"],
                    args.token,
                    tag_prefix,
                    pinned,
                    fallback,
                    asset_for=lambda tag, f=fork: resolve_binary_url(f, tag).rsplit(
                        "/", 1
                    )[-1]
                    or None,
                )
            print(f"Version: {version}")
        except Exception as e:
            print(f"  [ERROR] Could not resolve version: {e}")
            continue

        binary_path = None
        rocm_version = None
        if not lemond_native(fork):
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
        if run_models:
            run_models = runnable_models(fork, run_models, forks_config["forks"])
            if not run_models:
                print(f"  [skip] no {fork_id} model in --model-filter {models}")
                continue
        if not run_models:
            run_models = fork.get("model_filter", [])
            if run_models:
                print(f"  Models (from fork model_filter): {run_models}")
        if not run_models and not args.dry_run:
            fork_recipe = fork.get("recipe", "llamacpp")
            aliases = fork.get("model_aliases", {})
            if aliases:
                hot = set(get_models_from_registry(base_url, recipe="llamacpp"))
                available = set(
                    get_models_from_registry(
                        base_url, recipe=fork_recipe, require_hot=False
                    )
                )
                run_models = sorted(
                    m for m, gguf in aliases.items() if gguf in hot and m in available
                )
            else:
                run_models = get_models_from_registry(base_url, recipe=fork_recipe)
            if run_models:
                print(
                    f"  Models from registry ({len(run_models)} hot, "
                    f"recipe={fork_recipe}): {run_models}"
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
            prev_result = find_previous_result(output_dir, fork_id, model)

            result = run_bench(
                fork,
                version,
                binary_path,
                model,
                run_file,
                args.dry_run,
                lemonade_bin,
                args.port,
                rocm_version,
            )

            if result is None:
                run_summary.append(
                    {"fork_id": fork_id, "model": model, "status": "FAILED"}
                )
                continue

            if not args.skip_accuracy:
                try:
                    acc = run_accuracy(base_url, fork, model)
                except Exception as e:
                    print(f"    [accuracy] {model} aborted: {e}")
                    acc = None
                if acc:
                    for me in result.get("models", []):
                        if me.get("model") == model:
                            me["accuracy"] = acc
                    with open(run_file, "w") as f:
                        json.dump(result, f, indent=2)

            alerts = []
            if prev_result and prev_result.exists():
                with open(prev_result) as f:
                    previous = json.load(f)
                alerts = check_regression(result, previous, fork_id, model)
                all_alerts.extend(alerts)

            for a in alerts:
                print(
                    f"    [{a['severity']}] {a['scenario']} {a['metric']}: "
                    f"{a['prev']} → {a['curr']} ({a['delta_pct']:+.1f}%)"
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
                        else "WARN" if alerts else "OK"
                    ),
                    "alerts": alerts,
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
    print(f"  CRITICAL: {len(criticals)}  WARN: {len(warns)}")
    for a in criticals:
        print(
            f"  !! {a['fork_id']} / {a['model']} / {a['scenario']} "
            f"{a['metric']}: {a['delta_pct']:+.1f}%"
        )

    if criticals:
        print("\nCRITICAL regressions detected — exit 1")
        return 1
    print("\nAll checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
