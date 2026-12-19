#!/usr/bin/env python3
"""Pin llamacpp backend versions in backend_versions.json to verified releases.

Reads the target release tags and the comma-separated list of backends whose
release assets were verified complete from environment variables, and updates
only those backends' pins. Shared by the Windows build, Linux build, and
create-pr jobs in validate_llamacpp.yml.

With --verify, checks every backend against its candidate release instead
(backend_pins.py) and writes which pins may move to $GITHUB_OUTPUT.
"""

import argparse
import json
import os
import re
from pathlib import Path

import backend_pins

RELEASE_RE = re.compile(r"^b[0-9]+$")
# Each candidate release, its env var, and the backends it can pin.
GROUPS = {
    "ggml": ("LLAMACPP_RELEASE", ("vulkan", "cpu", "metal")),
    "rocm": ("LLAMACPP_ROCM_RELEASE", ("rocm-nightly",)),
    "lemonade": ("LLAMACPP_LEMONADE_RELEASE", ("rocm-stable", "cuda")),
}


def parse_csv(value):
    return [item.strip() for item in (value or "").split(",") if item.strip()]


def require_release(name):
    release = os.environ[name].strip()
    if not RELEASE_RE.match(release):
        raise SystemExit(f"Invalid llama.cpp release tag in {name}: {release!r}")
    return release


def update(section, release, backends):
    if not backends:
        return []
    if not RELEASE_RE.match(release):
        raise SystemExit(f"Invalid llama.cpp release tag: {release}")
    changed = []
    for key in backends:
        if key not in section:
            raise SystemExit(f"Refusing to create missing llamacpp.{key}")
        if not isinstance(section[key], str):
            raise SystemExit(f"llamacpp.{key} must be a string")
        old = section[key]
        section[key] = release
        changed.append((key, old, release))
    return changed


def verify(data):
    checker = backend_pins.Checker(data)
    outputs = {}
    for group, (release_env, backends) in GROUPS.items():
        release = require_release(release_env)
        eligible = []
        for backend in backends:
            result = checker.check("llamacpp", backend, release)
            result.print()
            key = backend.replace("-", "_")
            outputs[f"{key}_available"] = "true" if result.ok else "false"
            outputs[f"{key}_missing_count"] = str(len(result.problems))
            if result.ok:
                eligible.append(backend)
        outputs[f"{group}_update_backends"] = ",".join(eligible)
        print(
            f"Eligible {group} backend updates to {release}: {','.join(eligible) or 'none'}"
        )
    outputs["ggml_missing_count"] = str(
        sum(int(outputs[f"{backend}_missing_count"]) for backend in GROUPS["ggml"][1])
    )

    github_output = os.environ.get("GITHUB_OUTPUT")
    if github_output:
        with open(github_output, "a", encoding="utf-8") as out:
            for key, value in outputs.items():
                out.write(f"{key}={value}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--verify",
        action="store_true",
        help="Check the candidate releases instead of updating backend_versions.json",
    )
    args = parser.parse_args()

    path = Path("src/cpp/resources/backend_versions.json")
    data = json.loads(path.read_text(encoding="utf-8"))
    section = data.get("llamacpp")
    if not isinstance(section, dict):
        raise SystemExit("backend_versions.json is missing a llamacpp object")

    if args.verify:
        try:
            verify(data)
        except backend_pins.PinCheckError as error:
            raise SystemExit(backend_pins.annotate("error", str(error)))
        return

    changes = []
    for group, (release_env, _) in GROUPS.items():
        changes += update(
            section,
            os.environ[release_env],
            parse_csv(os.environ.get(f"LLAMACPP_{group.upper()}_UPDATE_BACKENDS", "")),
        )

    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")

    print("Updated llamacpp backend versions:")
    if changes:
        for key, old, new in changes:
            print(f"  llamacpp.{key}: {old} -> {new}")
    else:
        print("  none")


if __name__ == "__main__":
    main()
