"""Regression tests for the cache setup used by the Devlab container matrix."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from prepare_devlab_hf_cache import select_cache


class PrepareDevlabHFCacheTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.scratch = self.root / "scratch"
        self.home = self.scratch / "cache" / "hf"
        self.hub = self.home / "hub"
        self.hub.mkdir(parents=True)
        self.env = {
            "HF_HOME": str(self.home),
            "GITHUB_WORKSPACE": str(self.root / "workspace"),
            "RUNNER_TEMP": str(self.root / "runner-temp"),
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

    def test_unwritable_existing_fallback_does_not_create_new_cache(self):
        self.readonly(self.hub)
        fallback = self.home / "lemonade-ci-hf" / "hub"
        fallback.mkdir(parents=True)
        self.readonly(fallback)
        with self.assertRaisesRegex(RuntimeError, "No writable persistent HF cache"):
            select_cache(self.env)
        self.assertFalse((self.home.parent / "lemonade-ci-hf").exists())

    def test_rejects_job_local_and_missing_cache(self):
        for key in ("GITHUB_WORKSPACE", "RUNNER_TEMP"):
            with self.subTest(key=key):
                self.env["HF_HOME"] = str(Path(self.env[key]) / "hf")
                with self.assertRaisesRegex(ValueError, "outside"):
                    select_cache(self.env)
        del self.env["HF_HOME"]
        with self.assertRaisesRegex(ValueError, "absolute"):
            select_cache(self.env)

    def test_exports_both_paths_for_subsequent_steps(self):
        github_env = self.root / "github-env"
        script = Path(__file__).with_name("prepare_devlab_hf_cache.py")
        env = dict(os.environ, **self.env, GITHUB_ENV=str(github_env))
        env.pop("HF_HUB_CACHE", None)
        subprocess.run([sys.executable, str(script)], env=env, check=True)
        self.assertEqual(
            github_env.read_text(), f"HF_HOME={self.home}\nHF_HUB_CACHE={self.hub}\n"
        )


if __name__ == "__main__":
    unittest.main()
