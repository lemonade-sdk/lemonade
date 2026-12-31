#!/usr/bin/env python3
"""Check a configured backend in a private lemond instance."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from contextlib import contextmanager
from dataclasses import dataclass

REPO = Path(__file__).resolve().parents[1]
SERVER_TIMEOUT = 600
PASS = "pass"
FAIL = "fail"
NOT_TESTED = "not tested"
NOT_APPLICABLE = "not applicable"
CHECKS = (
    "lifecycle",
    "inference",
    "reference",
    "eviction",
    "device",
    "telemetry",
    "memory",
)
IDENTITY_FIELDS = ("definition_id", "definition_hash", "execution_id")
PCI_ADDRESS = re.compile(r"([0-9a-f]{4,8}):([0-9a-f]{2}:[0-9a-f]{2}\.[0-7])")


class CheckError(Exception):
    pass


class Client:
    def __init__(self, port, key, admin):
        self.base = f"http://127.0.0.1:{port}"
        self.key = key
        self.admin = admin
        self.opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))

    def call(self, path, body=None, timeout=20, *, admin=False):
        request = urllib.request.Request(
            self.base + path,
            data=None if body is None else json.dumps(body).encode(),
            headers={
                "Authorization": "Bearer " + (self.admin if admin else self.key),
                "Content-Type": "application/json",
            },
        )
        try:
            with self.opener.open(request, timeout=timeout) as response:
                raw = response.read()
        except urllib.error.HTTPError as error:
            with error:
                message = error.read(1024).decode(errors="replace")
            raise CheckError(f"{path} returned HTTP {error.code}: {message}") from error
        return (
            raw.decode(errors="replace")
            if path == "/metrics"
            else json.loads(raw or b"{}")
        )

    def health(self):
        return self.call("/v1/health?backend_execution=true")

    def requires_key(self):
        try:
            with self.opener.open(self.base + "/v1/health", timeout=2):
                return False
        except urllib.error.HTTPError as error:
            with error:
                return error.code == 401

    def model(self, name):
        return next(
            (m for m in self.health()["all_models_loaded"] if m["model_name"] == name),
            None,
        )

    def register(self, role, recipe, checkpoint, labels=()):
        return self.call(
            "/v1/models/register",
            {
                "model_name": "user." + role,
                "recipe": recipe,
                "checkpoint": str(checkpoint),
                "source": "local_path",
                "labels": list(labels),
            },
        )["model_name"]


def engine_config(source):
    bins = {}
    if source:
        for name, section in json.loads(source.read_text()).items():
            if isinstance(section, dict):
                selected = {
                    key: value for key, value in section.items() if key.endswith("_bin")
                }
                if selected:
                    bins[name] = selected
    return {
        **bins,
        "offline": True,
        "auto_check_model_updates": False,
        "auto_update_models": False,
        "disable_model_filtering": True,
        "inhibit_suspend": False,
        "broadcast": False,
        "websocket_port": 0,
        "max_loaded_models": 1,
        "global_timeout": SERVER_TIMEOUT,
    }


@contextmanager
def private_server(binary, root, config, definitions):
    cfg = root / "config"
    cfg.mkdir()
    (cfg / "config.json").write_text(json.dumps(config), encoding="utf-8")
    target = cfg / "backends.d"
    target.mkdir()
    for path in definitions:
        shutil.copyfile(path, target / path.name)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    key, admin = secrets.token_urlsafe(32), secrets.token_urlsafe(32)
    env = os.environ.copy()
    env.pop("STATE_DIRECTORY", None)
    env.update(
        LEMONADE_API_KEY=key,
        LEMONADE_ADMIN_API_KEY=admin,
        XDG_CONFIG_HOME=str(root / "xdg-config"),
        XDG_CACHE_HOME=str(root / "xdg-cache"),
        TMPDIR=str(root),
    )
    if os.environ.get("LEMONADE_CONFORMANCE_CPU_ONLY") == "1":
        for variable in (
            "CUDA_VISIBLE_DEVICES",
            "HIP_VISIBLE_DEVICES",
            "ROCR_VISIBLE_DEVICES",
            "GGML_VK_VISIBLE_DEVICES",
        ):
            env[variable] = "-1"
    client = Client(port, key, admin)
    with (root / "lemond.log").open("wb") as log:
        proc = subprocess.Popen(
            [
                str(binary),
                str(root / "cache"),
                str(cfg),
                "--host",
                "127.0.0.1",
                "--port",
                str(port),
                "--no-broadcast",
                "--log-file",
                "disabled",
            ],
            stdout=log,
            stderr=log,
            env=env,
        )
        ready = False
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and proc.poll() is None:
                try:
                    ready = (
                        client.health().get("status") == "ok"
                        and client.requires_key()
                        and proc.poll() is None
                    )
                except (CheckError, OSError, ValueError):
                    pass
                if ready:
                    break
                time.sleep(0.1)
            if not ready:
                raise CheckError(
                    f"Private lemond did not start. See {root / 'lemond.log'}"
                )
            yield client
        finally:
            graceful = False
            if proc.poll() is None:
                if ready:
                    try:
                        if (
                            client.requires_key()
                            and client.health().get("status") == "ok"
                            and proc.poll() is None
                        ):
                            client.call(
                                "/internal/shutdown", {}, timeout=10, admin=True
                            )
                            graceful = proc.wait(timeout=25) == 0
                    except (CheckError, OSError, subprocess.TimeoutExpired):
                        pass
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
            if ready and not graceful and sys.exc_info()[0] is None:
                raise CheckError(
                    f"The private lemond did not shut down cleanly. See {root / 'lemond.log'}"
                )


def command(args):
    try:
        return subprocess.run(
            args, capture_output=True, text=True, timeout=5, check=False
        )
    except (OSError, subprocess.SubprocessError):
        return None


def process_start(pid):
    if not sys.platform.startswith("linux") or type(pid) is not int or pid <= 0:
        return None
    try:
        stat = Path(f"/proc/{pid}/stat").read_text()
        return stat.rsplit(")", 1)[1].split()[19]
    except FileNotFoundError:
        return ""
    except (OSError, IndexError):
        return None


@dataclass(frozen=True)
class Process:
    pid: int | None = None
    start: str | None = None
    runtime: str | None = None
    container: str | None = None

    def exists(self):
        if self.container:
            if self.runtime == "podman":
                result = command(
                    ["podman", "container", "exists", "--", self.container]
                )
                return {0: True, 1: False}.get(result.returncode) if result else None
            if self.runtime == "docker":
                result = command(
                    [
                        "docker",
                        "container",
                        "ls",
                        "-a",
                        "--format",
                        "{{.Names}}",
                    ]
                )
                if result and result.returncode == 0:
                    return self.container in result.stdout.splitlines()
            return None
        if not self.start:
            return None
        current = process_start(self.pid)
        return current == self.start if current is not None else None

    def gone(self):
        if self.exists() is False:
            return True
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            exists = self.exists()
            if exists is not True:
                return None if exists is None else True
            time.sleep(0.2)
        return False


def observed_process(row):
    identity = row["backend_execution"]
    name = identity.get("container_name")
    if name:
        if not re.fullmatch(r"lemonade-[A-Za-z0-9_.-]+", name):
            raise CheckError("lemond reported an invalid container name")
        return Process(runtime=identity.get("container_runtime"), container=name)
    pid = row.get("pid")
    return Process(pid=pid, start=process_start(pid))


def pci(value):
    address = PCI_ADDRESS.fullmatch(value.strip().lower())
    if address:
        return f"{int(address[1], 16):04x}:{address[2]}"
    return None


def drm_devices(text):
    fields = dict(line.split(":", 1) for line in text.splitlines() if ":" in line)
    address = pci(fields.get("drm-pdev", ""))
    if not address:
        return set()
    for key, value in fields.items():
        if key == "drm-resident-vram" or (
            key.startswith(("drm-engine-", "drm-cycles-"))
            and not key.startswith("drm-engine-capacity-")
        ):
            parts = value.split()
            if parts and parts[0].isdigit() and int(parts[0]) > 0:
                return {address}
    return set()


def gpu_devices(process):
    if process.container or not process.start or process.exists() is not True:
        return set()
    devices = set()
    try:
        for fd in Path(f"/proc/{process.pid}/fdinfo").iterdir():
            try:
                devices.update(drm_devices(fd.read_text(errors="replace")))
            except OSError:
                continue
    except OSError:
        pass
    apps = command(
        [
            "nvidia-smi",
            "--query-compute-apps=pid,gpu_uuid,used_gpu_memory",
            "--format=csv,noheader,nounits",
        ]
    )
    if apps and apps.returncode == 0:
        uuids = {
            row[1].strip()
            for row in csv.reader(apps.stdout.splitlines())
            if len(row) == 3
            and row[0].strip() == str(process.pid)
            and row[2].strip().isdigit()
            and int(row[2]) > 0
        }
        if uuids:
            inventory = command(
                [
                    "nvidia-smi",
                    "--query-gpu=uuid,pci.bus_id",
                    "--format=csv,noheader,nounits",
                ]
            )
            if inventory and inventory.returncode == 0:
                for row in csv.reader(inventory.stdout.splitlines()):
                    if (
                        len(row) == 2
                        and row[0].strip() in uuids
                        and (address := pci(row[1]))
                    ):
                        devices.add(address)
    return devices if process.exists() is True else set()


def metrics_for(text, model):
    escaped = model.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
    label = re.compile(
        r'(?:\{|,)\s*model_name="' + re.escape(escaped) + r'"\s*(?:,|\})'
    )
    return any(
        line.startswith("lemonade_llamacpp_") and label.search(line)
        for line in text.splitlines()
    )


def _is_nonneg_int(value):
    return type(value) is int and value >= 0


def validate_reference(ref):
    if not isinstance(ref, dict):
        return "reference: must be a JSON object"
    if not isinstance(ref.get("prompt"), str) or not ref["prompt"]:
        return "reference: prompt must be a non-empty string"
    max_tokens = ref.get("max_tokens")
    if type(max_tokens) is not int or max_tokens < 1:
        return "reference: max_tokens must be an int >= 1"
    sha = ref.get("sha256", "")
    if (
        not isinstance(sha, str)
        or len(sha) != 64
        or not all(c in "0123456789abcdefABCDEF" for c in sha)
    ):
        return "reference: sha256 must be exactly 64 hex characters"
    return None


def parse_reference_arg(raw):
    path = Path(raw)
    text = path.read_text(encoding="utf-8") if path.is_file() else raw
    parsed = json.loads(text)
    if not isinstance(parsed, dict):
        raise CheckError("--reference must name a JSON object or file")
    return parsed


def validate_memory_payload(memory):
    if not isinstance(memory, dict):
        return False, "Memory report is not a JSON object"
    if "error" in memory:
        return False, f"Memory report failed: {memory['error']}"
    devices = memory.get("devices")
    if not isinstance(devices, list):
        return False, "Memory report missing devices array"
    device_sum = 0
    for item in devices:
        if not isinstance(item, dict):
            return False, "Memory report device entry is not an object"
        uuid = item.get("uuid")
        if not isinstance(uuid, str) or not uuid:
            return False, "Memory report device missing uuid"
        if not _is_nonneg_int(item.get("bytes")):
            return False, f"Memory report device {uuid} has invalid bytes"
        if type(item.get("evictable")) is not bool:
            return False, f"Memory report device {uuid} has invalid evictable flag"
        device_sum += item["bytes"]
    for field in ("pinned_host", "remote", "disk", "local_bytes"):
        if not _is_nonneg_int(memory.get(field)):
            return False, f"Memory report has invalid {field}"
    expected_local = memory["pinned_host"] + device_sum
    if memory["local_bytes"] != expected_local:
        return (
            False,
            f"Memory report local_bytes ({memory['local_bytes']}) != devices + pinned_host ({expected_local})",
        )
    return (
        True,
        f"Reported {memory['local_bytes']} local bytes across {len(devices)} device(s)",
    )


def engine_telemetry_ok(entry):
    if not isinstance(entry, dict) or not entry or "error" in entry:
        return False
    return any(
        value is not None and not (isinstance(value, dict) and "error" in value)
        for value in entry.values()
    )


def selected_backend(facts, requested):
    selector = facts.get("backend_selector")
    fixed = facts.get("fixed_backend")
    if selector and requested and selector != requested:
        raise CheckError(
            f"The definition selects {selector}, but --backend requests {requested}"
        )
    if isinstance(fixed, str) and requested and fixed != requested:
        raise CheckError(f"The definition fixes the backend to {fixed}")
    backend = selector or requested or (fixed if isinstance(fixed, str) else None)
    option = facts.get("backend_option")
    if requested and not option and not fixed:
        raise CheckError("The definition has no backend selection option")
    return backend, {option: backend} if backend and option else {}


def run(
    client,
    facts,
    model,
    other=None,
    backend=None,
    device=None,
    address=None,
    reference=None,
):
    expected_backend, options = selected_backend(facts, backend)
    timeout = facts.get("readiness_timeout")
    if isinstance(timeout, dict):
        timeout = max(SERVER_TIMEOUT, timeout["floor_seconds"])
    timeout = (timeout if isinstance(timeout, int) else SERVER_TIMEOUT) + 120
    checks = {}
    report = {"definition": facts, "model": model, "checks": checks}

    def checked_model(name):
        row = client.model(name)
        if not row or row.get("recipe") != facts["recipe"]:
            raise CheckError(
                f"lemond did not report {name} loaded under {facts['recipe']}"
            )
        identity = row.get("backend_execution", {})
        if any(
            not facts.get(key) or identity.get(key) != facts[key]
            for key in IDENTITY_FIELDS
        ):
            raise CheckError(f"{name} ran under a different or unreported definition")
        if not identity.get("backend") or (
            expected_backend and identity["backend"] != expected_backend
        ):
            raise CheckError(
                f"Expected backend {expected_backend}, got {identity.get('backend')}"
            )
        report["execution"] = identity
        return row

    def loaded(name, extra=None):
        client.call(
            "/v1/load", {"model_name": name, **options, **(extra or {})}, timeout
        )
        return checked_model(name)

    def unloaded(name):
        if client.model(name):
            client.call("/v1/unload", {"model_name": name}, timeout=120)
        if client.model(name):
            raise CheckError(f"{name} is still loaded")

    def verified_exit(process, seen):
        if seen is not True:
            return NOT_TESTED, "The engine process or container could not be observed"
        gone = process.gone()
        if gone is None:
            return (
                NOT_TESTED,
                "The engine process or container status became unavailable",
            )
        if not gone:
            return FAIL, "The engine process or container still exists"
        return PASS, "Observed the engine start and exit"

    def lifecycle():
        process = observed_process(loaded(model))
        seen = process.exists()
        unloaded(model)
        return verified_exit(process, seen)

    def inference():
        loaded(model)
        response = client.call(
            "/v1/chat/completions",
            {
                "model": model,
                "max_tokens": 40,
                "messages": [{"role": "user", "content": "What is a lighthouse for?"}],
            },
            timeout,
        )
        checked_model(model)
        message = (response.get("choices") or [{}])[0].get("message", {})
        answer = message.get("content") or message.get("reasoning_content") or ""
        if not isinstance(answer, str) or not answer.strip():
            return FAIL, "Chat returned no answer"
        return PASS, "Received a chat answer"

    def reference_check():
        problem = validate_reference(reference)
        if problem:
            return FAIL, problem
        loaded(model)
        response = client.call(
            "/v1/chat/completions",
            {
                "model": model,
                "max_tokens": reference["max_tokens"],
                "temperature": 0,
                "messages": [{"role": "user", "content": reference["prompt"]}],
            },
            timeout,
        )
        checked_model(model)
        try:
            text = response["choices"][0]["message"]["content"]
        except (KeyError, IndexError, TypeError):
            return FAIL, "reference: no answer text"
        if not isinstance(text, str):
            return FAIL, "reference: no answer text"
        got = hashlib.sha256(text.encode("utf-8")).hexdigest()
        want = reference["sha256"].lower()
        return (
            PASS if got == want else FAIL,
            f"reference: expected {want[:12]} got {got[:12]}",
        )

    def eviction():
        first = loaded(model)
        pool = first.get("slot_pool")
        limits = client.health().get("max_models", {})
        if (
            first.get("pinned")
            or not pool
            or pool == "unmetered"
            or limits.get(first.get("type")) != 1
        ):
            return (
                NOT_APPLICABLE,
                "The first model does not occupy an unpinned one-slot pool",
            )
        process = observed_process(first)
        seen = process.exists()
        second = loaded(other)
        if second.get("slot_pool") != pool:
            return NOT_APPLICABLE, "The models occupy different residency pools"
        if client.model(model):
            return FAIL, "The second load did not evict the first model"
        status, detail = verified_exit(process, seen)
        return status, f"The second load removed the first model from health. {detail}"

    def device_placement():
        option = facts["device_option"]
        row = loaded(model, {option: device})
        if row.get("recipe_options", {}).get(option) != device:
            return FAIL, "lemond did not report the requested effective device option"
        devices = gpu_devices(observed_process(row))
        if not devices:
            return NOT_TESTED, "No per-process GPU activity was observable"
        return (
            PASS if devices == {address} else FAIL,
            f"Requested {address}. Observed activity on {', '.join(sorted(devices))}",
        )

    def telemetry():
        loaded(model)
        if facts.get("exposes_prometheus_metrics"):
            metrics = client.call("/metrics")
            checked_model(model)
            if metrics_for(metrics, model):
                return PASS, "Found forwarded engine samples for the loaded model"
        if facts.get("has_engine_telemetry"):
            stats = client.call("/v1/stats")
            checked_model(model)
            entry = (stats.get("engine_telemetry") or {}).get(model)
            if engine_telemetry_ok(entry):
                return (
                    PASS,
                    "Found engine_telemetry samples in /v1/stats for the loaded model",
                )
            if isinstance(entry, dict) and "error" in entry:
                return FAIL, f"engine_telemetry error: {entry['error']}"
            return (
                FAIL,
                "No valid engine_telemetry entry in /v1/stats for the loaded model",
            )
        return FAIL, "No forwarded engine samples for the loaded model"

    def memory():
        loaded(model)
        stats = client.call("/v1/stats")
        checked_model(model)
        entry = (stats.get("engine_telemetry") or {}).get(model)
        if not isinstance(entry, dict) or "memory" not in entry:
            return (
                FAIL,
                "No engine_telemetry memory report in /v1/stats for the loaded model",
            )
        ok, detail = validate_memory_payload(entry["memory"])
        return PASS if ok else FAIL, detail

    chat = any(
        op.get("operation") == "chat_completion"
        and op.get("delivery") == "buffered"
        and op.get("provenance") == "implemented"
        and "chat" in op.get("model_modes", [])
        for op in facts.get("operations", [])
    )
    for name, check, skip in (
        ("lifecycle", lifecycle, None),
        (
            "inference",
            inference,
            None if chat else (NOT_APPLICABLE, "No buffered chat operation"),
        ),
        (
            "reference",
            reference_check,
            (
                (NOT_APPLICABLE, "No buffered chat operation")
                if not chat
                else (
                    None
                    if reference is not None
                    else (
                        NOT_TESTED,
                        "Supply --reference with prompt, max_tokens, and sha256",
                    )
                )
            ),
        ),
        (
            "eviction",
            eviction,
            None if other else (NOT_TESTED, "Supply a second checkpoint"),
        ),
        (
            "device",
            device_placement,
            (
                (NOT_APPLICABLE, "No device option")
                if not facts.get("device_option")
                else (
                    None
                    if device and address
                    else (NOT_TESTED, "Supply a device value and PCI address")
                )
            ),
        ),
        (
            "telemetry",
            telemetry,
            (
                None
                if facts.get("exposes_prometheus_metrics")
                or facts.get("has_engine_telemetry")
                else (
                    NOT_APPLICABLE,
                    "The definition does not declare Prometheus or engine telemetry",
                )
            ),
        ),
        (
            "memory",
            memory,
            (
                None
                if facts.get("has_memory_telemetry")
                else (
                    NOT_APPLICABLE,
                    "The definition does not declare telemetry.memory_path",
                )
            ),
        ),
    ):
        if skip:
            status, detail = skip
        else:
            status, detail = FAIL, "Check interrupted"
            try:
                status, detail = check()
            except (CheckError, OSError, ValueError, KeyError, TypeError) as error:
                status, detail = FAIL, str(error)
            finally:
                for model_name in (model, other):
                    if model_name:
                        try:
                            unloaded(model_name)
                        except (
                            CheckError,
                            OSError,
                            ValueError,
                            KeyError,
                            TypeError,
                        ) as error:
                            status, detail = FAIL, f"{detail}. Cleanup failed: {error}"
        checks[name] = {"status": status, "detail": detail}
    return report


def configured_sources(definition, directories):
    sources = {}
    for directory in directories:
        for path in directory.glob("*.json"):
            if path.name in sources and path.resolve() != sources[path.name].resolve():
                raise CheckError(f"Duplicate definition filename: {path.name}")
            sources[path.name] = path
    path = Path(definition)
    if path.suffix == ".json":
        if path.name in sources and path.resolve() != sources[path.name].resolve():
            raise CheckError(f"Duplicate definition filename: {path.name}")
        sources[path.name] = path
        definition = json.loads(path.read_text(encoding="utf-8"))["id"]
    return definition, list(sources.values())


def adapter_inputs(args):
    if not args.lemond.startswith(("http://", "https://")):
        return
    binary = os.environ.get("LEMONADE_CONFORMANCE_ADAPTER_LEMOND")
    address = urllib.parse.urlsplit(args.lemond)
    if (
        not binary
        or address.hostname != "127.0.0.1"
        or len(args.backends_d) != 1
        or not args.cpu_only
    ):
        raise CheckError("--lemond must name an executable")
    config = args.backends_d[0].resolve().parent
    models = json.loads((config / "user_models.json").read_text(encoding="utf-8"))
    model, other = str(args.model), str(args.other) if args.other else None
    args.lemond = binary
    args.engine_config = config / "config.json"
    args.model = Path(models[model]["checkpoint"])
    args.other = Path(models[other]["checkpoint"]) if other else None
    args.label = models[model].get("labels", [])


def adapter_report(report):
    checks = report["checks"]
    levels = {
        "L1": (
            checks["lifecycle"]
            if checks["lifecycle"]["status"] != PASS
            else checks["inference"]
        ),
        "L2": checks["eviction"],
        "L3": checks["device"],
        "L4": checks["telemetry"],
    }
    earned = 0
    report["levels"] = {}
    for name, check in levels.items():
        status = check["status"]
        report["levels"][name] = {
            "status": (
                "FAIL"
                if status == FAIL
                else "not gradable" if status == NOT_APPLICABLE else status
            ),
            "detail": check["detail"],
        }
        if status == PASS and name == f"L{earned + 1}":
            earned += 1
    report["earned"] = earned


def forward_adapter_log(source, config):
    # The pinned adapter replaces the report's log with this file's tail.
    target = config.parent.parent / "logs" / "lemond.log"
    if not source.is_file() or not target.is_file():
        return
    with source.open("rb") as log:
        end = log.seek(0, os.SEEK_END)
        log.seek(max(0, end - 5000))
        tail = log.read().decode("utf-8", errors="replace")
    with target.open("a", encoding="utf-8") as log:
        log.write("\nPrivate conformance daemon:\n" + tail + "\n")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--lemond",
        default=str(REPO / "build" / "lemond"),
        help="lemond executable",
    )
    parser.add_argument(
        "--definition", required=True, help="built-in ID or external definition file"
    )
    parser.add_argument("--backends-d", type=Path, action="append", default=[])
    parser.add_argument(
        "--engine-config",
        type=Path,
        help="read backend *_bin settings from this JSON file",
    )
    parser.add_argument(
        "--model", type=Path, required=True, help="existing local checkpoint"
    )
    parser.add_argument("--other", type=Path, help="second local checkpoint")
    parser.add_argument(
        "--label", action="append", default=[], help="model label, repeat for more"
    )
    parser.add_argument(
        "--backend",
        help="backend selector for a definition with several implementations",
    )
    parser.add_argument("--expected-hash", help="require this resolved definition hash")
    parser.add_argument("--device", help="requested device option value")
    parser.add_argument("--gpu-pci", help="expected GPU PCI address for --device")
    parser.add_argument(
        "--reference",
        help="JSON file or inline JSON object with prompt, max_tokens, and sha256",
    )
    parser.add_argument(
        "--work-dir",
        type=Path,
        default=Path(tempfile.gettempdir()) / "lemonade-conformance",
        help="parent directory for each run's private server state",
    )
    parser.add_argument(
        "--require",
        choices=CHECKS,
        action="append",
        default=[],
        help="check that must pass",
    )
    parser.add_argument("--cpu-only", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--device-gpu", type=int, help=argparse.SUPPRESS)
    parser.add_argument("--builtin-dir", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    adapter = args.lemond.startswith(("http://", "https://")) and bool(
        os.environ.get("LEMONADE_CONFORMANCE_ADAPTER_LEMOND")
    )
    try:
        adapter_inputs(args)
        if not adapter and (
            args.device_gpu is not None or args.builtin_dir is not None
        ):
            raise CheckError("Use --gpu-pci and the definition catalog")
        if args.gpu_pci is not None:
            args.gpu_pci = pci(args.gpu_pci)
            if not args.gpu_pci or args.device is None:
                raise CheckError("A valid --gpu-pci and --device are required together")
        definition, sources = configured_sources(args.definition, args.backends_d)
        reference = parse_reference_arg(args.reference) if args.reference else None
        checkpoint = args.model.resolve(strict=True)
        other = args.other.resolve(strict=True) if args.other else None
        if other == checkpoint and not adapter:
            raise CheckError("--other must name a distinct checkpoint")
        args.work_dir.mkdir(parents=True, exist_ok=True)
        root = Path(tempfile.mkdtemp(prefix="run-", dir=args.work_dir.resolve()))
        config = engine_config(args.engine_config)
        if adapter:
            config["log_level"] = "debug"
        with private_server(
            Path(args.lemond).resolve(strict=True),
            root,
            config,
            sources,
        ) as client:
            query = urllib.parse.urlencode({"definition": definition})
            facts = client.call("/v1/backends/schema?" + query)["definition"]
            if args.expected_hash and facts["definition_hash"] != args.expected_hash:
                raise CheckError("The daemon resolved a different definition hash")
            model = client.register(
                "conformance-a", facts["recipe"], checkpoint, args.label
            )
            other_name = (
                client.register("conformance-b", facts["recipe"], other, args.label)
                if other
                else None
            )
            report = run(
                client,
                facts,
                model,
                other_name,
                args.backend,
                args.device,
                args.gpu_pci,
                reference=reference,
            )
        report["log"] = str(root / "lemond.log")
        if adapter:
            adapter_report(report)
            l1 = report["levels"]["L1"]
            if l1["status"] == "FAIL":
                try:
                    forward_adapter_log(root / "lemond.log", args.engine_config)
                except OSError as error:
                    l1["detail"] += f". Could not forward the daemon log: {error}"
    except (CheckError, OSError, ValueError, KeyError, TypeError) as error:
        if args.json:
            report = {"error": str(error)}
            if adapter:
                report.update(
                    earned=0, levels={"L1": {"status": "FAIL", "detail": str(error)}}
                )
            print(json.dumps(report))
        else:
            print(str(error), file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        for name, result in report["checks"].items():
            print(f"{name}: {result['status']} — {result['detail']}")
        print(f"log: {report['log']}")
    if adapter:
        return 0 if report["earned"] >= 1 else 1
    checks = report["checks"]
    return int(
        any(result["status"] == FAIL for result in checks.values())
        or any(checks[name]["status"] != PASS for name in args.require)
    )


if __name__ == "__main__":
    sys.exit(main())
