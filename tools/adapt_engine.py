#!/usr/bin/env python3
"""Run the supported engine adapter checkout with this tree's conformance tool."""

import argparse
import os
from pathlib import Path
import subprocess
import sys

REPO = Path(__file__).resolve().parents[1]
ADAPTER_REVISION = "c6a682b4e223f9fd2df0c1e1eae3a8bd69e3c177"


def argument(args, flag, default=None):
    for index, value in enumerate(args):
        if value == flag:
            if index + 1 == len(args) or args[index + 1].startswith("--"):
                raise SystemExit(f"{flag} needs a value")
            return args[index + 1]
        if value.startswith(flag + "="):
            return value.split("=", 1)[1]
    return default


def main(argv):
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--adapters", type=Path)
    settings, rest = parser.parse_known_args(argv)
    adapters = settings.adapters or Path(
        os.environ.get(
            "LEMONADE_ENGINE_ADAPTERS", REPO.parent / "lemonade-engine-adapters"
        )
    )
    if not (adapters / ".git").exists():
        raise SystemExit(
            f"Provide the engine adapter checkout at {ADAPTER_REVISION} via --adapters"
        )
    git = ["git", "-C", str(adapters)]
    revision = subprocess.check_output(git + ["rev-parse", "HEAD"], text=True).strip()
    changed = subprocess.check_output(
        git + ["status", "--porcelain", "--", "tools"],
        text=True,
    )
    if revision != ADAPTER_REVISION or changed:
        raise SystemExit(f"Use the clean engine adapter tools from {ADAPTER_REVISION}")
    program = adapters / "tools" / "adapt_engine.py"
    defaults = {
        "--lemond": REPO / "build" / "lemond",
        "--lemonade": REPO / "build" / "lemonade",
        "--conformance": REPO / "tools" / "backend_conformance.py",
    }
    for flag, path in defaults.items():
        if argument(rest, flag) is None and path.is_file():
            rest.extend((flag, str(path)))
    env = os.environ.copy()
    binary = argument(rest, "--lemond")
    if binary:
        env["LEMONADE_CONFORMANCE_ADAPTER_LEMOND"] = str(Path(binary).resolve())
    if "--allow-gpu" not in rest:
        env["LEMONADE_CONFORMANCE_CPU_ONLY"] = "1"
    return subprocess.call([sys.executable, str(program), *rest], env=env)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
