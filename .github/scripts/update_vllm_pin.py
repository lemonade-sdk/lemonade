#!/usr/bin/env python3
"""Find AMD's best vLLM device-all bundle per ROCm channel, or pin one.

    update_vllm_pin.py discover
        prints <channel>_stem= and <channel>_sha256= for stable and nightly;
        empty values mean "keep the current pin"
    update_vllm_pin.py write CHANNEL STEM SHA256
        sets vllm.rocm-CHANNEL and checksums.vllm.rocm-CHANNEL
    update_vllm_pin.py validated RESULTS_JSON CHANNEL STEM
        exits 0 when that validate_vllm.py results file shows STEM passing on
        the GPU as CHANNEL's bundle
    update_vllm_pin.py check [--base-ref REF]
        exits 0 when AMD's host has each pin: its .sha256 file gives the pinned
        checksum and its .tar.gz answers a HEAD request with a size. With
        --base-ref, only the channels whose pin or checksum differs from REF
        are checked. Exits 2 when all that went wrong is AMD's host not
        answering, and 1 for anything else.

Bundles are ranked by ROCm release, then vLLM version, then Python, then build
date, all read from the file name. A pin only ever moves to a higher rank, so
an old build published later cannot pull it back. Only dated files are
considered: a -latest alias is overwritten by every publish, so it can be
neither pinned nor hash-checked.
"""

from __future__ import annotations

import http.client
import json
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from typing import Callable, NamedTuple, Optional

CHANNELS = {
    "stable": "https://rocm.frameworks.amd.com/whl-multi-arch/vllm/tarball/",
    "nightly": "https://rocm.frameworks-nightlies.amd.com/whl-multi-arch-staging/vllm/tarball/",
}
# AMD publishes qualification records next to nightly bundles only.
QUALIFIED_GPUS = {"nightly": ("gfx1151", "gfx942", "gfx950")}
# Bundles that failed Lemonade's validation. Discovery passes over them, so a
# lower-ranked bundle that is still above the pin gets its turn.
REJECTED_STEMS: frozenset = frozenset()
VERSIONS_PATH = "src/cpp/resources/backend_versions.json"

STEM_RE = re.compile(
    r"vllm-portable-rocm-device-all-"
    r"(?P<version>[0-9][0-9A-Za-z.]*)_g[0-9a-f]+"
    r"\.d(?P<date>[0-9]{8})\.rocm(?P<rocm>[0-9]{3})-py(?P<python>[0-9]+)-x64"
)
HREF_RE = re.compile(r'href="([^"]+)\.tar\.gz"')
VERSION_RE = re.compile(
    r"(?P<release>[0-9]+(?:\.[0-9]+)*)"
    r"(?:\.?(?P<stage>dev|a|b|rc|post)(?P<number>[0-9]+))?"
)
# PEP 440 order: 1.0.dev1 < 1.0a1 < 1.0b1 < 1.0rc1 < 1.0 < 1.0.post1
STAGE_ORDER = {"dev": 0, "a": 1, "b": 2, "rc": 3, None: 4, "post": 5}
SHA256_RE = re.compile(r"[0-9a-f]{64}")
SIZE_RE = re.compile(r"[0-9]*[1-9][0-9]*")

Fetch = Callable[[str], Optional[str]]


class Bundle(NamedTuple):
    rank: tuple
    stem: str
    date: str


class Unreachable(Exception):
    """A URL that neither answered nor was reported missing."""


def warn(message: str) -> None:
    print(f"::warning::{message}", file=sys.stderr)


def fail(message: str) -> None:
    print(f"::error::{message}", file=sys.stderr)


def request(url: str, method: str, result: Callable, tries: int = 3):
    """`result(response)` for `url`, or None when it is missing. AMD's CDN
    answers a missing file with 403, and now and then a present one too, so
    that is retried. Raises Unreachable when a try failed any other way."""
    failure = None
    for attempt in range(tries):
        try:
            query = urllib.request.Request(url, method=method)
            with urllib.request.urlopen(query, timeout=60) as response:
                return result(response)
        except urllib.error.HTTPError as error:
            if error.code == 404:
                return None
            if error.code != 403:
                failure = repr(error)
        except (OSError, http.client.HTTPException, UnicodeDecodeError) as error:
            failure = repr(error)
        if attempt < tries - 1:
            time.sleep(5)
    if failure is not None:
        raise Unreachable(f"{url}: {failure}")
    return None


def fetch(url: str) -> Optional[str]:
    """Body of `url`, or None when it is missing or could not be read."""
    try:
        return request(url, "GET", lambda response: response.read().decode("utf-8"))
    except Unreachable:
        return None


def read(url: str, tries: int = 3) -> Optional[str]:
    """Body of `url`, or None when it is missing. Bytes that are not UTF-8
    become U+FFFD: a file that arrived, however broken, is not Unreachable."""
    return request(
        url, "GET", lambda response: response.read().decode("utf-8", "replace"), tries
    )


def head(url: str) -> Optional[tuple]:
    """(status, Content-Length header) of `url`, or None when it is missing."""
    return request(
        url,
        "HEAD",
        lambda response: (response.status, response.headers.get("Content-Length")),
    )


def version_key(version: str) -> Optional[tuple]:
    match = VERSION_RE.fullmatch(version)
    if not match:
        return None
    release = [int(part) for part in match["release"].split(".")]
    while len(release) > 1 and release[-1] == 0:
        release.pop()
    return (tuple(release), STAGE_ORDER[match["stage"]], int(match["number"] or 0))


def parse_bundle(stem: str) -> Optional[Bundle]:
    match = STEM_RE.fullmatch(stem)
    if not match:
        return None
    version = version_key(match["version"])
    if version is None:
        return None
    rank = (int(match["rocm"]), version, int(match["python"]), match["date"])
    return Bundle(rank, stem, match["date"])


def sidecar_sha256(index_url: str, stem: str, fetch_url: Fetch) -> Optional[str]:
    body = fetch_url(f"{index_url}{stem}.tar.gz.sha256")
    fields = (body or "").split()
    if (
        len(fields) != 2
        or not SHA256_RE.fullmatch(fields[0])
        or fields[1] != f"{stem}.tar.gz"
    ):
        return None
    return fields[0]


def qualified(index_url: str, stem: str, gpus: tuple, fetch_url: Fetch) -> bool:
    for gpu in gpus:
        body = fetch_url(f"{index_url}{stem}.qualification-{gpu}.json")
        try:
            record = json.loads(body or "")
        except ValueError:
            return False
        if (
            not isinstance(record, dict)
            or record.get("overall") != "pass"
            or record.get("promoted") is not True
        ):
            return False
    return True


def discover_channel(
    channel: str, current_pin: str, fetch_url: Fetch = fetch
) -> tuple[str, str]:
    """(stem, sha256) of the bundle to move `channel` to, or ("", "") to keep its pin."""
    index_url = CHANNELS[channel]
    current = parse_bundle(current_pin)
    if current is None:
        warn(f"vllm.rocm-{channel} pin '{current_pin}' is not a dated bundle name")
        return "", ""
    index = fetch_url(index_url)
    if index is None:
        warn(f"{channel}: could not read {index_url}")
        return "", ""

    bundles = []
    for name in HREF_RE.findall(index):
        bundle = parse_bundle(name)
        if bundle is not None:
            bundles.append(bundle)
        elif not name.endswith("-latest"):
            warn(f"{channel}: ignoring '{name}', not a dated bundle name")
    if not bundles:
        raise SystemExit(f"{channel}: no dated device-all bundle listed at {index_url}")

    newer = [b for b in bundles if b.date > current.date and b.rank < current.rank]
    if newer:
        skipped = max(newer, key=lambda b: b.date)
        warn(f"{channel}: {skipped.stem} is newer but ranks below the current pin")

    for bundle in sorted(bundles, key=lambda b: (b.rank, b.stem), reverse=True):
        if bundle.rank <= current.rank:
            break
        if bundle.stem in REJECTED_STEMS:
            warn(f"{channel}: skipping {bundle.stem}, it failed validation before")
            continue
        sha256 = sidecar_sha256(index_url, bundle.stem, fetch_url)
        if sha256 is None:
            warn(f"{channel}: skipping {bundle.stem}, no usable .sha256 file")
            continue
        gpus = QUALIFIED_GPUS.get(channel, ())
        if not qualified(index_url, bundle.stem, gpus, fetch_url):
            warn(f"{channel}: skipping {bundle.stem}, not qualified on {gpus}")
            continue
        return bundle.stem, sha256
    return "", ""


def discover(fetch_url: Fetch = fetch) -> dict:
    with open(VERSIONS_PATH, encoding="utf-8") as f:
        pins = json.load(f)["vllm"]
    result = {}
    for channel in CHANNELS:
        result[channel] = discover_channel(channel, pins[f"rocm-{channel}"], fetch_url)
    return result


def write(channel: str, stem: str, sha256: str) -> None:
    if channel not in CHANNELS:
        raise SystemExit(
            f"Unknown channel '{channel}': expected one of {list(CHANNELS)}"
        )
    if parse_bundle(stem) is None:
        raise SystemExit(f"Not a dated vLLM bundle name: {stem}")
    if not SHA256_RE.fullmatch(sha256):
        raise SystemExit(f"Not a SHA-256 hex digest: {sha256}")
    key = f"rocm-{channel}"
    with open(VERSIONS_PATH, encoding="utf-8") as f:
        data = json.load(f)
    if key not in data["vllm"]:
        raise SystemExit(f"backend_versions.json has no vllm.{key} pin to update")
    old = data["vllm"][key]
    data["vllm"][key] = stem
    data["checksums"]["vllm"][key] = {stem: {f"{stem}.tar.gz": f"sha256:{sha256}"}}
    with open(VERSIONS_PATH, "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, indent=2)
        f.write("\n")
    print(f"vllm.{key}: {old} -> {stem}")


def validated(results_path: str, channel: str, stem: str) -> bool:
    """True when validate_vllm.py's results file shows every model passing on the
    GPU with `stem` installed as `channel`'s bundle."""
    try:
        with open(results_path, encoding="utf-8") as f:
            results = json.load(f)
    except (OSError, ValueError):
        return False
    return (
        isinstance(results, list)
        and bool(results)
        and all(
            isinstance(record, dict)
            and record.get("pass") is True
            and record.get("gpu") == "PASS"
            and record.get("label") == f"rocm-{channel}"
            and record.get("pin") == stem
            for record in results
        )
    )


def pinned(data: dict, channel: str) -> tuple[str, str]:
    """(pin, checksum) of `channel`, with "" for what is absent and for a pin
    that is not a string."""
    key = f"rocm-{channel}"
    try:
        pin = data["vllm"][key]
    except (KeyError, TypeError):
        return "", ""
    if not isinstance(pin, str):
        return "", ""
    try:
        return pin, data["checksums"]["vllm"][key][pin][f"{pin}.tar.gz"]
    except (KeyError, TypeError):
        return pin, ""


def other_channel(channel: str, pin: str, fetch_url: Callable) -> str:
    """The channel whose host has `pin` when `channel`'s has not, or "". It only
    adds a hint, so that host is asked once and no answer counts as not there."""
    for other, index_url in CHANNELS.items():
        if other == channel:
            continue
        try:
            if fetch_url(f"{index_url}{pin}.tar.gz.sha256", tries=1):
                return other
        except Unreachable:
            pass
    return ""


def check_channel(
    channel: str, pin: str, checksum: str, fetch_url: Callable, head_url: Callable
) -> tuple[list, str]:
    """(what is wrong with `channel`'s pin on AMD's host, "" or the request that
    host did not answer, after which no more is asked)."""
    index_url = CHANNELS[channel]
    name = f"vllm.rocm-{channel} pin '{pin}'"
    if parse_bundle(pin) is None:
        return [f"{name} is not a dated bundle name"], ""
    sidecar_url = f"{index_url}{pin}.tar.gz.sha256"
    tarball_url = f"{index_url}{pin}.tar.gz"
    problems, unchecked = [], ""
    try:
        sidecar = fetch_url(sidecar_url)
        sha256 = sidecar_sha256(index_url, pin, lambda _: sidecar)
        if sidecar is None:
            other = other_channel(channel, pin, fetch_url)
            hint = f" (this bundle is on the {other} channel)" if other else ""
            problems.append(f"{name}: AMD does not publish {sidecar_url}{hint}")
        elif sha256 is None:
            problems.append(f"{name}: {sidecar_url} is not a usable .sha256 file")
        elif checksum != f"sha256:{sha256}":
            problems.append(
                f"{name}: pinned checksum '{checksum}' is not the sha256:{sha256}"
                f" that {sidecar_url} gives"
            )
        answer = head_url(tarball_url)
        if answer is None:
            problems.append(f"{name}: AMD does not publish {tarball_url}")
        elif answer[0] != 200 or not SIZE_RE.fullmatch(answer[1] or ""):
            problems.append(
                f"{name}: {tarball_url} answered HTTP {answer[0]} with"
                f" Content-Length {answer[1]}, expected 200 and a size"
            )
    except Unreachable as error:
        unchecked = f"{name} could not be checked, AMD's host did not answer: {error}"
    return problems, unchecked


def check(
    base_ref: Optional[str] = None,
    fetch_url: Callable = read,
    head_url: Callable = head,
) -> int:
    """0 when AMD's host has every checked pin with its pinned checksum, 2 when
    all that went wrong is that host not answering, 1 for anything else."""
    try:
        with open(VERSIONS_PATH, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError) as error:
        fail(f"Could not read {VERSIONS_PATH}: {error}")
        return 1
    channels = list(CHANNELS)
    if base_ref is not None:
        shown = subprocess.run(
            ["git", "show", f"{base_ref}:{VERSIONS_PATH}"], capture_output=True
        )
        if shown.returncode != 0:
            reason = " ".join(shown.stderr.decode("utf-8", "replace").split())
            fail(f"Could not read {VERSIONS_PATH} at {base_ref}: {reason}")
            return 1
        try:
            base = json.loads(shown.stdout)
        except ValueError as error:
            fail(f"{VERSIONS_PATH} at {base_ref} is not valid JSON: {error}")
            return 1
        channels = [c for c in channels if pinned(data, c) != pinned(base, c)]
        if not channels:
            print(f"No vLLM pin differs from {base_ref}; nothing to check")
    wrong = unanswered = False
    for channel in channels:
        pin, checksum = pinned(data, channel)
        problems, unchecked = check_channel(channel, pin, checksum, fetch_url, head_url)
        for problem in problems:
            fail(problem)
        if unchecked:
            fail(unchecked)
        if problems:
            wrong = True
        elif unchecked:
            unanswered = True
        else:
            print(f"vllm.rocm-{channel}: {pin} is on AMD's host with its checksum")
    return 1 if wrong else 2 if unanswered else 0


def main() -> None:
    if sys.argv[1:] == ["discover"]:
        for channel, (stem, sha256) in discover().items():
            print(f"{channel}_stem={stem}")
            print(f"{channel}_sha256={sha256}")
    elif sys.argv[1:2] == ["write"] and len(sys.argv) == 5:
        write(sys.argv[2], sys.argv[3], sys.argv[4])
    elif sys.argv[1:2] == ["validated"] and len(sys.argv) == 5:
        raise SystemExit(0 if validated(*sys.argv[2:5]) else 1)
    elif sys.argv[1:] == ["check"]:
        raise SystemExit(check())
    elif sys.argv[1:3] == ["check", "--base-ref"] and len(sys.argv) == 4:
        if not sys.argv[3]:
            raise SystemExit("check --base-ref needs a ref")
        raise SystemExit(check(sys.argv[3]))
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main()
