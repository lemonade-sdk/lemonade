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
import json
import re
import sys
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import locked_profile
from locked_profile import (
    ProfileError,
    check_common,
    check_sha256sums,
    normalize,
    require_versions,
    summary,
    unconditional_requirements,
    verify_download,
    wheel_metadata,
)

TARGETS = {"gfx1151"}
BUILT_HERE = {"sglang", "sglang-kernel", "amd-aiter", "rocm", "lemonade-sglang-rocm"}
LINUX_X86_64_RE = re.compile(r"(linux|manylinux[0-9_]*)_x86_64")
PLUGIN = "lemonade-sglang-rocm"
RESOURCE = Path(__file__).resolve().parent.parent / (
    "src/cpp/resources/sglang_rocm_profiles.json"
)


def wheel_info(path):
    """Metadata, member names and SGLang kernels of a wheel, after a CRC check."""
    with zipfile.ZipFile(path) as wheel:
        headers, members = wheel_metadata(wheel, path.name)
        common_ops = [
            wheel.read(m)
            for m in members
            if m.startswith("sgl_kernel/common_ops") and m.endswith(".so")
        ]
    return headers, members, common_ops


def check_profile(profile, local):
    """The rules Lemonade's parser applies (sglang_profile.cpp parse_profile).

    test/cpp/fixtures/sglang_profiles.json holds the cases both must judge alike.
    """
    versions = ("sglang", "sglang-kernel")
    packages = check_common(
        profile, local, TARGETS, ("sglang_source",), (*versions, "hip")
    )
    expect = profile["expect"]
    if not isinstance(expect.get("cxx11_abi"), bool) or expect.get("aiter") is not True:
        raise ProfileError("profile: expect.cxx11_abi must be a bool, aiter true")
    require_versions(packages, expect, versions)
    if "amd-aiter" not in packages and "aiter" not in packages:
        raise ProfileError("profile: no aiter wheel; SGLang imports aiter on ROCm")
    if PLUGIN not in packages:
        raise ProfileError(
            f"profile: no {PLUGIN} wheel; Lemonade refuses a profile without it"
        )
    return packages


def check_dist(dist):
    """Verify a wheel directory and return its profile and a summary."""
    sums = check_sha256sums(dist, ("manifest.json", "lemonade-profile.json"))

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


def pin(profile, write_resource, resource_path=RESOURCE, fetch=verify_download):
    locked_profile.pin(profile, check_profile, resource_path, write_resource, fetch)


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
