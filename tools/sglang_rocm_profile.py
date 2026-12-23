#!/usr/bin/env python3
"""Verify SGLang ROCm environment profiles written by lemonade-sdk/sglang-build.

A profile pins every wheel of one SGLang environment by URL, SHA-256 and size.
Lemonade installs it with uv in wheel-only, hash-checked mode and never
resolves dependencies on the user's machine.

  check DIR   Verify a local sglang-build output directory or extracted
              workflow artifact before Lemonade installs it from there:
              SHA256SUMS, manifest.json, each built wheel's metadata, tags and
              GPU code, the prebuilt aiter core, and lemonade-profile.json.

  pin FILE    Verify a published lemonade-profile-<gpu>.json by downloading
              every wheel and checking its SHA-256 and size. With
              --write-resource, store it as the built-in profile for its GPU.
"""

import argparse
import hashlib
import json
import re
import sys
import urllib.request
import zipfile
from pathlib import Path
from urllib.parse import unquote, urlparse

TARGETS = {"gfx1151"}
BUILT_HERE = {"sglang", "sglang-kernel", "amd-aiter", "rocm", "lemonade-sglang-rocm"}
ROCM_STACK = {"torch", "torchvision", "torchaudio", "triton", "pytorch-triton-rocm"}
PYPI_HOSTS = {"files.pythonhosted.org", "pypi.org"}
CUDA_PREFIXES = ("nvidia-", "cuda-", "cupy-cuda")
# Used with fullmatch only: re.match and $ accept a trailing newline, which
# Lemonade's parser refuses.
SHA256_RE = re.compile(r"[0-9a-f]{64}")
SAFE_URL_RE = re.compile(r"[!$%&()*+,\-./0-9:;=@A-Z\[\]^_a-z{|}~]+")
NAME_RE = re.compile(r"[A-Za-z0-9]([A-Za-z0-9._-]*[A-Za-z0-9])?")
PYTHON_RE = re.compile(r"3\.[0-9]+\.[0-9]+")
GLIBC_RE = re.compile(r"[0-9]+\.[0-9]+")
LINUX_X86_64_RE = re.compile(r"(linux|manylinux[0-9_]*)_x86_64")
PLUGIN = "lemonade-sglang-rocm"
RESOURCE = Path(__file__).resolve().parent.parent / (
    "src/cpp/resources/sglang_rocm_profiles.json"
)


class ProfileError(Exception):
    pass


def normalize(name):
    return re.sub(r"[-_.]+", "-", name).lower()


def sha256_of(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def read_sha256sums(path):
    sums = {}
    for line in path.read_text().splitlines():
        if not line.strip():
            continue
        digest, _, name = line.partition(" ")
        name = name.strip().lstrip("*")
        if name.startswith("./"):
            name = name[2:]
        if not SHA256_RE.fullmatch(digest) or not name:
            raise ProfileError(f"SHA256SUMS: malformed line {line!r}")
        sums[name] = digest
    return sums


def wheel_info(path):
    """Metadata headers and member names of a wheel, after a CRC check."""
    with zipfile.ZipFile(path) as wheel:
        if wheel.testzip() is not None:
            raise ProfileError(f"{path.name}: corrupted archive member")
        members = wheel.namelist()
        dist_info = {m.split("/", 1)[0] for m in members if ".dist-info/" in m}
        if len(dist_info) != 1:
            raise ProfileError(f"{path.name}: expected one .dist-info directory")
        info = dist_info.pop()
        headers = {"Requires-Dist": [], "Tag": []}
        for member in ("METADATA", "WHEEL"):
            for line in wheel.read(f"{info}/{member}").decode().splitlines():
                if not line.strip():
                    break
                key, _, value = line.partition(":")
                if isinstance(headers.get(key), list):
                    headers[key].append(value.strip())
                else:
                    headers.setdefault(key, value.strip())
        common_ops = [
            wheel.read(m)
            for m in members
            if m.startswith("sgl_kernel/common_ops") and m.endswith(".so")
        ]
    return headers, members, common_ops


def unconditional_requirements(requires):
    names = set()
    for requirement in requires:
        spec, _, marker = requirement.partition(";")
        if "extra ==" in marker:
            continue
        match = re.match(r"[A-Za-z0-9][A-Za-z0-9._-]*", spec.strip())
        if match:
            names.add(normalize(match.group(0)))
    return names


def check_profile(profile, local):
    """The rules Lemonade's parser applies (sglang_profile.cpp parse_profile).

    test/cpp/fixtures/sglang_profiles.json holds the cases both must judge alike.
    """
    if not isinstance(profile, dict):
        raise ProfileError("profile: expected a JSON object")
    if type(profile.get("schema_version")) is not int or profile["schema_version"] != 1:
        raise ProfileError("profile: schema_version must be 1")
    for key in ("id", "target", "python", "sglang_source"):
        if not isinstance(profile.get(key), str) or not profile[key]:
            raise ProfileError(f"profile: needs a non-empty string '{key}'")
    if "min_glibc" in profile and not (
        isinstance(profile["min_glibc"], str)
        and GLIBC_RE.fullmatch(profile["min_glibc"])
    ):
        raise ProfileError("profile: min_glibc must be a version such as 2.39")
    if profile["target"] not in TARGETS:
        raise ProfileError(f"profile: target {profile['target']} is not supported")
    if not PYTHON_RE.fullmatch(profile["python"]):
        raise ProfileError("profile: python must be an exact CPython version")
    expect = profile.get("expect")
    if not isinstance(expect, dict):
        raise ProfileError("profile: missing 'expect' object")
    for key in ("sglang", "sglang-kernel", "torch", "hip"):
        if not isinstance(expect.get(key), str) or not expect[key]:
            raise ProfileError(f"profile: expect needs '{key}'")
    if not isinstance(expect.get("cxx11_abi"), bool) or expect.get("aiter") is not True:
        raise ProfileError("profile: expect.cxx11_abi must be a bool, aiter true")

    entries = profile.get("packages")
    if not isinstance(entries, list) or not entries:
        raise ProfileError("profile: packages must be a non-empty array")
    packages = {}
    for entry in entries:
        if not isinstance(entry, dict):
            raise ProfileError("profile: each package must be an object")
        raw = entry.get("name")
        if not isinstance(raw, str) or not NAME_RE.fullmatch(raw):
            raise ProfileError(f"profile: invalid package name {raw!r}")
        name = normalize(raw)
        if name in packages:
            raise ProfileError(f"profile: duplicate package {name!r}")
        version = entry.get("version")
        if not isinstance(version, str) or not version or re.search(r"\s", version):
            raise ProfileError(f"profile: {name} needs a version without spaces")
        if not isinstance(entry.get("sha256"), str) or not SHA256_RE.fullmatch(
            entry["sha256"]
        ):
            raise ProfileError(f"profile: {name} needs a lowercase hex sha256")
        if type(entry.get("size")) is not int or entry["size"] <= 0:
            raise ProfileError(f"profile: {name} needs a positive size")
        url = entry.get("url")
        if (
            not isinstance(url, str)
            or not url.endswith(".whl")
            or not SAFE_URL_RE.fullmatch(url)
        ):
            raise ProfileError(f"profile: {name} must name a .whl URL")
        bare = "/" not in url and ":" not in url
        if not (
            url.startswith("https://")
            or (local and (url.startswith("file:///") or bare))
        ):
            raise ProfileError(
                f"profile: {name} must use an https URL"
                + (", a file URL or a wheel file name" if local else "")
            )
        parsed = urlparse(url)
        if "@" in parsed.netloc:
            raise ProfileError(f"profile: {name} URL carries credentials")
        if name.startswith(CUDA_PREFIXES):
            raise ProfileError(f"profile: CUDA package {name}")
        if name in ROCM_STACK and parsed.hostname in PYPI_HOSTS:
            raise ProfileError(f"profile: {name} from PyPI is a CUDA build")
        packages[name] = entry
    for name, key in (("sglang", "sglang"), ("sglang-kernel", "sglang-kernel")):
        if packages.get(name, {}).get("version") != expect[key]:
            raise ProfileError(f"profile: {name} does not match expect.{key}")
    if packages.get("torch", {}).get("version") != expect["torch"]:
        raise ProfileError("profile: torch does not match expect.torch")
    if "amd-aiter" not in packages and "aiter" not in packages:
        raise ProfileError("profile: no aiter wheel; SGLang imports aiter on ROCm")
    if PLUGIN not in packages:
        raise ProfileError(
            f"profile: no {PLUGIN} wheel; Lemonade refuses a profile without it"
        )
    return packages


def check_dist(dist):
    """Verify a wheel directory and return its profile and a summary."""
    sums = read_sha256sums(dist / "SHA256SUMS")
    for name, digest in sums.items():
        if sha256_of(dist / name) != digest:
            raise ProfileError(f"{name}: SHA-256 does not match SHA256SUMS")
    for required in ("manifest.json", "lemonade-profile.json"):
        if required not in sums:
            raise ProfileError(f"SHA256SUMS does not cover {required}")
    unlisted = {p.name for p in dist.glob("*.whl")} - set(sums)
    if unlisted:
        raise ProfileError(f"wheels missing from SHA256SUMS: {sorted(unlisted)}")

    manifest = json.loads((dist / "manifest.json").read_text())
    if not isinstance(manifest, dict) or not isinstance(
        manifest.get("wheels", {}), dict
    ):
        raise ProfileError("manifest.json: expected an object with a wheels object")
    target = manifest.get("target")
    if target not in TARGETS:
        raise ProfileError(f"manifest.json: unsupported target {target!r}")
    profile = json.loads((dist / "lemonade-profile.json").read_text())
    packages = check_profile(profile, local=True)
    if profile["target"] != target:
        raise ProfileError("lemonade-profile.json is for another target")
    for key in ("torch", "hip", "cxx11_abi"):
        if profile["expect"][key] != manifest.get(key):
            raise ProfileError(f"lemonade-profile.json: expect.{key} != manifest")
    if profile.get("min_glibc") != manifest.get("glibc"):
        raise ProfileError("lemonade-profile.json: min_glibc != manifest glibc")

    built = {}
    for filename, record in sorted(manifest.get("wheels", {}).items()):
        path = dist / filename
        if (
            not isinstance(record, dict)
            or record.get("sha256") != sums.get(filename)
            or record.get("bytes") != path.stat().st_size
        ):
            raise ProfileError(f"{filename}: hash or size differs from manifest.json")
        headers, members, common_ops = wheel_info(path)
        name = normalize(headers.get("Name", ""))
        if name not in BUILT_HERE or name in built:
            raise ProfileError(f"{filename}: unexpected or duplicate wheel {name!r}")
        python_tag, abi_tag, platform_tag = filename[: -len(".whl")].split("-")[-3:]
        abis = {"cp312": {"cp312", "abi3"}, "py3": {"none"}}.get(python_tag, set())
        platforms = platform_tag.split(".")
        if abi_tag not in abis or not (
            platforms == ["any"] or all(LINUX_X86_64_RE.fullmatch(p) for p in platforms)
        ):
            raise ProfileError(f"{filename}: not a CPython 3.12 Linux x86_64 wheel")
        if name in ("sglang", "sglang-kernel") and f"lemonade.{target}" not in (
            headers.get("Version", "")
        ):
            raise ProfileError(f"{filename}: version does not name {target}")
        if name == "sglang-kernel" and not any(
            target.encode() in blob for blob in common_ops
        ):
            raise ProfileError(
                f"{filename}: sgl_kernel.common_ops has no {target} code"
            )
        if name == "amd-aiter" and not any(
            re.match(r"^aiter/jit/module_aiter_core[^/]*\.so$", m) for m in members
        ):
            raise ProfileError(
                f"{filename}: no prebuilt aiter/jit/module_aiter_core; importing aiter "
                "would need a ROCm compiler"
            )
        if name == "rocm" and "rocm_sdk/__init__.py" not in members:
            raise ProfileError(f"{filename}: not the rocm meta package")
        entry = packages.get(name)
        if not entry or entry["url"] != filename or entry["sha256"] != record["sha256"]:
            raise ProfileError(f"lemonade-profile.json does not pin {filename}")
        if entry["size"] != record["bytes"] or entry["version"] != headers["Version"]:
            raise ProfileError(f"lemonade-profile.json: {filename} size or version")
        built[name] = headers
    missing = BUILT_HERE - set(built)
    if missing:
        raise ProfileError(f"missing built wheels: {sorted(missing)}")
    for name, headers in built.items():
        absent = unconditional_requirements(headers["Requires-Dist"]) - set(packages)
        if absent:
            raise ProfileError(f"{name} requires {sorted(absent)}, not in the profile")
    stray = [
        n for n, e in packages.items() if "/" not in e["url"] and n not in BUILT_HERE
    ]
    if stray:
        raise ProfileError(f"profile names local files not built here: {stray}")
    return profile, manifest


def verify_download(entry):
    digest = hashlib.sha256()
    size = 0
    with urllib.request.urlopen(entry["url"]) as response:
        while chunk := response.read(1 << 20):
            size += len(chunk)
            if size > entry["size"]:
                raise ProfileError(
                    f"{entry['url']}: more than the pinned {entry['size']} bytes"
                )
            digest.update(chunk)
    if digest.hexdigest() != entry["sha256"] or size != entry["size"]:
        raise ProfileError(f"{entry['url']}: downloaded SHA-256 or size differs")


def check_wheel_names(packages):
    """Lemonade judges each wheel by its entry name, so that must be the wheel's."""
    for name, entry in packages.items():
        filename = unquote(urlparse(entry["url"]).path.rsplit("/", 1)[-1])
        if normalize(filename[: -len(".whl")].split("-", 1)[0]) != name:
            raise ProfileError(f"profile: {name} points at the wheel {filename}")


def pin(profile, write_resource, resource_path=RESOURCE, fetch=verify_download):
    check_wheel_names(check_profile(profile, local=False))
    for entry in profile["packages"]:
        fetch(entry)
    if write_resource:
        resource = json.loads(resource_path.read_text())
        resource["targets"][profile["target"]] = {"profile": profile}
        resource_path.write_text(json.dumps(resource, indent=2) + "\n")


def summary(profile):
    total = sum(p["size"] for p in profile["packages"])
    tested = profile.get("hardware_tested", False)
    return (
        f"{profile['id']}: {len(profile['packages'])} wheels, {total / 1e9:.2f} GB, "
        f"python {profile['python']}, torch {profile['expect']['torch']}, "
        f"hardware_tested={str(tested).lower()}"
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    check = sub.add_parser("check", help="verify a local wheel directory")
    check.add_argument("dist", type=Path)
    pin_cmd = sub.add_parser("pin", help="verify a published profile by download")
    pin_cmd.add_argument("profile", type=Path)
    pin_cmd.add_argument("--write-resource", action="store_true")
    args = parser.parse_args(argv)
    try:
        if args.command == "check":
            profile, _ = check_dist(args.dist)
        else:
            profile = json.loads(args.profile.read_text())
            pin(profile, args.write_resource)
    except (ProfileError, OSError, KeyError, ValueError, zipfile.BadZipFile) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(summary(profile))
    return 0


if __name__ == "__main__":
    sys.exit(main())
