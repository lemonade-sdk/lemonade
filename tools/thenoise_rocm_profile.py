#!/usr/bin/env python3
"""Build and verify locked thenoise:rocm environments for Lemonade.

A profile pins every wheel of one TheNoise environment by URL, SHA-256 and
size. Lemonade installs it with uv and resolves nothing on the user's machine.

  build       Build a wheel directory from a TheNoise checkout: its wheel, the
              wheels nobody publishes (see below) and lemonade-profile.json,
              which takes everything else from the package indexes. The Torch,
              ROCm and comfy-kitchen versions are those of the checkout's
              build-scripts/build_portable.sh. Needs git, gcc and readelf.

  check DIR   Verify such a directory before Lemonade installs it from there.

  pin FILE    Verify a published profile by downloading every wheel and
              checking its SHA-256 and size. With --write-resource, store it
              as the built-in profile for its GPU family.

Wheels built here besides thenoise:

  rocm                 AMD publishes this package, which Torch requires, only
                       as source.
  lemonade-triton-hip  Triton compiles its HIP glue on first use, for which the
                       user's machine would need a C compiler and C headers.
"""

import argparse
import base64
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import tomllib
import urllib.request
import zipfile
from pathlib import Path
from urllib.parse import unquote, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))

import locked_profile
from locked_profile import (
    ProfileError,
    check_common,
    check_sha256sums,
    normalize,
    require_versions,
    sha256_of,
    summary,
    unconditional_requirements,
    verify_download,
    wheel_metadata,
)

TARGETS = {"gfx103X", "gfx110X", "gfx1150", "gfx1151", "gfx1152", "gfx120X"}
GLUE = "lemonade-triton-hip"
BUILT_HERE = {"thenoise", "rocm", GLUE}
EXPECTED = ("thenoise", "torchvision", "comfy-kitchen", "triton")
PROFILE_FILE = "lemonade-profile.json"
# rocm_launcher_env() in thenoise_bundle.h, which Lemonade sets for every ROCm build.
LAUNCHER_ENV = {
    "TORCH_ROCM_AOTRITON_ENABLE_EXPERIMENTAL": "1",
    "MIOPEN_FIND_MODE": "FAST",
    "TRITON_DEFAULT_FP_FUSION": "1",
}
RESOURCES = Path(__file__).resolve().parent.parent / "src/cpp/resources"
RESOURCE = RESOURCES / "thenoise_rocm_profiles.json"

GLUE_MODULE = '''\
"""Triton's HIP glue, prebuilt so that using Triton needs no C compiler.

Selected with TRITON_CACHE_MANAGER=lemonade_triton_hip:CacheManager.
"""

import os
import sysconfig

from triton.runtime.cache import FileCacheManager

GLUE = "hip_utils" + sysconfig.get_config_var("EXT_SUFFIX")


class CacheManager(FileCacheManager):
    def get_file(self, filename):
        if filename == GLUE:
            return os.path.join(os.path.dirname(__file__), GLUE)
        return super().get_file(filename)
'''


def check_profile(profile, local):
    """The rules Lemonade's parser applies (thenoise_env.cpp parse_profile).

    test/cpp/fixtures/thenoise_profiles.json holds the cases both must judge alike.
    """
    packages = check_common(profile, local, TARGETS, expected=EXPECTED)
    expect = profile["expect"]
    require_versions(packages, expect, EXPECTED)
    if packages.get(GLUE, {}).get("version") != expect["triton"]:
        raise ProfileError(f"profile: needs {GLUE} {expect['triton']}")
    if "+rocm" not in expect["comfy-kitchen"]:
        raise ProfileError("profile: comfy-kitchen must be the ROCm build")
    return packages


def check_dist(dist):
    """Verify a wheel directory and return its profile."""
    check_sha256sums(dist, (PROFILE_FILE,))
    profile = json.loads((dist / PROFILE_FILE).read_text())
    packages = check_profile(profile, local=True)
    local = {n: e for n, e in packages.items() if "/" not in e["url"]}
    if set(local) != BUILT_HERE:
        raise ProfileError(f"profile: local wheels {sorted(local)}")
    unpinned = {p.name for p in dist.glob("*.whl")} - {e["url"] for e in local.values()}
    if unpinned:
        raise ProfileError(f"{PROFILE_FILE} does not pin {sorted(unpinned)}")
    for name, entry in local.items():
        path = dist / entry["url"]
        with zipfile.ZipFile(path) as wheel:
            headers, members = wheel_metadata(wheel, path.name)
        if (normalize(headers["Name"]), headers["Version"]) != (name, entry["version"]):
            raise ProfileError(f"{path.name}: not {name} {entry['version']}")
        if (sha256_of(path), path.stat().st_size) != (entry["sha256"], entry["size"]):
            raise ProfileError(f"{path.name}: hash or size differs from the profile")
        absent = unconditional_requirements(headers["Requires-Dist"]) - set(packages)
        if absent:
            raise ProfileError(f"{name} requires {sorted(absent)}, not in the profile")
        if name == GLUE and not any("/hip_utils." in m for m in members):
            raise ProfileError(f"{path.name}: no prebuilt hip_utils")
    return profile


def pin(profile, write_resource, resource_path=RESOURCE, fetch=verify_download):
    locked_profile.pin(profile, check_profile, resource_path, write_resource, fetch)


# ------------------------------------------------------------------------ build


def script_pins(source):
    """Defaults of build_portable.sh: `NAME="${NAME:-value}"` and gfxNNN_devices."""
    text = (source / "build-scripts/build_portable.sh").read_text()
    pins = dict(re.findall(r'^(\w+)="\$\{\w+:-([^}]*)\}"', text, re.M))
    pins.update(re.findall(r'^(gfx\d+_devices)="([^"$]*)"', text, re.M))
    missing = {"TORCH_VER", "TORCHVISION_VER", "TORCH_INDEX", "COMFY_WHEEL"} - set(pins)
    if missing:
        raise ProfileError(f"build_portable.sh does not set {sorted(missing)}")
    return pins


def check_launcher(source):
    """The environment must run TheNoise as its own launcher does."""
    text = (source / "build-scripts/thenoise-launcher").read_text()
    exported = dict(re.findall(r"^\s*export (\w+)(?:=(\S+))?", text, re.M))
    # Wheels find their libraries by RUNPATH, and the glue wheel needs no compiler.
    for name in ("LD_LIBRARY_PATH", "CC"):
        exported.pop(name, None)
    if exported != LAUNCHER_ENV:
        raise ProfileError(
            f"thenoise-launcher exports {exported}, Lemonade sets {LAUNCHER_ENV}: "
            "update rocm_launcher_env() in thenoise_bundle.h and LAUNCHER_ENV first"
        )


def device_extras(target, pins):
    if not target.endswith("X"):
        return f"device-{target}"
    devices = pins.get(f"{target[:-1]}_devices")
    if not devices:
        raise ProfileError(f"build_portable.sh lists no devices for {target}")
    return devices


def run(*command, **kwargs):
    print("+", *command, flush=True)
    return subprocess.run([str(c) for c in command], check=True, text=True, **kwargs)


def download(url, path):
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        partial = path.with_name(path.name + ".part")
        with urllib.request.urlopen(url) as response, partial.open("wb") as out:
            shutil.copyfileobj(response, out, 1 << 20)
        partial.rename(path)
    return path


class Uv:
    """The uv Lemonade installs with, so that both know the same CPython builds."""

    def __init__(self, work):
        pinned = json.loads((RESOURCES / "uv.json").read_text())["uv"]
        archive = download(pinned["url"], work / f"uv-{pinned['version']}.tar.gz")
        if sha256_of(archive) != pinned["sha256"]:
            raise ProfileError(f"{archive}: SHA-256 differs from uv.json")
        self.path = work / f"uv-{pinned['version']}"
        with tarfile.open(archive) as tar:
            member = next(m for m in tar if m.name.endswith("/uv"))
            self.path.write_bytes(tar.extractfile(member).read())
        self.path.chmod(0o755)
        self.env = {
            **os.environ,
            "UV_NO_CONFIG": "1",
            "UV_CACHE_DIR": str(work / "cache"),
            "UV_PYTHON_INSTALL_DIR": str(work / "python"),
            # All GPU families share one release, where a file name exists once, so
            # building a wheel again must give the same bytes (this is 1980-01-01).
            "SOURCE_DATE_EPOCH": "315532800",
        }

    def __call__(self, *args, **kwargs):
        return run(self.path, *args, env=self.env, **kwargs)

    def newest_python(self, minor):
        listed = self(
            *("python", "list", minor, "--only-downloads", "--output-format", "json"),
            stdout=subprocess.PIPE,
        )
        for build in json.loads(listed.stdout):
            if build["implementation"] == "cpython" and build["variant"] == "default":
                return build["version"]
        raise ProfileError(f"the pinned uv offers no CPython {minor}")


def shared_versions():
    """Versions sglang:rocm installs; equal wheels are stored once for both."""
    resource = json.loads((RESOURCES / "sglang_rocm_profiles.json").read_text())
    versions = {}
    for entry in resource["targets"].values():
        for package in (entry.get("profile") or {}).get("packages", []):
            if "+" not in package["version"]:
                versions[package["name"]] = package["version"]
    return versions


def resolve(uv, work, python, index, torch, others):
    """The locked packages for the `torch` and `others` requirements."""
    options = [
        *("--python-version", python, "--python-platform", "x86_64-manylinux_2_39"),
        *("--index", index, "--index-strategy", "unsafe-best-match"),
        *("--only-binary", ":all:", "--no-binary", "rocm", "--quiet"),
    ]

    def compile_lock(name, requirements, *extra):
        source, lock = work / f"{name}.in", work / f"{name}.txt"
        source.write_text("\n".join(requirements) + "\n")
        uv("pip", "compile", source, "-o", lock, *options, *extra)
        return lock

    # uv takes a pre-release only where a requirement names it. The ROCm packages
    # behind a Torch release candidate are pre-releases too, so name them all.
    (work / "rocm.txt").unlink(missing_ok=True)
    rocm = compile_lock("rocm", torch, "--prerelease", "allow", "--no-annotate")
    pinned = re.findall(
        r"^((?:rocm[\w-]*==\S+)|(?:[\w-]+==\S*rocm\S*))", rocm.read_text(), re.M
    )
    requirements = [*torch, *pinned, *others]
    # Versions already in the output file are kept where the requirements allow.
    (work / "lock.txt").write_text(
        "".join(f"{n}=={v}\n" for n, v in shared_versions().items())
    )
    lock = compile_lock("lock", requirements, "--no-annotate")
    pylock = work / "pylock.toml"
    pylock.unlink(missing_ok=True)
    uv(
        *("pip", "compile", work / "lock.in", "--constraint", lock),
        *("--format", "pylock.toml", "-o", pylock, *options),
    )
    return tomllib.loads(pylock.read_text())["packages"]


def file_name(url):
    return unquote(urlparse(url).path.rsplit("/", 1)[-1])


def published_wheel(package, work):
    """The profile entry of a package from an index, and its file if downloaded.

    AMD's index states neither hash nor size, and a plain linux tag no glibc
    version, so those wheels are downloaded.
    """
    wheels = package.get("wheels") or [package["archive"]]  # of a direct URL
    wheel = next((w for w in wheels if not w["url"].endswith("-any.whl")), wheels[0])
    name = file_name(wheel["url"])
    path = None
    if (
        "sha256" not in wheel["hashes"]
        or "size" not in wheel
        or name.endswith("-linux_x86_64.whl")
    ):
        path = download(wheel["url"], work / "wheels" / name)
    digest = sha256_of(path) if path else wheel["hashes"]["sha256"]
    if wheel["hashes"].get("sha256", digest) != digest:
        raise ProfileError(f"{path}: SHA-256 differs from the index")
    entry = {
        "name": normalize(package["name"]),
        "version": package["version"],
        "url": wheel["url"],
        "sha256": digest,
        "size": path.stat().st_size if path else wheel["size"],
    }
    return entry, path


def local_wheel(path):
    with zipfile.ZipFile(path) as wheel:
        headers, _ = wheel_metadata(wheel, path.name)
    return {
        "name": normalize(headers["Name"]),
        "version": headers["Version"],
        "url": path.name,
        "sha256": sha256_of(path),
        "size": path.stat().st_size,
    }


def version_key(version):
    return tuple(int(part) for part in version.split("."))


def needed_glibc(path):
    """The newest glibc symbol version the libraries and LLVM tools of a wheel need."""
    needed = {"2.17"}
    with zipfile.ZipFile(path) as wheel, tempfile.TemporaryDirectory() as temp:
        for info in wheel.infolist():
            base = info.filename.rsplit("/", 1)[-1]
            if ".so" not in base and "/llvm/bin/" not in info.filename:
                continue
            member = Path(temp) / "member"
            with wheel.open(info) as source, member.open("wb") as out:
                shutil.copyfileobj(source, out, 1 << 20)
            if member.open("rb").read(4) == b"\x7fELF":
                versions = subprocess.run(
                    ["readelf", "--version-info", "--wide", member],
                    check=True,
                    capture_output=True,
                    text=True,
                ).stdout
                needed.update(re.findall(r"Name: GLIBC_(\d+\.\d+)", versions))
    return max(needed, key=version_key)


def tagged_glibc(url):
    tags = re.findall(r"manylinux_(\d+)_(\d+)_x86_64", file_name(url))
    return min((".".join(t) for t in tags), key=version_key, default="2.17")


def write_wheel(directory, name, version, tag, members, metadata=()):
    dist = name.replace("-", "_")
    info = f"{dist}-{version}.dist-info"
    headers = ("Metadata-Version: 2.4", f"Name: {name}", f"Version: {version}")
    members = {
        **members,
        f"{info}/METADATA": "\n".join([*headers, *metadata, ""]).encode(),
        f"{info}/WHEEL": (
            "Wheel-Version: 1.0\nGenerator: thenoise_rocm_profile\n"
            f"Root-Is-Purelib: false\nTag: {tag}\n"
        ).encode(),
    }
    record = ""
    for member, data in members.items():
        digest = base64.urlsafe_b64encode(hashlib.sha256(data).digest())
        record += f"{member},sha256={digest.rstrip(b'=').decode()},{len(data)}\n"
    members[f"{info}/RECORD"] = f"{record}{info}/RECORD,,\n".encode()
    path = directory / f"{dist}-{version}-{tag}.whl"
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as wheel:
        for member, data in members.items():
            wheel.writestr(zipfile.ZipInfo(member), data, zipfile.ZIP_DEFLATED)
    return path


def build_glue(uv, python, triton, rocm_core, out):
    """Compile Triton's driver.c the way Triton would, against the SDK's HIP."""
    uv("python", "install", python, "--quiet")
    query = "import sysconfig as s; print(s.get_path('include'), s.get_config_var('EXT_SUFFIX'))"
    interpreter = uv(
        *("python", "find", "--managed-python", python), stdout=subprocess.PIPE
    ).stdout.strip()
    include, suffix = run(
        interpreter, "-I", "-c", query, stdout=subprocess.PIPE
    ).stdout.split()
    with zipfile.ZipFile(rocm_core) as wheel:
        found = re.findall(
            r"/(libamdhip64\.so\.\d+)$", "\n".join(wheel.namelist()), re.M
        )
    if not found:
        raise ProfileError(f"{rocm_core.name}: no libamdhip64")
    with tempfile.TemporaryDirectory() as temp, zipfile.ZipFile(triton) as wheel:
        headers, members = wheel_metadata(wheel, triton.name)
        amd = "triton/backends/amd/"
        for member in members:
            if member.startswith(amd + "include/"):
                wheel.extract(member, temp)
        source = wheel.read(amd + "driver.c").decode()
        placeholder = "/*py_libhip_search_path*/"
        if placeholder not in source:
            raise ProfileError(f"{triton.name}: driver.c has no {placeholder}")
        # Torch has loaded the library by then, so its bare name is enough.
        driver, glue = Path(temp) / "hip_utils.c", Path(temp) / f"hip_utils{suffix}"
        driver.write_text(source.replace(placeholder, found[0], 1))
        run(
            *(os.environ.get("CC", "gcc"), driver, "-O3", "-shared", "-fPIC"),
            *("-Wno-psabi", "-s", "-o", glue, f"-I{temp}/{amd}include", f"-I{include}"),
            # assert() embeds source paths, which differ on every build machine.
            *(f"-ffile-prefix-map={temp}=.", f"-ffile-prefix-map={include}=python"),
        )
        license_file = next((m for m in members if m.endswith("/LICENSE")), None)
        package = GLUE.replace("-", "_")
        contents = {
            f"{package}/__init__.py": GLUE_MODULE.encode(),
            f"{package}/{glue.name}": glue.read_bytes(),
        }
        if license_file:
            contents[f"{package}/LICENSE.triton"] = wheel.read(license_file)
    abi = "cp" + "".join(python.split(".")[:2])
    version = headers["Version"]
    return write_wheel(
        out,
        GLUE,
        version,
        f"{abi}-{abi}-linux_x86_64",
        contents,
        (
            "Summary: Triton's HIP glue, prebuilt for ROCm environments",
            "License-Expression: MIT",
            f"Requires-Dist: triton=={version}",
        ),
    )


def build_wheel(uv, source, python, out):
    """Build a wheel in a copy, so that no build files stay in `source`."""
    before = set(out.glob("*.whl"))
    with tempfile.TemporaryDirectory() as temp:
        copy = Path(temp) / "source"
        if source.is_dir():
            files = run(
                *("git", "-C", source, "ls-files", "-z"), stdout=subprocess.PIPE
            ).stdout
            for name in filter(None, files.split("\0")):
                if (source / name).is_file():
                    (copy / name).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(source / name, copy / name)
        else:
            copy = source
        uv(
            *("build", "--wheel", copy, "--python", python, "--out-dir", out),
            *("--no-create-gitignore", "--quiet"),
        )
    (built,) = set(out.glob("*.whl")) - before
    return built


def released_wheel(source, wheel, out):
    """Take the wheel TheNoise released instead of building one from the checkout."""
    project = tomllib.loads((source / "pyproject.toml").read_text())["project"]
    if wheel.name != f"thenoise-{project['version']}-py3-none-any.whl":
        raise ProfileError(f"{wheel.name}: the checkout is {project['version']}")
    return Path(shutil.copy2(wheel, out))


def write_dist(out, profile, base_url):
    def store(name, content):
        (out / name).write_text(json.dumps(content, indent=2) + "\n")

    store(PROFILE_FILE, profile)
    if base_url:
        published = json.loads(json.dumps(profile))
        for entry in published["packages"]:
            if "/" not in entry["url"]:
                entry["url"] = f"{base_url.rstrip('/')}/{entry['url']}"
        check_profile(published, local=False)
        store(f"lemonade-profile-{profile['target']}.json", published)
    files = sorted(p for p in out.iterdir() if p.name != "SHA256SUMS")
    (out / "SHA256SUMS").write_text(
        "".join(f"{sha256_of(p)}  {p.name}\n" for p in files)
    )


def build(source, target, out, work, base_url=None, wheel=None):
    if out.exists() and any(out.iterdir()):
        raise ProfileError(f"{out} is not empty")
    out.mkdir(parents=True, exist_ok=True)
    work.mkdir(parents=True, exist_ok=True)
    out, work, source = out.resolve(), work.resolve(), source.resolve()
    check_launcher(source)
    pins = script_pins(source)
    extras = device_extras(target, pins)
    uv = Uv(work)
    python = uv.newest_python(pins.get("PYVER", "3.14"))
    if wheel:
        built = [released_wheel(source, wheel, out)]
    else:
        built = [build_wheel(uv, source, python, out)]
    packages = resolve(
        *(uv, work, python, pins["TORCH_INDEX"]),
        [
            f"torch[{extras}]=={pins['TORCH_VER']}",
            f"torchvision[{extras}]=={pins['TORCHVISION_VER']}",
        ],
        [
            f"thenoise @ {built[0].as_uri()}",
            f"comfy-kitchen @ {pins['COMFY_WHEEL']}",
        ],
    )
    for package in packages:
        if package["name"] == "rocm":
            url = package["sdist"]["url"]
            sdist = download(url, work / "wheels" / file_name(url))
            built.append(build_wheel(uv, sdist, python, out))
    published = [p for p in packages if normalize(p["name"]) not in BUILT_HERE]
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        fetched = list(pool.map(lambda p: published_wheel(p, work), published))
        files = {entry["name"]: path for entry, path in fetched}
        built.append(
            build_glue(uv, python, files["triton"], files["rocm-sdk-core"], out)
        )
        untagged = [
            path
            for path in [*files.values(), *built]
            if path and path.name.endswith("-linux_x86_64.whl")
        ]
        floors = list(pool.map(needed_glibc, untagged))
    floors += [tagged_glibc(entry["url"]) for entry, _ in fetched]

    entries = [entry for entry, _ in fetched] + [local_wheel(path) for path in built]
    entries.sort(key=lambda entry: entry["name"])
    versions = {entry["name"]: entry["version"] for entry in entries}
    commit = run(
        *("git", "-C", source, "describe", "--always", "--dirty", "--abbrev=40"),
        *("--exclude", "*"),
        stdout=subprocess.PIPE,
    ).stdout.strip()
    profile = {
        "schema_version": 1,
        "id": f"thenoise-{versions['thenoise']}-{target}-{commit[:12]}",
        "target": target,
        "python": python,
        "min_glibc": max(floors, key=version_key),
        "thenoise_source": f"https://github.com/lemonade-sdk/thenoise/tree/{commit}",
        "hardware_tested": False,
        "expect": {name: versions[name] for name in ("torch", *EXPECTED)},
        "packages": entries,
    }
    write_dist(out, profile, base_url)
    return check_dist(out)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = parser.add_subparsers(dest="command", required=True)
    build_cmd = sub.add_parser("build", help="build a wheel directory")
    build_cmd.add_argument("--source", type=Path, required=True)
    build_cmd.add_argument("--target", choices=sorted(TARGETS), required=True)
    build_cmd.add_argument("--out", type=Path, required=True)
    build_cmd.add_argument(
        "--work",
        type=Path,
        help="uv, its cache and downloads, kept for the next build (default: OUT-work)",
    )
    build_cmd.add_argument(
        "--wheel",
        type=Path,
        help="the thenoise wheel released for this checkout (default: build one)",
    )
    build_cmd.add_argument(
        "--base-url",
        help="where the built wheels will be published; also writes the profile to pin",
    )
    check = sub.add_parser("check", help="verify a wheel directory")
    check.add_argument("dist", type=Path)
    pin_cmd = sub.add_parser("pin", help="verify a published profile by download")
    pin_cmd.add_argument("profile", type=Path)
    pin_cmd.add_argument("--write-resource", action="store_true")
    args = parser.parse_args(argv)
    try:
        if args.command == "build":
            work = args.work or args.out.with_name(args.out.name + "-work")
            profile = build(
                *(args.source, args.target, args.out, work, args.base_url, args.wheel)
            )
        elif args.command == "check":
            profile = check_dist(args.dist)
        else:
            profile = json.loads(args.profile.read_text())
            pin(profile, args.write_resource)
    except (
        ProfileError,
        OSError,
        KeyError,
        ValueError,
        subprocess.CalledProcessError,
        zipfile.BadZipFile,
    ) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    print(summary(profile))
    return 0


if __name__ == "__main__":
    sys.exit(main())
