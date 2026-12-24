"""Shared loader and shape checker for the downstream API contract.

Field paths in contract.json use a small grammar:
  a.b            nested key
  a[].b          every element of array a
  a{}.b          every value of object a (map keyed by recipe, backend, ...)
  key?           the key may be absent; if present the rest of the path applies
A type spec is one or more of string|integer|number|boolean|array|object|null.
"""

import argparse
import contextlib
import json
import os
import re
import shutil
import socket
import subprocess
import tempfile
import time

import requests

CONTRACT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(CONTRACT_DIR))
CONTRACT_PATH = os.path.join(CONTRACT_DIR, "contract.json")
LOCK_PATH = os.path.join(CONTRACT_DIR, "contract-lock.json")
CONSUMERS_DIR = os.path.join(CONTRACT_DIR, "consumers")

TYPE_NAMES = {"string", "integer", "number", "boolean", "array", "object", "null"}
_TOKEN_RE = re.compile(r"\[\]|\{\}|[^.\[\]{}]+")
_MISSING = object()


def load_json(path):
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def load_contract():
    return load_json(CONTRACT_PATH)


def load_consumers():
    consumers = {}
    for name in sorted(os.listdir(CONSUMERS_DIR)):
        if name.endswith(".json"):
            consumers[name[: -len(".json")]] = load_json(
                os.path.join(CONSUMERS_DIR, name)
            )
    return consumers


def rows_by_id(contract=None):
    contract = contract or load_contract()
    return {row["id"]: row for row in contract["rows"]}


def shape(row_id, shape_name, contract=None):
    return rows_by_id(contract)[row_id]["shapes"][shape_name]


def flatten_fields(row):
    """{"<shape>:<path>": typespec} for every locked field of a row."""
    flat = {}
    for shape_name, fields in row.get("shapes", {}).items():
        for path, typespec in fields.items():
            flat[f"{shape_name}:{path}"] = typespec
    return flat


def parse_path(path):
    tokens = _TOKEN_RE.findall(path)
    if "".join(tokens) != path.replace(".", ""):
        raise ValueError(f"unparseable field path: {path!r}")
    return tokens


def parse_typespec(typespec):
    names = typespec.split("|")
    unknown = [n for n in names if n not in TYPE_NAMES]
    if unknown:
        raise ValueError(f"unknown type(s) {unknown} in {typespec!r}")
    return names


def _matches(value, names):
    for name in names:
        if name == "null" and value is None:
            return True
        if name == "string" and isinstance(value, str):
            return True
        if name == "boolean" and isinstance(value, bool):
            return True
        if name == "integer" and isinstance(value, int) and not isinstance(value, bool):
            return True
        if (
            name == "number"
            and isinstance(value, (int, float))
            and not isinstance(value, bool)
        ):
            return True
        if name == "array" and isinstance(value, list):
            return True
        if name == "object" and isinstance(value, dict):
            return True
    return False


def _walk(value, tokens, where):
    if not tokens:
        yield where, value
        return
    token, rest = tokens[0], tokens[1:]
    if token == "[]":
        if not isinstance(value, list):
            yield where, ("not-array", value)
            return
        for index, item in enumerate(value):
            yield from _walk(item, rest, f"{where}[{index}]")
        return
    if token == "{}":
        if not isinstance(value, dict):
            yield where, ("not-object", value)
            return
        for key, item in value.items():
            yield from _walk(item, rest, f"{where}.{key}")
        return
    optional = token.endswith("?")
    key = token[:-1] if optional else token
    here = f"{where}.{key}" if where else key
    if not isinstance(value, dict):
        yield here, ("not-object", value)
        return
    if key not in value:
        if not optional:
            yield here, _MISSING
        return
    yield from _walk(value[key], rest, here)


def check_shape(body, fields):
    """Return a list of human-readable violations of `fields` in `body`."""
    errors = []
    for path, typespec in fields.items():
        names = parse_typespec(typespec)
        for where, value in _walk(body, parse_path(path), ""):
            if value is _MISSING:
                errors.append(f"{where}: required field is missing")
            elif (
                isinstance(value, tuple)
                and value
                and value[0]
                in (
                    "not-array",
                    "not-object",
                )
            ):
                errors.append(f"{where}: expected {value[0][4:]} container")
            elif not _matches(value, names):
                shown = json.dumps(value)[:80]
                errors.append(f"{where}: expected {typespec}, got {shown}")
    return errors


def error_text(body):
    """First non-empty of error.message, message, error (AnythingLLM's order)."""
    if not isinstance(body, dict):
        return None
    err = body.get("error")
    candidates = (
        err.get("message") if isinstance(err, dict) else None,
        body.get("message"),
        err,
    )
    for candidate in candidates:
        if isinstance(candidate, str) and candidate:
            return candidate
    return None


def parse_sse(lines):
    """Turn an iterable of SSE text lines into [(event_name, data_str)]."""
    events = []
    event = None
    for line in lines:
        if not line:
            event = None
            continue
        if line.startswith("event:"):
            event = line[len("event:") :].strip()
        elif line.startswith("data:"):
            events.append((event, line[len("data:") :].strip()))
    return events


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def find_lemond(default_build_binary=None):
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--lemond-binary")
    args, _ = parser.parse_known_args()
    for candidate in (args.lemond_binary, default_build_binary):
        if candidate and os.path.exists(candidate):
            return candidate
    return shutil.which("lemond")


@contextlib.contextmanager
def launched_lemond(binary, config, extra_args=(), env_overrides=None, drop_env=()):
    workdir = tempfile.mkdtemp(prefix="lemond_contract_")
    cache_dir = os.path.join(workdir, "cache")
    config_dir = os.path.join(workdir, "config")
    os.makedirs(cache_dir)
    os.makedirs(config_dir)
    with open(os.path.join(config_dir, "config.json"), "w", encoding="utf-8") as f:
        json.dump({"config_version": 2, "websocket_port": free_port(), **config}, f)
    port = free_port()
    env = os.environ.copy()
    for name in drop_env:
        env.pop(name, None)
    env.update(env_overrides or {})
    stdout = open(os.path.join(workdir, "stdout.txt"), "w", encoding="utf-8")
    proc = subprocess.Popen(
        [binary, cache_dir, config_dir, "--port", str(port), *extra_args],
        stdout=stdout,
        stderr=subprocess.STDOUT,
        env=env,
    )
    root = f"http://127.0.0.1:{port}"
    try:
        deadline = time.time() + 90
        while True:
            if proc.poll() is not None or time.time() > deadline:
                with open(
                    os.path.join(workdir, "stdout.txt"),
                    encoding="utf-8",
                    errors="replace",
                ) as f:
                    tail = f.read()[-2000:]
                raise RuntimeError(f"launched lemond never became live:\n{tail}")
            try:
                if requests.get(f"{root}/live", timeout=2).status_code == 200:
                    break
            except requests.RequestException:
                pass
            time.sleep(0.5)
        yield proc, root, workdir
    finally:
        if proc.poll() is None:
            key = env.get("LEMONADE_ADMIN_API_KEY") or env.get("LEMONADE_API_KEY")
            try:
                requests.post(
                    f"{root}/internal/shutdown",
                    headers={"Authorization": f"Bearer {key}"} if key else {},
                    timeout=5,
                )
                proc.wait(timeout=15)
            except (requests.RequestException, subprocess.TimeoutExpired):
                pass
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=15)
        stdout.close()
        shutil.rmtree(workdir, ignore_errors=True)
