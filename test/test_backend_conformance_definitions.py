import argparse
import json
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

from test.test_backend_conformance_levels import bc


class DefinitionInputs(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(dir=bc.REPO)
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def test_external_sources_are_passed_to_the_daemon(self):
        child = self.root / "child.json"
        child.write_text(json.dumps({"id": "child", "extends": {"external": "parent"}}))
        parent = self.root / "parent.json"
        parent.write_text(json.dumps({"id": "parent"}))
        definition, sources = bc.configured_sources(str(child), [self.root])
        self.assertEqual(definition, "child")
        self.assertEqual(set(sources), {child, parent})

    def test_only_engine_paths_are_copied_to_private_config(self):
        source = self.root / "config.json"
        source.write_text(
            json.dumps(
                {
                    "models_dir": "/existing",
                    "max_loaded_models": 4,
                    "custom": {"cpu_bin": "/engine", "api_key": "discard"},
                }
            )
        )
        config = bc.engine_config(source)
        self.assertNotIn("models_dir", config)
        self.assertEqual(config["max_loaded_models"], 1)
        self.assertEqual(config["custom"], {"cpu_bin": "/engine"})

    def test_explicit_selector_cannot_override_a_container_definition(self):
        with self.assertRaisesRegex(bc.CheckError, "selects halobox"):
            bc.selected_backend(
                {"backend_selector": "halobox", "backend_option": "llamacpp_backend"},
                "nathanw",
            )

    def test_url_requires_the_adapter_bridge_and_is_replaced_by_a_binary(self):
        directory = self.root / "config" / "backends.d"
        directory.mkdir(parents=True)
        (directory.parent / "user_models.json").write_text(
            json.dumps({"test-a": {"checkpoint": "/local.model", "labels": ["chat"]}})
        )
        args = argparse.Namespace(
            lemond="http://127.0.0.1:9999",
            backends_d=[directory],
            cpu_only=True,
            model=Path("test-a"),
            other=None,
        )
        with patch.dict("os.environ", {}, clear=True):
            with self.assertRaisesRegex(bc.CheckError, "name an executable"):
                bc.adapter_inputs(args)
        with patch.dict(
            "os.environ", {"LEMONADE_CONFORMANCE_ADAPTER_LEMOND": "/local/lemond"}
        ):
            self.assertTrue(bc.adapter_inputs(args))
        self.assertEqual(args.lemond, "/local/lemond")
        self.assertEqual(args.model, Path("/local.model"))
        self.assertEqual(args.engine_config, directory.parent / "config.json")
