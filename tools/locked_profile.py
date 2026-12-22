"""What the tools for locked profiles of Python backends share.

A profile pins every wheel of one environment by URL, SHA-256 and size;
Lemonade installs it with uv and resolves nothing on the user's machine.
"""

import hashlib
import json
import re
import urllib.request
import zipfile
from urllib.parse import unquote, urlparse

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


def check_sha256sums(dist, required):
    """Verify the files SHA256SUMS lists and return their digests."""
    sums = read_sha256sums(dist / "SHA256SUMS")
    for name, digest in sums.items():
        if sha256_of(dist / name) != digest:
            raise ProfileError(f"{name}: SHA-256 does not match SHA256SUMS")
    for name in required:
        if name not in sums:
            raise ProfileError(f"SHA256SUMS does not cover {name}")
    unlisted = {p.name for p in dist.glob("*.whl")} - set(sums)
    if unlisted:
        raise ProfileError(f"wheels missing from SHA256SUMS: {sorted(unlisted)}")
    return sums


def wheel_metadata(wheel, filename):
    """Metadata headers and member names of an open wheel, after a CRC check."""
    if wheel.testzip() is not None:
        raise ProfileError(f"{filename}: corrupted archive member")
    members = wheel.namelist()
    dist_info = {m.split("/", 1)[0] for m in members if ".dist-info/" in m}
    if len(dist_info) != 1:
        raise ProfileError(f"{filename}: expected one .dist-info directory")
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
    return headers, members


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


def check_common(profile, local, targets, strings=(), expected=()):
    """The rules Lemonade applies to every profile (parse_locked_profile).

    `strings` and `expected` name further strings the profile and its 'expect'
    object need. Returns the packages by normalized name.
    """
    if not isinstance(profile, dict):
        raise ProfileError("profile: expected a JSON object")
    if type(profile.get("schema_version")) is not int or profile["schema_version"] != 1:
        raise ProfileError("profile: schema_version must be 1")
    for key in ("id", "target", "python", *strings):
        if not isinstance(profile.get(key), str) or not profile[key]:
            raise ProfileError(f"profile: needs a non-empty string '{key}'")
    if "min_glibc" in profile and not (
        isinstance(profile["min_glibc"], str)
        and GLIBC_RE.fullmatch(profile["min_glibc"])
    ):
        raise ProfileError("profile: min_glibc must be a version such as 2.39")
    if profile["target"] not in targets:
        raise ProfileError(f"profile: target {profile['target']} is not supported")
    if not PYTHON_RE.fullmatch(profile["python"]):
        raise ProfileError("profile: python must be an exact CPython version")
    expect = profile.get("expect")
    if not isinstance(expect, dict):
        raise ProfileError("profile: missing 'expect' object")
    for key in ("torch", *expected):
        if not isinstance(expect.get(key), str) or not expect[key]:
            raise ProfileError(f"profile: expect needs '{key}'")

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
    require_versions(packages, expect, ("torch",))
    return packages


def require_versions(packages, expect, names):
    for name in names:
        if packages.get(name, {}).get("version") != expect[name]:
            raise ProfileError(f"profile: {name} does not match expect.{name}")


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


def pin(profile, check, resource_path, write_resource, fetch=verify_download):
    """Verify a published profile, which `check` judges, by downloading its wheels."""
    check_wheel_names(check(profile, local=False))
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
