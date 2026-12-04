"""Select a writable, persistent HF cache before starting lemond on Devlab."""

import os
from pathlib import Path
import sys
import tempfile


def existing_ancestor(path):
    while not path.exists():
        path = path.parent
    return path


def mount_root(path):
    """Find the root of the cache filesystem, not the runner's root disk."""
    path = existing_ancestor(path)
    device = path.stat().st_dev
    while path != path.parent and path.parent.stat().st_dev == device:
        path = path.parent
    return path


def prepare(home, hub, forbidden):
    for path in (home, hub):
        if any(path.is_relative_to(root) for root in forbidden):
            raise ValueError(f"Cache path {path} is inside a job-local directory")
        if "\n" in str(path) or "\r" in str(path):
            raise ValueError("Invalid newline in cache path")
    hub.mkdir(parents=True, exist_ok=True)
    home.mkdir(parents=True, exist_ok=True)
    # Test actual creation of a repository directory and a file as the same
    # user that starts lemond. Read/execute access alone is not enough.
    with tempfile.TemporaryDirectory(prefix=".lemonade-ci-probe-", dir=hub) as probe:
        (Path(probe) / "write").write_bytes(b"ok")
    return home, hub


def select_cache(env):
    raw_home = env.get("HF_HOME")
    raw_hub = env.get("HF_HUB_CACHE") or (
        str(Path(raw_home) / "hub") if raw_home else ""
    )
    if not raw_hub or not Path(raw_hub).is_absolute():
        raise ValueError(
            "Devlab must provide an absolute HF_HOME or HF_HUB_CACHE "
            "on persistent scratch storage"
        )
    hub = Path(raw_hub).resolve()
    home = Path(raw_home).resolve() if raw_home else hub.parent
    forbidden = [
        Path(env[key]).resolve()
        for key in ("GITHUB_WORKSPACE", "RUNNER_TEMP")
        if env.get(key)
    ]
    # Never use the checkout, a runner temp directory, or a cache nested in one
    # of them. A checkout clean or ephemeral runner teardown would lose models.
    if any(path.is_relative_to(root) for path in (home, hub) for root in forbidden):
        raise ValueError(
            "Devlab HF cache must be outside GITHUB_WORKSPACE and RUNNER_TEMP"
        )
    try:
        return prepare(home, hub, forbidden)
    except OSError as exc:
        print(f"Runner HF cache {hub} is not writable: {exc}", file=sys.stderr)

    # Some Devlab images expose a preseeded but read-only HF cache. Do not chmod,
    # chown, purge, or copy that shared cache. Use a fixed alternative on the same
    # persistent filesystem, never a per-job cache or a cache on the OS disk.
    # Prefer a sibling of the configured hub's parent, then its parent itself.
    root = mount_root(hub)
    device = root.stat().st_dev
    parents = [hub.parent.parent, hub.parent]
    if root != Path("/"):
        parents.append(root)
    candidates = []
    for parent in dict.fromkeys(parents):
        if parent == Path("/"):
            continue
        candidate = parent / "lemonade-ci-hf"
        try:
            candidate = candidate.resolve()
            candidate_hub = (candidate / "hub").resolve()
            if candidate == hub or candidate.is_relative_to(hub):
                continue
            if candidate_hub == hub or candidate_hub.is_relative_to(hub):
                continue
            if not candidate_hub.is_relative_to(candidate):
                continue
            if existing_ancestor(candidate_hub).stat().st_dev == device:
                candidates.append((candidate, candidate_hub))
        except OSError as exc:
            print(f"Cannot inspect cache candidate {candidate}: {exc}", file=sys.stderr)

    # Prefer an already-created fallback to a new one. Do not silently switch
    # to an empty cache if a previous fallback has lost its permissions.
    existing = [pair for pair in candidates if pair[1].is_dir()]
    for candidate, candidate_hub in existing or candidates:
        try:
            return prepare(candidate, candidate_hub, forbidden)
        except (OSError, ValueError) as exc:
            print(
                f"Persistent cache candidate {candidate} is unusable: {exc}",
                file=sys.stderr,
            )
    raise RuntimeError(
        f"No writable persistent HF cache on {root}. Provision the runner's "
        f"HF_HOME/HF_HUB_CACHE for UID {os.getuid()} (current hub: {hub}) "
        "before scheduling container tests. Refusing a temporary cache."
    )


def main():
    try:
        home, hub = select_cache(os.environ)
        # HF_HUB_CACHE takes precedence over HF_HOME in lemond and huggingface_hub.
        # Export both for the install action (which starts lemond) and the suites.
        with open(os.environ["GITHUB_ENV"], "a", encoding="utf-8") as env_file:
            env_file.write(f"HF_HOME={home}\nHF_HUB_CACHE={hub}\n")
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"::error title=Devlab HF cache unavailable::{exc}", file=sys.stderr)
        return 1
    print(f"Using persistent HF model cache: {hub}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
