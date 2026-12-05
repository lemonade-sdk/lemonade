"""Select a writable, persistent HF cache before starting lemond on Devlab."""

import argparse
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
FALLBACK_NAME = "lemonade-ci-hf"
SELECTED_MARKER = ".lemonade-devlab-cache"
MANIFEST = ".download_manifest.json"


def required_repositories(wrapped_server, backend):
    # Use the same model selection as server_llm.py, including its helper models.
    test_path = str(ROOT / "test")
    if test_path not in sys.path:
        sys.path.insert(0, test_path)
    from utils.llm_test_models import required_llm_models

    catalog_path = ROOT / "src/cpp/resources/server_models.json"
    catalog = json.loads(catalog_path.read_text(encoding="utf-8"))
    repositories = set()
    for name in required_llm_models(wrapped_server, backend):
        model = catalog[name]
        checkpoints = model.get("checkpoints", model.get("checkpoint"))
        if isinstance(checkpoints, str):
            checkpoints = {"main": checkpoints}
        if not isinstance(checkpoints, dict) or not checkpoints:
            raise ValueError(f"No checkpoints for CI test model {name}")
        for checkpoint in checkpoints.values():
            repo = checkpoint.split(":", 1)[0]
            parts = repo.split("/")
            if len(parts) != 2 or any(
                not part or part in (".", "..") or "\\" in part for part in parts
            ):
                raise ValueError(f"Unsupported CI checkpoint repository: {repo}")
            repositories.add("models--" + repo.replace("/", "--"))
    return sorted(repositories)


def existing_ancestor(path):
    while not path.exists():
        path = path.parent
    return path


def mount_root(path):
    path = existing_ancestor(path)
    device = path.stat().st_dev
    while path != path.parent and path.parent.stat().st_dev == device:
        path = path.parent
    return path


def validate_path(path, forbidden):
    if any(path.is_relative_to(root) for root in forbidden):
        raise ValueError(f"Cache path {path} is inside a job-local directory")
    if "\n" in str(path) or "\r" in str(path):
        raise ValueError("Invalid newline in cache path")


def configured_cache(env, forbidden):
    raw_home = env.get("HF_HOME")
    raw_hub = env.get("HF_HUB_CACHE")
    if not raw_home and not raw_hub:
        workspace = env.get("GITHUB_WORKSPACE")
        if not workspace or not Path(workspace).is_absolute():
            raise ValueError("Devlab requires an absolute persistent HF cache path")
        scratch = mount_root(Path(workspace).resolve())
        if scratch in (Path("/"), Path("/tmp"), Path("/var/tmp"), Path("/dev/shm")):
            raise ValueError(
                "No separate scratch mount found; configure persistent HF_HOME or "
                "HF_HUB_CACHE on the Devlab runner"
            )
        validate_path(scratch, forbidden)
        raw_home = str(scratch / "cache" / "hf")
    for raw in (raw_home, raw_hub):
        if raw and not Path(raw).is_absolute():
            raise ValueError("Devlab HF cache paths must be absolute")
    hub = Path(raw_hub or str(Path(raw_home) / "hub")).resolve()
    home = Path(raw_home).resolve() if raw_home else hub.parent
    for path in (home, hub):
        validate_path(path, forbidden)
    return home, hub


def probe_directory(path):
    with tempfile.TemporaryDirectory(prefix=".lemonade-ci-probe-", dir=path) as probe:
        (Path(probe) / "write").write_bytes(b"ok")


def walk_error(exc):
    raise exc


def repository_directories(repo):
    """Never traverse directory links into another cache or an unrelated tree."""
    if repo.is_symlink() or not repo.is_dir():
        raise OSError(f"Not a regular cache repository directory: {repo}")
    for directory, dirs, files in os.walk(repo, onerror=walk_error):
        directory = Path(directory)
        dirs[:] = [
            name
            for name in dirs
            if not name.startswith((".lemonade-ci-seed-", ".lemonade-ci-probe-"))
        ]
        for name in dirs:
            if (directory / name).is_symlink():
                raise OSError(
                    f"Directory symlink in cache repository: {directory / name}"
                )
        yield directory, files


def prepare(home, hub, forbidden, repositories):
    for path in (home, hub):
        validate_path(path, forbidden)
    hub.mkdir(parents=True, exist_ok=True)
    home.mkdir(parents=True, exist_ok=True)
    probe_directory(hub)
    for name in repositories:
        repo = hub / name
        if not os.path.lexists(repo):
            continue
        for directory, files in repository_directories(repo):
            probe_directory(directory)
            for filename in files:
                path = directory / filename
                if path.is_symlink() and not path.resolve().is_relative_to(repo):
                    raise OSError(f"Cache link escapes its repository: {path}")
                if path.exists() and not os.access(path, os.R_OK):
                    raise PermissionError(f"Cache file is not readable: {path}")
                # Completed weights may be read-only; partial files and refs
                # are mutable, as is the download manifest.
                mutable = (
                    filename.endswith(".partial")
                    or filename == MANIFEST
                    or directory.is_relative_to(repo / "refs")
                )
                if mutable and (path.is_symlink() or not os.access(path, os.W_OK)):
                    raise PermissionError(f"Cache metadata is not writable: {path}")
    return home, hub


def copy_missing_file(source, destination, source_repo, target_repo):
    if os.path.lexists(destination):
        return
    if source.is_symlink():
        resolved = source.resolve()
        if not resolved.is_relative_to(source_repo):
            raise OSError(f"Cache link escapes its repository: {source}")
        target = target_repo / resolved.relative_to(source_repo)
        try:
            destination.symlink_to(os.path.relpath(target, destination.parent))
        except FileExistsError:
            pass
        return
    if not source.is_file():
        raise OSError(f"Unsupported cache entry: {source}")
    # Publish only a completed local copy, never a partially copied weight file.
    # Reflink where available; do not hard-link the shared source's mutable data.
    with tempfile.TemporaryDirectory(
        prefix=".lemonade-ci-seed-", dir=destination.parent
    ) as stage:
        temporary = Path(stage) / "file"
        before = source.stat()
        subprocess.run(
            ["cp", "--reflink=auto", "--", str(source), str(temporary)], check=True
        )
        after = source.stat()
        if (before.st_size, before.st_mtime_ns, before.st_ino) != (
            after.st_size,
            after.st_mtime_ns,
            after.st_ino,
        ) or temporary.stat().st_size != before.st_size:
            raise OSError(f"Cache source changed during local copy: {source}")
        temporary.chmod((stat.S_IMODE(before.st_mode) & 0o777) | 0o600)
        try:
            os.link(temporary, destination)
        except FileExistsError:
            pass


def seed_repository(source_repo, target_repo):
    """Reuse local data without replacing any existing destination files."""
    source_repo = source_repo.resolve(strict=True)
    target_repo.mkdir(parents=True, exist_ok=True)
    if target_repo.is_symlink():
        raise OSError(f"Refusing to seed a symlinked repository: {target_repo}")
    main_ref = source_repo / "refs" / "main"
    # Copy the referenced files before making a revision visible as downloaded.
    # Old manifests contain absolute paths; the next pull creates its own.
    for directory, files in repository_directories(source_repo):
        target_dir = target_repo / directory.relative_to(source_repo)
        if target_dir.is_symlink():
            raise OSError(f"Refusing to seed a symlinked directory: {target_dir}")
        target_dir.mkdir(parents=True, exist_ok=True)
        for name in files:
            source = directory / name
            destination = target_dir / name
            if source == main_ref or name == MANIFEST:
                continue
            if name.endswith(".partial"):
                if os.path.lexists(target_dir / name.removesuffix(".partial")):
                    continue
            elif os.path.lexists(source.with_name(name + ".partial")):
                continue
            copy_missing_file(source, destination, source_repo, target_repo)
    target_ref = target_repo / "refs" / "main"
    if main_ref.is_file() and not os.path.lexists(target_ref):
        revision = main_ref.read_text(encoding="utf-8").strip()
        if (
            revision
            and revision not in (".", "..")
            and "/" not in revision
            and "\\" not in revision
        ):
            snapshot = source_repo / "snapshots" / revision
            if snapshot.is_dir() and not (snapshot / MANIFEST).exists():
                copy_missing_file(main_ref, target_ref, source_repo, target_repo)


def seed_cache(sources, hub, repositories):
    for source in sources:
        if source == hub:
            continue
        for name in repositories:
            source_repo = source / name
            if not os.path.lexists(source_repo):
                continue
            if source_repo.is_symlink() or not source_repo.is_dir():
                raise OSError(f"Invalid local seed repository: {source_repo}")
            seed_repository(source_repo, hub / name)


def fallback_candidates(home, hub, root, forbidden):
    if root == Path("/"):
        return []
    device = root.stat().st_dev
    paths = [hub.parent.parent / FALLBACK_NAME, hub.parent / FALLBACK_NAME]
    if home / "hub" != hub:
        paths.insert(0, home)
    paths.append(root / FALLBACK_NAME)
    candidates = []
    for path in paths:
        try:
            candidate = path.resolve()
            candidate_hub = (candidate / "hub").resolve()
            if candidate == hub or candidate.is_relative_to(hub):
                continue
            if candidate_hub == hub or candidate_hub.is_relative_to(hub):
                continue
            if (
                not candidate_hub.is_relative_to(candidate)
                or candidate_hub == candidate
            ):
                continue
            if not candidate.is_relative_to(root) or candidate == root:
                continue
            validate_path(candidate, forbidden)
            validate_path(candidate_hub, forbidden)
            if existing_ancestor(candidate_hub).stat().st_dev != device:
                continue
            pair = (candidate, candidate_hub)
            if pair not in candidates:
                candidates.append(pair)
        except (OSError, ValueError) as exc:
            print(f"Cannot inspect cache candidate {path}: {exc}", file=sys.stderr)
    return candidates


def select_cache(env, repositories=()):
    forbidden = [
        Path(env[key]).resolve()
        for key in ("GITHUB_WORKSPACE", "RUNNER_TEMP")
        if env.get(key)
    ]
    home, hub = configured_cache(env, forbidden)
    root = mount_root(hub)
    candidates = fallback_candidates(home, hub, root, forbidden)
    existing = [pair for pair in candidates if pair[1].is_dir()]
    # A previously selected fallback must remain usable across runner restarts,
    # even if the original cache later becomes writable again.
    warmed = [
        pair
        for pair in existing
        if (pair[0] / SELECTED_MARKER).is_file()
        or any((pair[1] / name).is_dir() for name in repositories)
    ]
    if not warmed:
        try:
            return prepare(home, hub, forbidden, repositories)
        except OSError as exc:
            print(f"Runner HF cache {hub} is unusable: {exc}", file=sys.stderr)
    ordered = list(dict.fromkeys(warmed + existing + candidates))
    for candidate, candidate_hub in ordered:
        try:
            prepare(candidate, candidate_hub, forbidden, repositories)
            probe_directory(candidate)
        except (OSError, ValueError) as exc:
            print(
                f"Persistent cache candidate {candidate} is unusable: {exc}",
                file=sys.stderr,
            )
            continue
        # Once a writable location is chosen, a failed local seed must fail the
        # job, not silently select an empty cache and download the same weights.
        seed_cache([hub] + [pair[1] for pair in existing], candidate_hub, repositories)
        prepare(candidate, candidate_hub, forbidden, repositories)
        marker = candidate / SELECTED_MARKER
        if marker.is_symlink():
            raise OSError(f"Refusing a symlinked cache marker: {marker}")
        if not marker.is_file():
            marker.touch(exist_ok=False)
        return candidate, candidate_hub
    raise RuntimeError(
        f"No writable persistent HF cache on {root}. Provision the runner's "
        f"HF_HOME/HF_HUB_CACHE for UID {os.getuid()} (current hub: {hub}) "
        "before scheduling container tests. Refusing a temporary cache."
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wrapped-server", required=True)
    parser.add_argument("--backend", required=True)
    args = parser.parse_args()
    try:
        repositories = required_repositories(args.wrapped_server, args.backend)
        home, hub = select_cache(os.environ, repositories)
        with open(os.environ["GITHUB_ENV"], "a", encoding="utf-8") as env_file:
            env_file.write(f"HF_HOME={home}\nHF_HUB_CACHE={hub}\n")
    except (
        OSError,
        ValueError,
        RuntimeError,
        KeyError,
        subprocess.CalledProcessError,
    ) as exc:
        print(f"::error title=Devlab HF cache unavailable::{exc}", file=sys.stderr)
        return 1
    print(f"Using persistent HF model cache: {hub}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
