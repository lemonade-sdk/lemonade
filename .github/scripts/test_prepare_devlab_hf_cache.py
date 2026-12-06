"""Regression tests for the cache setup used by the Devlab container matrix."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from prepare_devlab_hf_cache import required_repositories, select_cache


class PrepareDevlabHFCacheTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.scratch = self.root / "scratch"
        self.home = self.scratch / "cache" / "hf"
        self.hub = self.home / "hub"
        self.hub.mkdir(parents=True)
        mount = patch("prepare_devlab_hf_cache.mount_root", return_value=self.scratch)
        mount.start()
        self.addCleanup(mount.stop)
        self.env = {
            "HF_HOME": str(self.home),
            "GITHUB_WORKSPACE": str(self.scratch / "runner" / "workspace"),
            "RUNNER_TEMP": str(self.scratch / "runner" / "runner-temp"),
        }

    def readonly(self, path):
        if os.getuid() == 0:
            self.skipTest("permission tests must run as an unprivileged user")
        path.chmod(0o555)
        self.addCleanup(path.chmod, 0o755)

    def test_existing_cache_is_reused(self):
        model = self.hub / "models--example--model"
        model.mkdir()
        marker = model / "model.gguf"
        marker.write_bytes(b"existing weights")
        self.assertEqual(select_cache(self.env), (self.home, self.hub))
        self.assertEqual(select_cache(self.env), (self.home, self.hub))
        self.assertEqual(marker.read_bytes(), b"existing weights")
        self.assertEqual(list(self.hub.iterdir()), [model])

    def test_hub_override_takes_precedence(self):
        override = self.scratch / "custom-hub"
        self.env["HF_HUB_CACHE"] = str(override)
        self.assertEqual(select_cache(self.env), (self.home, override))
        self.assertTrue(override.is_dir())

    def test_readonly_hub_override_reuses_configured_home(self):
        home = self.scratch / "lemonade-ci-hf"
        hub = home / "hub"
        hub.mkdir(parents=True)
        model = hub / "model.gguf"
        model.write_bytes(b"cached weights")
        override = self.scratch / "preseeded"
        override.mkdir()
        self.readonly(override)
        self.env.update(HF_HOME=str(home), HF_HUB_CACHE=str(override))
        with patch("prepare_devlab_hf_cache.mount_root", return_value=self.scratch):
            self.assertEqual(select_cache(self.env), (home, hub))
            self.assertEqual(select_cache(self.env), (home, hub))
        self.assertEqual(model.read_bytes(), b"cached weights")
        self.assertFalse((self.root / "lemonade-ci-hf").exists())

    def test_hub_without_home(self):
        del self.env["HF_HOME"]
        self.env["HF_HUB_CACHE"] = str(self.hub)
        self.assertEqual(select_cache(self.env), (self.home, self.hub))

    def test_readonly_cache_uses_same_persistent_fallback(self):
        model = self.hub / "preseeded-model.gguf"
        model.write_bytes(b"shared seed")
        self.readonly(self.hub)
        fallback = self.home.parent / "lemonade-ci-hf"
        expected = (fallback, fallback / "hub")
        self.assertEqual(select_cache(self.env), expected)
        downloaded = expected[1] / "model.gguf"
        downloaded.write_bytes(b"downloaded once")
        self.assertEqual(select_cache(self.env), expected)
        self.assertEqual(downloaded.read_bytes(), b"downloaded once")
        self.assertEqual(model.read_bytes(), b"shared seed")
        self.assertEqual(self.hub.stat().st_mode & 0o777, 0o555)

    def test_existing_fallback_is_preferred_over_new_candidate(self):
        self.readonly(self.hub)
        fallback = self.home / "lemonade-ci-hf"
        (fallback / "hub").mkdir(parents=True)
        self.assertEqual(select_cache(self.env), (fallback, fallback / "hub"))
        self.assertFalse((self.home.parent / "lemonade-ci-hf").exists())

    def test_fallback_on_scratch_mount(self):
        self.readonly(self.hub)
        self.readonly(self.home)
        self.readonly(self.home.parent)
        fallback = self.scratch / "lemonade-ci-hf"
        with patch("prepare_devlab_hf_cache.mount_root", return_value=self.scratch):
            self.assertEqual(select_cache(self.env), (fallback, fallback / "hub"))

    def test_unwritable_cache_fails_instead_of_using_temp(self):
        self.readonly(self.hub)
        self.readonly(self.home)
        self.readonly(self.home.parent)
        self.readonly(self.scratch)
        with patch("prepare_devlab_hf_cache.mount_root", return_value=self.scratch):
            with self.assertRaisesRegex(
                RuntimeError, "No writable persistent HF cache"
            ):
                select_cache(self.env)
        self.assertFalse(Path(self.env["RUNNER_TEMP"]).exists())
        self.assertFalse(Path(self.env["GITHUB_WORKSPACE"]).exists())

    def test_unwritable_existing_fallback_migrates_cached_data(self):
        self.readonly(self.hub)
        old = self.home / "lemonade-ci-hf" / "hub"
        repo = old / "models--example--model"
        snapshot = repo / "snapshots" / "revision"
        snapshot.mkdir(parents=True)
        (repo / "refs").mkdir()
        (repo / "refs" / "main").write_text("revision")
        weights = snapshot / "weights.gguf"
        weights.write_bytes(b"GGUFprevious fallback")
        self.readonly(old)
        fallback = self.home.parent / "lemonade-ci-hf"
        self.assertEqual(
            select_cache(self.env, [repo.name]), (fallback, fallback / "hub")
        )
        copied = fallback / "hub" / repo.name / "snapshots/revision/weights.gguf"
        self.assertEqual(copied.read_bytes(), weights.read_bytes())
        self.assertEqual(
            select_cache(self.env, [repo.name]), (fallback, fallback / "hub")
        )

    def test_rejects_job_local_cache(self):
        for key in ("GITHUB_WORKSPACE", "RUNNER_TEMP"):
            with self.subTest(key=key):
                self.env["HF_HOME"] = str(Path(self.env[key]) / "hf")
                with self.assertRaisesRegex(ValueError, "job-local"):
                    select_cache(self.env)

    def test_missing_environment_uses_scratch_mount(self):
        del self.env["HF_HOME"]
        self.assertEqual(select_cache(self.env), (self.home, self.hub))

    def test_missing_environment_without_scratch_fails(self):
        del self.env["HF_HOME"]
        with patch("prepare_devlab_hf_cache.mount_root", return_value=Path("/")):
            with self.assertRaisesRegex(ValueError, "scratch mount"):
                select_cache(self.env)

    def test_relative_cache_paths_are_rejected(self):
        self.env["HF_HUB_CACHE"] = "relative/hub"
        with self.assertRaisesRegex(ValueError, "absolute"):
            select_cache(self.env)

    def model_repository(self, name="models--example--model"):
        repo = self.hub / name
        snapshot = repo / "snapshots" / "revision"
        snapshot.mkdir(parents=True)
        (repo / "refs").mkdir()
        (repo / "refs" / "main").write_text("revision", encoding="utf-8")
        (snapshot / "weights.gguf").write_bytes(b"GGUFcached")
        return repo, snapshot

    def test_unrelated_readonly_repository_does_not_switch_cache(self):
        unrelated, _ = self.model_repository("models--unrelated--model")
        self.readonly(unrelated)
        repo, _ = self.model_repository()
        self.assertEqual(select_cache(self.env, [repo.name]), (self.home, self.hub))
        self.assertFalse((self.home.parent / "lemonade-ci-hf").exists())

    def test_readonly_required_repository_seeds_only_required_data(self):
        repo, snapshot = self.model_repository()
        unrelated, _ = self.model_repository("models--unrelated--model")
        self.readonly(repo)
        fallback, hub = select_cache(self.env, [repo.name])
        copied = hub / repo.name / "snapshots" / "revision" / "weights.gguf"
        self.assertNotEqual(hub, self.hub)
        self.assertEqual(copied.read_bytes(), b"GGUFcached")
        self.assertEqual((hub / repo.name / "refs" / "main").read_text(), "revision")
        self.assertFalse((hub / unrelated.name).exists())
        self.assertNotEqual(
            copied.stat().st_ino, (snapshot / "weights.gguf").stat().st_ino
        )
        copied.write_bytes(b"changed local copy")
        self.assertEqual((snapshot / "weights.gguf").read_bytes(), b"GGUFcached")
        self.assertEqual(repo.stat().st_mode & 0o777, 0o555)
        self.assertEqual(select_cache(self.env, [repo.name]), (fallback, hub))
        self.assertEqual(copied.read_bytes(), b"changed local copy")

    def test_readonly_nested_snapshot_is_detected(self):
        repo, snapshot = self.model_repository()
        nested = snapshot / "tokenizer"
        nested.mkdir()
        (nested / "config.json").write_text("{}")
        self.readonly(nested)
        _, hub = select_cache(self.env, [repo.name])
        self.assertNotEqual(hub, self.hub)
        self.assertEqual(
            (hub / repo.name / "snapshots/revision/tokenizer/config.json").read_text(),
            "{}",
        )

    def test_readonly_metadata_is_detected_but_readonly_weights_are_valid(self):
        repo, snapshot = self.model_repository()
        weights = snapshot / "weights.gguf"
        self.readonly(weights)
        self.assertEqual(select_cache(self.env, [repo.name]), (self.home, self.hub))
        self.readonly(repo / "refs" / "main")
        _, hub = select_cache(self.env, [repo.name])
        self.assertNotEqual(hub, self.hub)
        self.assertTrue(os.access(hub / repo.name / "refs/main", os.W_OK))
        self.assertEqual(
            (hub / repo.name / "snapshots/revision/weights.gguf").read_bytes(),
            b"GGUFcached",
        )

    def test_warmed_fallback_survives_original_permission_repair(self):
        repo, _ = self.model_repository()
        self.readonly(self.hub)
        expected = select_cache(self.env, [repo.name])
        marker = expected[1] / repo.name / "snapshots/revision/weights.gguf"
        inode = marker.stat().st_ino
        self.hub.chmod(0o755)
        with patch("prepare_devlab_hf_cache.subprocess.run") as copy:
            self.assertEqual(select_cache(self.env, [repo.name]), expected)
            copy.assert_not_called()
        self.assertEqual(marker.stat().st_ino, inode)

    def test_internal_snapshot_symlink_is_preserved_in_local_seed(self):
        repo, snapshot = self.model_repository()
        blob = repo / "blobs" / "hash"
        blob.parent.mkdir()
        blob.write_bytes(b"GGUFcached")
        weights = snapshot / "weights.gguf"
        weights.unlink()
        weights.symlink_to("../../blobs/hash")
        self.readonly(repo)
        _, hub = select_cache(self.env, [repo.name])
        copied = hub / repo.name / "snapshots/revision/weights.gguf"
        self.assertTrue(copied.is_symlink())
        self.assertEqual(copied.resolve(), hub / repo.name / "blobs/hash")
        self.assertEqual(copied.read_bytes(), b"GGUFcached")
        self.assertNotEqual(copied.resolve(), blob)

    def test_existing_fallback_merges_missing_files_without_overwrite(self):
        repo, snapshot = self.model_repository()
        (snapshot / "extra.gguf").write_bytes(b"GGUFextra")
        (snapshot / "weights.gguf.partial").write_bytes(b"old partial")
        fallback = self.home.parent / "lemonade-ci-hf"
        target = fallback / "hub" / repo.name / "snapshots/revision"
        target.mkdir(parents=True)
        (target / "weights.gguf").write_bytes(b"current cached data")
        self.assertEqual(
            select_cache(self.env, [repo.name]), (fallback, fallback / "hub")
        )
        self.assertEqual((target / "weights.gguf").read_bytes(), b"current cached data")
        self.assertEqual((target / "extra.gguf").read_bytes(), b"GGUFextra")
        self.assertFalse((target / "weights.gguf.partial").exists())

    def test_incomplete_seed_does_not_activate_old_manifest(self):
        repo, snapshot = self.model_repository()
        (snapshot / "weights.gguf").unlink()
        (snapshot / "weights.gguf.partial").write_bytes(b"partial bytes")
        (snapshot / ".download_manifest.json").write_text("{}")
        self.readonly(repo)
        _, hub = select_cache(self.env, [repo.name])
        target = hub / repo.name / "snapshots/revision"
        self.assertEqual(
            (target / "weights.gguf.partial").read_bytes(), b"partial bytes"
        )
        self.assertFalse((target / "weights.gguf").exists())
        self.assertFalse((target / ".download_manifest.json").exists())
        self.assertFalse((hub / repo.name / "refs/main").exists())

    def test_failed_local_copy_does_not_publish_partial_weight(self):
        repo, snapshot = self.model_repository()
        self.readonly(repo)

        def fail_copy(command, **kwargs):
            Path(command[-1]).write_bytes(b"unfinished local copy")
            raise subprocess.CalledProcessError(1, command)

        with patch("prepare_devlab_hf_cache.subprocess.run", side_effect=fail_copy):
            with self.assertRaises(subprocess.CalledProcessError):
                select_cache(self.env, [repo.name])
        target = self.home.parent / "lemonade-ci-hf" / "hub" / repo.name
        self.assertFalse((target / "refs/main").exists())
        self.assertFalse((target / "snapshots/revision/weights.gguf").exists())
        self.assertEqual((snapshot / "weights.gguf").read_bytes(), b"GGUFcached")
        self.assertFalse(list(target.rglob(".lemonade-ci-seed-*")))
        _, hub = select_cache(self.env, [repo.name])
        self.assertEqual(
            (hub / repo.name / "snapshots/revision/weights.gguf").read_bytes(),
            b"GGUFcached",
        )

    def test_seed_rejects_link_outside_repository(self):
        repo, snapshot = self.model_repository()
        external = self.scratch / "outside"
        external.write_bytes(b"not a cache file")
        (snapshot / "escape").symlink_to(external)
        self.readonly(repo)
        with self.assertRaisesRegex(OSError, "escapes its repository"):
            select_cache(self.env, [repo.name])
        self.assertEqual(external.read_bytes(), b"not a cache file")

    def test_required_repositories_resolve_every_matrix_entry(self):
        for wrapped, backend in (
            ("ds4", "rocm"),
            ("llamacpp", "nathanw"),
            ("llamacpp", "halobox"),
            ("rocmfpx", "rocm"),
            ("halogen", "rocm"),
            ("gufo", "rocm"),
            ("loom", "hrx"),
        ):
            with self.subTest(wrapped=wrapped, backend=backend):
                repos = required_repositories(wrapped, backend)
                self.assertTrue(repos)
                self.assertEqual(repos, sorted(set(repos)))
                self.assertTrue(all(name.startswith("models--") for name in repos))

    def test_exports_both_paths_for_subsequent_steps(self):
        github_env = self.root / "github-env"
        script = Path(__file__).with_name("prepare_devlab_hf_cache.py")
        env = dict(os.environ, **self.env, GITHUB_ENV=str(github_env))
        env.pop("HF_HUB_CACHE", None)
        subprocess.run(
            [
                sys.executable,
                str(script),
                "--wrapped-server",
                "loom",
                "--backend",
                "hrx",
            ],
            env=env,
            check=True,
        )
        self.assertEqual(
            github_env.read_text(), f"HF_HOME={self.home}\nHF_HUB_CACHE={self.hub}\n"
        )


if __name__ == "__main__":
    unittest.main()
