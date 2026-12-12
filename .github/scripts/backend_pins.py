#!/usr/bin/env python3
"""Check that the llamacpp and sd-cpp pins in backend_versions.json name
releases holding every file Lemonade downloads for them.

A pin passes when its release, on that backend's own repo, holds in state
"uploaded":
  - the archive Lemonade downloads for the backend on each OS and GPU target
    the backend's descriptor offers it for, named as in the server's
    get_install_params();
  - for rocm-stable, those archives for the pinned therock.version as each
    server names it (major.minor for llamacpp, full for sd-cpp);
  - for every ROCm backend, each archive's qualification-<archive>.json
    record;
  - when the release has a checksums.txt, a line for each of those archives
    with the SHA-256 GitHub publishes for it.
Container pins (<tag>@sha256:<digest>) are not release downloads and are
skipped.

Usage:
    python .github/scripts/backend_pins.py                       # every pin
    python .github/scripts/backend_pins.py --base-ref origin/main  # pins whose downloads or rules differ
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

VERSIONS_PATH = "src/cpp/resources/backend_versions.json"
DESCRIPTORS = {
    "llamacpp": "src/cpp/include/lemon/backends/llamacpp/llamacpp.h",
    "sd-cpp": "src/cpp/include/lemon/backends/sdcpp/sdcpp.h",
}
# The server functions that name the downloads, mirrored by the rules below.
RULE_SOURCES = {
    "llamacpp": {
        "src/cpp/server/backends/llamacpp/llamacpp_server.cpp": (
            "LlamaCppServer::get_install_params",
            "get_therock_version",
            "trim_to_major_minor",
            "trim_version_prefix",
        ),
        "src/cpp/server/system_info.cpp": ("SystemInfo::rocm_asset_family",),
        "src/cpp/server/system_info_utils.h": (
            "llamacpp_cuda_has_sm_all",
            "llamacpp_cuda_build_number",
        ),
    },
    "sd-cpp": {
        "src/cpp/server/backends/sdcpp/sdcpp_server.cpp": (
            "SDServer::get_install_params",
            "get_therock_version",
            "trim_version_prefix",
        ),
    },
}
SELF_PATH = ".github/scripts/backend_pins.py"
CONTAINER_PIN_RE = re.compile(r"@sha256:[0-9a-f]{64}$")
ARCHIVE_SUFFIXES = (".tar.gz", ".tar.xz", ".zip", ".7z")
ROW_RE = re.compile(r'\{"([\w-]+)",\s*BackendTier::\w+,\s*BackendFormat::\w+,')
DEVICE_RE = re.compile(r'\{"(\w+)",\s*(\{[^{}]*\})\}')
GATE_RE = re.compile(r'\{"(gfx\w+)",\s*\{\s*(\{[^{}]*\}),\s*(\{[^{}]*\})\s*\}\}')
SHA256_RE = re.compile(r"[0-9a-fA-F]{64}")
API = "https://api.github.com"


class PinCheckError(Exception):
    pass


@dataclass(frozen=True)
class Download:
    name: str
    record: bool = False
    optional: bool = False


@dataclass(frozen=True)
class SupportRow:
    os: frozenset
    devices: dict
    gates: dict


@dataclass
class Release:
    assets: dict
    checksums: dict | None = None


@dataclass
class PinResult:
    label: str
    problems: list = field(default_factory=list)
    warnings: list = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return not self.problems

    def print(self) -> None:
        for message in self.warnings:
            print(annotate("warning", f"{self.label}: {message}"))
        for message in self.problems:
            print(annotate("error", f"{self.label}: {message}"))
        if self.ok:
            print(f"{self.label}: ok")


def annotate(level: str, message: str) -> str:
    if os.environ.get("GITHUB_ACTIONS") == "true":
        return f"::{level}::{message}"
    return f"{level}: {message}"


def _braced(text: str, start: int) -> str:
    depth = 0
    for index in range(start, len(text)):
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
    raise PinCheckError("unbalanced braces in a backend descriptor")


def _names(text: str) -> frozenset:
    return frozenset(re.findall(r'"([^"]*)"', text))


def read_support(path: str, text: str | None = None) -> dict:
    if text is None:
        text = Path(path).read_text(encoding="utf-8")
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"(?m)^\s*//.*$", "", text)
    rows = {}
    for match in ROW_RE.finditer(text):
        if match.group(1) in rows:
            continue
        row = _braced(text, match.start())
        os_set = re.match(r"\s*(\{[^{}]*\})", row[match.end() - match.start() :])
        if not os_set:
            raise PinCheckError(
                f"{path}: cannot read the OS list of '{match.group(1)}'"
            )
        rows[match.group(1)] = SupportRow(
            os=_names(os_set.group(1)),
            devices={
                device: _names(families)
                for device, families in DEVICE_RE.findall(row)
                if not device.startswith("gfx")
            },
            gates={
                arch: (_names(os_names), _names(channels))
                for arch, os_names, channels in GATE_RE.findall(row)
            },
        )
    if not rows:
        raise PinCheckError(f"{path}: no backend support rows found")
    return rows


def _matches_family(arch: str, token: str) -> bool:
    return arch == token or (
        len(token) > 1 and token.endswith("X") and arch.startswith(token[:-1])
    )


def rocm_targets(
    row: SupportRow, families: dict, os_name: str, channel: str, isas=()
) -> list:
    """Asset targets Lemonade can download, as SystemInfo::backend_supports_arch
    and rocm_asset_family() resolve them. `isas` are the concrete GPU ISAs
    Lemonade knows besides the ones the families list."""
    archs = row.devices.get("amd_gpu")
    if not archs:
        raise PinCheckError("the ROCm descriptor row lists no AMD GPU targets")
    targets = set()
    # The runtime maps the detected ISA (e.g. gfx1100) through the families and
    # uses an unlisted one verbatim, so each known ISA under a supported family
    # token decides its own archive.
    concrete = {
        isa
        for isa in set(families) | set(isas)
        if any(_matches_family(isa, t) for t in archs)
    }
    for arch in set(archs) | concrete:
        gate = row.gates.get(arch)
        if gate is None:
            gate = next(
                (row.gates[t] for t in sorted(row.gates) if _matches_family(arch, t)),
                None,
            )
        if gate and (
            (gate[0] and os_name not in gate[0]) or (gate[1] and channel not in gate[1])
        ):
            continue
        family = families.get(arch, arch)
        targets.add(family if isinstance(family, str) else arch)
    return sorted(targets)


def cuda_targets(row: SupportRow) -> list:
    sms = row.devices.get("nvidia_gpu")
    if not sms:
        raise PinCheckError("the CUDA descriptor row lists no NVIDIA GPU targets")
    return sorted(sms, key=lambda sm: (len(sm), sm))


def llamacpp_has_sm_all(tag: str) -> bool:
    """As llamacpp_cuda_has_sm_all(): sm_all is an asset target, not a GPU
    architecture, so it is not in the descriptor."""
    return bool(re.fullmatch(r"b\d{1,9}", tag)) and int(tag[1:]) >= 12644


def therock_version(versions: dict, major_minor: bool) -> str:
    version = versions.get("therock", {}).get("version")
    if not isinstance(version, str) or not version.strip():
        raise PinCheckError("backend_versions.json has no therock.version")
    version = version.strip().removeprefix("v")
    return ".".join(version.split(".")[:2]) if major_minor else version


def sd_short_version(tag: str) -> str:
    parts = tag.split("-", 2)
    if len(parts) == 3 and parts[1].isdigit():
        return f"{parts[0]}-{parts[2]}"
    return tag


def _llamacpp_files(backend: str, tag: str, versions: dict, support: dict):
    row = "rocm" if backend.startswith("rocm-") else backend
    if backend == "rocm-stable":
        rocm = therock_version(versions, major_minor=True)
        return (
            row,
            "lemonade-sdk/llama.cpp",
            True,
            {
                "windows": [f"llama-{tag}-bin-win-rocm-{rocm}-x64.zip"],
                "linux": [f"llama-{tag}-bin-ubuntu-rocm-{rocm}-x64.tar.gz"],
            },
        )
    if backend == "rocm-nightly":
        families = versions.get("rocm_asset_families", {})
        isas = versions.get("therock", {}).get("architectures", [])
        return (
            row,
            "lemonade-sdk/llamacpp-rocm",
            True,
            {
                os_name: [
                    f"llama-{tag}-{prefix}-rocm-{target}-x64.zip"
                    for target in rocm_targets(
                        _row(support, "llamacpp", row),
                        families,
                        os_name,
                        "nightly",
                        isas,
                    )
                ]
                for os_name, prefix in (("windows", "windows"), ("linux", "ubuntu"))
            },
        )
    if backend == "cuda":
        sms = cuda_targets(_row(support, "llamacpp", row))
        if llamacpp_has_sm_all(tag):
            sms.append("sm_all")
        return (
            row,
            "lemonade-sdk/llama.cpp",
            False,
            {
                "windows": [f"llama-{tag}-windows-cuda-{sm}-x64.7z" for sm in sms],
                "linux": [
                    f"llama-{tag}-ubuntu-cuda-{sm}-{arch}.tar.xz"
                    for sm in sms
                    for arch in ("x64", "arm64")
                ],
            },
        )
    if backend == "metal":
        return (
            row,
            "ggml-org/llama.cpp",
            False,
            {
                "macos": [f"llama-{tag}-bin-macos-arm64.tar.gz"],
            },
        )
    if backend == "cpu":
        return (
            row,
            "ggml-org/llama.cpp",
            False,
            {
                "windows": [f"llama-{tag}-bin-win-cpu-x64.zip"],
                "linux": [
                    f"llama-{tag}-bin-ubuntu-x64.tar.gz",
                    f"llama-{tag}-bin-ubuntu-arm64.tar.gz",
                ],
            },
        )
    if backend == "vulkan":
        return (
            row,
            "ggml-org/llama.cpp",
            False,
            {
                "windows": [f"llama-{tag}-bin-win-vulkan-x64.zip"],
                "linux": [
                    f"llama-{tag}-bin-ubuntu-vulkan-x64.tar.gz",
                    f"llama-{tag}-bin-ubuntu-vulkan-arm64.tar.gz",
                ],
            },
        )
    raise PinCheckError(f"no download rule for llamacpp.{backend}")


def _sdcpp_files(backend: str, tag: str, versions: dict, support: dict):
    sd = f"sd-{sd_short_version(tag)}"
    row = "rocm" if backend.startswith("rocm-") else backend
    repo = "lemonade-sdk/stable-diffusion.cpp"
    if backend == "rocm-stable":
        rocm = therock_version(versions, major_minor=False)
        return (
            row,
            repo,
            True,
            {
                "windows": [f"{sd}-bin-win-rocm-{rocm}-x64.zip"],
                "linux": [f"{sd}-bin-Linux-Ubuntu-24.04-x86_64-rocm-{rocm}.zip"],
            },
        )
    if backend == "cuda":
        sms = cuda_targets(_row(support, "sd-cpp", row))
        return (
            row,
            repo,
            False,
            {
                "windows": [f"{sd}-windows-cuda-{sm}-x64.zip" for sm in sms],
                "linux": [f"{sd}-ubuntu-cuda-{sm}-x64.tar.xz" for sm in sms]
                + [
                    # Only sm_121 is built for arm64 so far.
                    Download(
                        f"{sd}-ubuntu-cuda-{sm}-arm64.tar.xz", optional=sm != "sm_121"
                    )
                    for sm in sms
                ],
            },
        )
    if backend == "metal":
        return row, repo, False, {"macos": [f"{sd}-bin-Darwin-macOS-*-arm64.zip"]}
    if backend == "cpu":
        return (
            row,
            repo,
            False,
            {
                "windows": [f"{sd}-bin-win-cpu-x64.zip"],
                "linux": [f"{sd}-bin-Linux-Ubuntu-24.04-x86_64.zip"],
            },
        )
    if backend == "vulkan":
        return (
            row,
            repo,
            False,
            {
                "windows": [f"{sd}-bin-win-vulkan-x64.zip"],
                "linux": [f"{sd}-bin-Linux-Ubuntu-24.04-x86_64-vulkan.zip"],
            },
        )
    raise PinCheckError(f"no download rule for sd-cpp.{backend}")


def _row(support: dict, recipe: str, name: str) -> SupportRow:
    row = support[recipe].get(name)
    if row is None:
        raise PinCheckError(f"{DESCRIPTORS[recipe]} has no '{name}' support row")
    return row


def downloads(recipe: str, backend: str, tag: str, versions: dict, support: dict):
    """(repo, [Download]) for every OS the backend's descriptor row offers."""
    rules = {"llamacpp": _llamacpp_files, "sd-cpp": _sdcpp_files}
    if recipe not in rules:
        raise PinCheckError(f"no download rules for recipe {recipe}")
    row, repo, record, files = rules[recipe](backend, tag, versions, support)
    offered = _row(support, recipe, row).os
    items = []
    for os_name, names in files.items():
        if os_name not in offered:
            continue
        for item in names:
            items.append(
                item if isinstance(item, Download) else Download(item, record=record)
            )
    if not items:
        raise PinCheckError(f"{recipe}.{backend} downloads nothing on any OS")
    return repo, items


def record_name(archive: str) -> str:
    for suffix in ARCHIVE_SUFFIXES:
        if archive.endswith(suffix):
            return f"qualification-{archive[: -len(suffix)]}.json"
    raise PinCheckError(f"{archive} is not a known archive type")


def find_asset(assets: dict, pattern: str) -> str | None:
    if "*" not in pattern:
        return pattern if pattern in assets else None
    regex = re.compile(
        "^" + ".*".join(re.escape(part) for part in pattern.split("*")) + "$"
    )
    return next((name for name in assets if regex.match(name)), None)


def parse_checksums(text: str) -> dict:
    sums = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 2 and SHA256_RE.fullmatch(parts[0]):
            sums[parts[1].lstrip("*")] = parts[0].lower()
    return sums


def _get(url: str, auth: bool = True) -> bytes | None:
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "lemonade-backend-pins",
    }
    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN")
    if auth and token:
        headers["Authorization"] = f"Bearer {token}"
    for attempt in range(1, 4):
        try:
            request = urllib.request.Request(url, headers=headers)
            with urllib.request.urlopen(request, timeout=60) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            if error.code == 404:
                return None
            if error.code < 500 or attempt == 3:
                raise
        except (urllib.error.URLError, TimeoutError, ConnectionError):
            if attempt == 3:
                raise
        time.sleep(5 * attempt)
    return None


def fetch_release(repo: str, tag: str) -> Release | None:
    body = _get(f"{API}/repos/{repo}/releases/tags/{tag}")
    if body is None:
        return None
    release_id = json.loads(body)["id"]
    assets = {}
    page = 1
    while True:
        body = _get(
            f"{API}/repos/{repo}/releases/{release_id}/assets?per_page=100&page={page}"
        )
        batch = json.loads(body) if body else []
        for asset in batch:
            assets[asset["name"]] = asset
        if len(batch) < 100:
            break
        page += 1
    release = Release(assets)
    checksums = assets.get("checksums.txt")
    if checksums and checksums.get("state") == "uploaded":
        # urllib forwards headers across redirects; keep the token off the storage host.
        text = _get(checksums["browser_download_url"], auth=False)
        release.checksums = (
            parse_checksums(text.decode("utf-8")) if text is not None else {}
        )
    return release


class Checker:
    def __init__(self, versions: dict, fetch=fetch_release):
        self.versions = versions
        self.support = {
            recipe: read_support(path) for recipe, path in DESCRIPTORS.items()
        }
        self._fetch = fetch
        self._releases = {}

    def release(self, repo: str, tag: str) -> Release | None:
        if (repo, tag) not in self._releases:
            self._releases[(repo, tag)] = self._fetch(repo, tag)
        return self._releases[(repo, tag)]

    def check(self, recipe: str, backend: str, tag: str) -> PinResult:
        try:
            repo, wanted = downloads(recipe, backend, tag, self.versions, self.support)
        except PinCheckError as error:
            return PinResult(f"{recipe}.{backend} = {tag}", [str(error)])
        result = PinResult(f"{recipe}.{backend} = {tag} ({repo})")
        release = self.release(repo, tag)
        if release is None:
            result.problems.append("no such release")
            return result
        listed = release.checksums
        if "checksums.txt" in release.assets and listed is None:
            state = release.assets["checksums.txt"].get("state")
            result.problems.append(
                f"checksums.txt is not fully uploaded (state {state})"
            )
        for item in wanted:
            name = find_asset(release.assets, item.name)
            if name is None:
                (result.warnings if item.optional else result.problems).append(
                    f"missing {item.name}"
                )
                continue
            for needed in [name] + ([record_name(name)] if item.record else []):
                asset = release.assets.get(needed)
                if asset is None:
                    result.problems.append(f"missing {needed}")
                elif asset.get("state") != "uploaded":
                    result.problems.append(
                        f"{needed} is not fully uploaded (state {asset.get('state')})"
                    )
            if listed is None:
                continue
            digest = release.assets[name].get("digest") or ""
            if name not in listed:
                result.problems.append(f"checksums.txt does not list {name}")
            elif not digest.startswith("sha256:"):
                result.problems.append(f"GitHub publishes no SHA-256 for {name}")
            elif listed[name] != digest.removeprefix("sha256:"):
                result.problems.append(
                    f"checksums.txt lists {listed[name]} for {name}, but GitHub publishes {digest}"
                )
        return result


def pins(versions: dict) -> list:
    selected = []
    for recipe in DESCRIPTORS:
        section = versions.get(recipe)
        if not isinstance(section, dict):
            raise PinCheckError(f"backend_versions.json has no {recipe} object")
        for backend, tag in section.items():
            if isinstance(tag, str) and not CONTAINER_PIN_RE.search(tag):
                selected.append((recipe, backend, tag))
    return selected


def function_bodies(path: str, names, text: str | None = None) -> list:
    """The bodies of the named C++ functions defined in a source file."""
    if text is None:
        text = Path(path).read_text(encoding="utf-8")
    bodies = []
    for name in names:
        body = None
        for match in re.finditer(rf"\b{re.escape(name)}\s*\(", text):
            close = text.find(")", match.end())
            brace = re.match(r"\s*\{", text[close + 1 :]) if close != -1 else None
            if brace:
                body = _braced(text, close + brace.end())
                break
        if body is None:
            raise PinCheckError(f"{path}: cannot find the definition of {name}")
        bodies.append(body)
    return bodies


def changed_rules(show) -> set:
    """The recipes whose download rules differ from base's: the server functions
    that name the downloads, or this script. `show(path)` returns base's file."""
    try:
        if show(SELF_PATH) != Path(SELF_PATH).read_text(encoding="utf-8"):
            return set(RULE_SOURCES)
    except subprocess.CalledProcessError:
        return set(RULE_SOURCES)
    changed = set()
    for recipe, sources in RULE_SOURCES.items():
        for path, names in sources.items():
            head = function_bodies(path, names)
            try:
                base = function_bodies(path, names, show(path))
            except (PinCheckError, subprocess.CalledProcessError):
                base = None
            if base != head:
                changed.add(recipe)
    return changed


def changed_pins(
    head: dict, base: dict, head_support: dict, base_support: dict, rules=()
) -> list:
    """The head pins whose tag or downloaded files differ from base's, and every
    pin of a recipe in `rules`, whose download rules themselves changed."""

    def plan(versions, support, recipe, backend, tag):
        try:
            return downloads(recipe, backend, tag, versions, support)
        except PinCheckError:
            return None

    changed = []
    for recipe, backend, tag in pins(head):
        section = base.get(recipe)
        base_tag = section.get(backend) if isinstance(section, dict) else None
        if (
            recipe in rules
            or base_tag != tag
            or plan(base, base_support, recipe, backend, tag)
            != plan(head, head_support, recipe, backend, tag)
        ):
            changed.append((recipe, backend, tag))
    return changed


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Check llamacpp and sd-cpp pins against their GitHub releases."
    )
    parser.add_argument("--versions", default=VERSIONS_PATH)
    parser.add_argument(
        "--base-ref",
        help="Check only the pins whose tag, downloaded files or download rules differ "
        "from this git ref's",
    )
    args = parser.parse_args(argv)

    try:
        versions = json.loads(Path(args.versions).read_text(encoding="utf-8"))
        checker = Checker(versions)
        selected = pins(versions)
        if args.base_ref:

            def show(path):
                return subprocess.run(
                    ["git", "show", f"{args.base_ref}:{path}"],
                    check=True,
                    capture_output=True,
                    encoding="utf-8",
                ).stdout

            base = json.loads(show(VERSIONS_PATH))
            base_support = {
                recipe: read_support(path, show(path))
                for recipe, path in DESCRIPTORS.items()
            }
            selected = changed_pins(
                versions, base, checker.support, base_support, changed_rules(show)
            )
            if not selected:
                print(f"No llamacpp or sd-cpp pin differs from {args.base_ref}.")
                return 0
        results = [checker.check(*pin) for pin in selected]
    except (
        PinCheckError,
        urllib.error.URLError,
        subprocess.CalledProcessError,
    ) as error:
        print(annotate("error", str(error)), file=sys.stderr)
        return 1

    for result in results:
        result.print()
    failed = [result.label for result in results if not result.ok]
    if failed:
        print(
            "\nThese pins name releases that lack files Lemonade downloads: "
            + "; ".join(failed)
            + ". Pin a release that holds them, or wait until the producer finishes it."
        )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
