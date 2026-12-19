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
  - for every ROCm backend, the qualification-<archive>.json record of each
    <archive>.zip or <archive>.tar.gz archive;
  - when the release has a checksums.txt that lists one of those archives,
    the SHA-256 GitHub publishes for it. An archive it does not list is only
    a warning: the producers never replace a checksums.txt, so one written
    before a later archive was added stays behind. A checksums.txt that
    cannot be read in full is an error.
Container pins (<tag>@sha256:<digest>) are not release downloads and are
skipped.
The TheRock runtime tarball that rocm-stable also installs is not a release
file either: it is named from therock.url_mapping and therock.version as
written, and this script does not check it.

Usage:
    python .github/scripts/backend_pins.py                       # every pin
    python .github/scripts/backend_pins.py --base-ref origin/main  # pins whose downloads or rules differ
"""

from __future__ import annotations

import argparse
import http.client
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
    excluded: dict = field(default_factory=dict)


@dataclass
class Release:
    assets: dict
    checksums: dict | None = None
    # Why an uploaded checksums.txt could not be read.
    checksums_problem: str | None = None


@dataclass
class PinResult:
    label: str
    problems: list = field(default_factory=list)
    warnings: list = field(default_factory=list)
    # Whether a problem is the release lacking a file, or not existing at all.
    incomplete: bool = False

    @property
    def ok(self) -> bool:
        return not self.problems

    def lacks(self, message: str) -> None:
        self.problems.append(message)
        self.incomplete = True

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


def _literal_end(text: str, start: int) -> int | None:
    """The index after the string or character literal starting at `start`, or
    None when no literal starts there."""
    quote = text[start]
    if quote not in "\"'":
        return None
    # A quote after a digit or name is a digit separator (1'000), not a literal.
    if quote == "'" and start and (text[start - 1].isalnum() or text[start - 1] == "_"):
        return None
    index = start + 1
    while index < len(text) and text[index] != quote:
        index += 2 if text[index] == "\\" else 1
    return index + 1


def _without_comments(text: str) -> str:
    """C++ source with its comments blanked and its literals left as written."""
    out = []
    index = 0
    while index < len(text):
        end = _literal_end(text, index)
        if end is not None:
            out.append(text[index:end])
            index = end
        elif text.startswith("//", index):
            end = text.find("\n", index)
            index = len(text) if end == -1 else end
        elif text.startswith("/*", index):
            end = text.find("*/", index + 2)
            out.append(" ")
            index = len(text) if end == -1 else end + 2
        else:
            out.append(text[index])
            index += 1
    return "".join(out)


def _braced(text: str, start: int) -> str:
    """The brace group starting at `start` in comment-free C++ source."""
    depth = 0
    index = start
    while index < len(text):
        end = _literal_end(text, index)
        if end is not None:
            index = end
            continue
        if text[index] == "{":
            depth += 1
        elif text[index] == "}":
            depth -= 1
            if depth == 0:
                return text[start : index + 1]
        index += 1
    raise PinCheckError("unbalanced braces in C++ source")


def _groups(braced: str) -> list:
    """The brace groups directly inside a brace group."""
    groups = []
    index = 1
    while index < len(braced) - 1:
        end = _literal_end(braced, index)
        if end is not None:
            index = end
        elif braced[index] == "{":
            groups.append(_braced(braced, index))
            index += len(groups[-1])
        else:
            index += 1
    return groups


def _names(text: str) -> frozenset:
    return frozenset(re.findall(r'"([^"]*)"', text))


def read_support(path: str, text: str | None = None) -> dict:
    if text is None:
        text = Path(path).read_text(encoding="utf-8")
    text = _without_comments(text)
    rows = {}
    for match in ROW_RE.finditer(text):
        if match.group(1) in rows:
            continue
        # A row's brace groups, in BackendSupport's field order: supported_os,
        # devices, then arch_gates and excluded_families when it has them.
        groups = _groups(_braced(text, match.start()))
        if len(groups) < 2:
            raise PinCheckError(
                f"{path}: cannot read the OS and device lists of '{match.group(1)}'"
            )
        rows[match.group(1)] = SupportRow(
            os=_names(groups[0]),
            devices={
                device: _names(families)
                for device, families in DEVICE_RE.findall(groups[1])
            },
            gates={
                arch: (_names(os_names), _names(channels))
                for arch, os_names, channels in GATE_RE.findall(
                    groups[2] if len(groups) > 2 else ""
                )
            },
            excluded={
                device: _names(families)
                for device, families in DEVICE_RE.findall(
                    groups[3] if len(groups) > 3 else ""
                )
            },
        )
    if not rows:
        raise PinCheckError(f"{path}: no backend support rows found")
    return rows


def _matches_family(arch: str, token: str) -> bool:
    return arch == token or (
        len(token) > 1 and token.endswith("X") and arch.startswith(token[:-1])
    )


def _is_excluded(row: SupportRow, device: str, family: str) -> bool:
    """As device_matches_constraint() reads a row's excluded_families: an entry
    with an empty family set excludes every family of that device."""
    tokens = row.excluded.get(device)
    return tokens is not None and (
        not tokens or any(_matches_family(family, token) for token in tokens)
    )


def rocm_targets(
    row: SupportRow, families: dict, os_name: str, channel: str, isas=()
) -> list:
    """Asset targets Lemonade can download, as SystemInfo::backend_supports_arch
    and rocm_asset_family() resolve them. `isas` are the concrete GPU ISAs
    Lemonade knows besides the ones the families list. The descriptor's family
    tokens match by prefix, so these catalogs are the only list of concrete ISAs
    there is; see known_isas() for how a removed entry stays tracked."""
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
        if _is_excluded(row, "amd_gpu", arch):
            continue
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


def _section(versions: dict, name: str) -> dict:
    section = versions.get(name)
    return section if isinstance(section, dict) else {}


def known_isas(versions: dict) -> frozenset:
    """The rocm_asset_families keys and therock.architectures strings. With
    --base-ref the base's are kept as well, so an ISA deleted from both catalogs
    while a descriptor family token still matches it keeps needing an archive."""
    architectures = _section(versions, "therock").get("architectures")
    return frozenset(_section(versions, "rocm_asset_families")) | frozenset(
        isa for isa in architectures or () if isinstance(isa, str)
    )


def cuda_targets(row: SupportRow) -> list:
    sms = [
        sm
        for sm in row.devices.get("nvidia_gpu", ())
        if not _is_excluded(row, "nvidia_gpu", sm)
    ]
    if not sms:
        raise PinCheckError("the CUDA descriptor row lists no NVIDIA GPU targets")
    return sorted(sms, key=lambda sm: (len(sm), sm))


def llamacpp_has_sm_all(tag: str) -> bool:
    """As llamacpp_cuda_has_sm_all(): sm_all is an asset target, not a GPU
    architecture, so it is not in the descriptor."""
    return bool(re.fullmatch(r"b[0-9]{1,9}", tag)) and int(tag[1:]) >= 12644


def therock_version(versions: dict, major_minor: bool) -> str:
    """therock.version as each server's get_therock_version() puts it in an
    archive name: without one leading "v", and cut to major.minor for llamacpp.
    The servers use the value as written, so padding is an error here."""
    version = _section(versions, "therock").get("version")
    if not isinstance(version, str) or not version:
        raise PinCheckError("backend_versions.json has no therock.version")
    if version != version.strip():
        raise PinCheckError(
            f"therock.version {version!r} has surrounding whitespace, which "
            "Lemonade keeps in the names of the files it downloads"
        )
    version = version.removeprefix("v")
    return ".".join(version.split(".")[:2]) if major_minor else version


def sd_short_version(tag: str) -> str:
    parts = tag.split("-", 2)
    if len(parts) == 3 and parts[1].isascii() and parts[1].isdigit():
        return f"{parts[0]}-{parts[2]}"
    return tag


def _llamacpp_files(backend: str, tag: str, versions: dict, support: dict, isas=()):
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
        families = _section(versions, "rocm_asset_families")
        isas = known_isas(versions) | frozenset(isas)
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


def _sdcpp_files(backend: str, tag: str, versions: dict, support: dict, isas=()):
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


def downloads(
    recipe: str, backend: str, tag: str, versions: dict, support: dict, isas=()
):
    """(repo, [Download]) for every OS the backend's descriptor row offers.
    `isas` are concrete GPU ISAs to cover besides the ones `versions` names."""
    rules = {"llamacpp": _llamacpp_files, "sd-cpp": _sdcpp_files}
    if recipe not in rules:
        raise PinCheckError(f"no download rules for recipe {recipe}")
    row, repo, record, files = rules[recipe](backend, tag, versions, support, isas)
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


def parse_checksums(body: bytes | None) -> dict:
    """The digests a downloaded checksums.txt lists, in sha256sum's format. One
    that cannot be read in full raises: its archives would pass for unlisted."""
    if body is None:
        raise PinCheckError("checksums.txt could not be downloaded")
    try:
        text = body.decode("utf-8-sig")
    except UnicodeDecodeError:
        raise PinCheckError("checksums.txt is not UTF-8 text") from None
    sums = {}
    for number, line in enumerate(text.splitlines(), 1):
        parts = line.split()
        if not parts:
            continue
        if len(parts) != 2 or not SHA256_RE.fullmatch(parts[0]):
            raise PinCheckError(
                f"checksums.txt line {number} is not a '<sha256>  <file>' line"
            )
        sums[parts[1].lstrip("*").removeprefix("./")] = parts[0].lower()
    if not sums:
        raise PinCheckError("checksums.txt lists no file")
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
                raise PinCheckError(f"cannot fetch {url}: {error}") from error
        except (OSError, http.client.HTTPException) as error:
            if attempt == 3:
                raise PinCheckError(f"cannot fetch {url}: {error!r}") from error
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
        body = _get(checksums["browser_download_url"], auth=False)
        try:
            release.checksums = parse_checksums(body)
        except PinCheckError as error:
            release.checksums_problem = str(error)
    return release


class Checker:
    def __init__(self, versions: dict, fetch=fetch_release, isas=()):
        self.versions = versions
        self.isas = isas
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
        if any(character.isspace() for character in tag):
            return PinResult(
                f"{recipe}.{backend} = {tag!r}",
                ["the pin contains whitespace, so it names no release"],
            )
        try:
            repo, wanted = downloads(
                recipe, backend, tag, self.versions, self.support, self.isas
            )
        except PinCheckError as error:
            return PinResult(f"{recipe}.{backend} = {tag}", [str(error)])
        result = PinResult(f"{recipe}.{backend} = {tag} ({repo})")
        release = self.release(repo, tag)
        if release is None:
            result.lacks("no such release")
            return result
        listed = release.checksums
        if release.checksums_problem:
            result.problems.append(release.checksums_problem)
        elif listed is None and "checksums.txt" in release.assets:
            state = release.assets["checksums.txt"].get("state")
            result.lacks(f"checksums.txt is not fully uploaded (state {state})")
        unlisted = []
        for item in wanted:
            name = find_asset(release.assets, item.name)
            if name is None:
                if item.optional:
                    result.warnings.append(f"missing {item.name}")
                else:
                    result.lacks(f"missing {item.name}")
                continue
            for needed in [name] + ([record_name(name)] if item.record else []):
                asset = release.assets.get(needed)
                if asset is None:
                    result.lacks(f"missing {needed}")
                elif asset.get("state") != "uploaded":
                    result.lacks(
                        f"{needed} is not fully uploaded (state {asset.get('state')})"
                    )
            if listed is None:
                continue
            digest = release.assets[name].get("digest") or ""
            if name not in listed:
                unlisted.append(name)
            elif not digest.startswith("sha256:"):
                result.problems.append(f"GitHub publishes no SHA-256 for {name}")
            elif listed[name] != digest.removeprefix("sha256:"):
                result.problems.append(
                    f"checksums.txt lists {listed[name]} for {name}, but GitHub publishes {digest}"
                )
        if unlisted:
            result.warnings.append(
                f"checksums.txt does not list {len(unlisted)} archive(s) the "
                f"release holds: {', '.join(unlisted)}"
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
    text = _without_comments(text)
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
    pin of a recipe in `rules`, whose download rules themselves changed. Head's
    files cover the ISAs base names too, as Checker(head, isas=known_isas(base))
    checks them."""

    def plan(versions, support, recipe, backend, tag, isas=()):
        try:
            return downloads(recipe, backend, tag, versions, support, isas)
        except PinCheckError:
            return None

    base_isas = known_isas(base)
    changed = []
    for recipe, backend, tag in pins(head):
        section = base.get(recipe)
        base_tag = section.get(backend) if isinstance(section, dict) else None
        if (
            recipe in rules
            or base_tag != tag
            or plan(base, base_support, recipe, backend, tag)
            != plan(head, head_support, recipe, backend, tag, base_isas)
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
            checker.isas = known_isas(base)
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
    except subprocess.CalledProcessError as error:
        reason = (error.stderr or "").strip() or error
        print(annotate("error", f"git show failed: {reason}"), file=sys.stderr)
        return 1
    except (PinCheckError, json.JSONDecodeError) as error:
        print(annotate("error", str(error)), file=sys.stderr)
        return 1

    for result in results:
        result.print()
    failed = [result for result in results if not result.ok]
    if failed:
        print(
            "\nThese pins failed the check: "
            + "; ".join(result.label for result in failed)
            + "."
        )
        if any(result.incomplete for result in failed):
            print(
                "Where a release lacks a file Lemonade downloads, pin a release "
                "that holds it, or wait until the producer finishes it."
            )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
