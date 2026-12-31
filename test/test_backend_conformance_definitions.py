import argparse
from contextlib import nullcontext, redirect_stdout
from io import StringIO
import json
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import Mock, patch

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
            bc.adapter_inputs(args)
        self.assertEqual(args.lemond, "/local/lemond")
        self.assertEqual(args.model, Path("/local.model"))
        self.assertEqual(args.engine_config, directory.parent / "config.json")

    def test_unkeyed_listener_is_never_accepted_or_shut_down(self):
        client = Mock()
        client.health.return_value = {"status": "ok"}
        client.requires_key.return_value = False
        process = Mock()
        process.poll.return_value = None
        with (
            patch.object(bc, "Client", return_value=client),
            patch.object(bc.socket, "socket"),
            patch.object(bc.subprocess, "Popen", return_value=process),
            patch.object(bc.time, "monotonic", side_effect=[0, 1, 31]),
            patch.object(bc.time, "sleep"),
        ):
            with self.assertRaisesRegex(bc.CheckError, "did not start"):
                with bc.private_server("/private/lemond", self.root, {}, []):
                    self.fail("An unkeyed listener was mistaken for the private child")
        client.call.assert_not_called()
        process.terminate.assert_called_once()

    def test_shutdown_rechecks_the_key_before_sending_a_request(self):
        client = Mock()
        client.health.side_effect = [{"status": "ok"}, bc.CheckError("key rejected")]
        client.requires_key.return_value = True
        process = Mock()
        process.poll.return_value = None
        with (
            patch.object(bc, "Client", return_value=client),
            patch.object(bc.socket, "socket"),
            patch.object(bc.subprocess, "Popen", return_value=process),
        ):
            with self.assertRaisesRegex(bc.CheckError, "did not shut down cleanly"):
                with bc.private_server("/private/lemond", self.root, {}, []):
                    pass
        client.call.assert_not_called()
        process.terminate.assert_called_once()

    def test_adapter_setup_errors_are_visible_in_the_legacy_levels(self):
        with (
            patch.dict(
                "os.environ", {"LEMONADE_CONFORMANCE_ADAPTER_LEMOND": sys.executable}
            ),
            redirect_stdout(StringIO()) as output,
        ):
            code = bc.main(
                [
                    "--lemond",
                    "http://127.0.0.1:9999",
                    "--definition",
                    "external",
                    "--backends-d",
                    str(self.root / "backends.d"),
                    "--model",
                    "external-a",
                    "--cpu-only",
                    "--json",
                ]
            )
        report = json.loads(output.getvalue())
        self.assertEqual(code, 2)
        self.assertEqual(report["earned"], 0)
        self.assertEqual(
            report["levels"]["L1"], {"status": "FAIL", "detail": report["error"]}
        )
        self.assertIn("user_models.json", report["error"])

    def test_replays_pinned_adapter_argv_and_returns_legacy_exit_status(self):
        directory = self.root / "config" / "backends.d"
        directory.mkdir(parents=True)
        source = directory / "external.json"
        source.write_text(json.dumps({"id": "external"}))
        model = self.root / "local-model.fixture"
        model.write_text("CPU fixture")
        model_info = {"checkpoint": str(model), "labels": ["chat"]}
        (directory.parent / "user_models.json").write_text(
            json.dumps({"external-a": model_info, "external-b": model_info})
        )
        (directory.parent / "config.json").write_text("{}")
        args = [
            "--lemond",
            "http://127.0.0.1:9999",
            "--definition",
            str(source),
            "--backends-d",
            str(directory),
            "--model",
            "external-a",
            "--other",
            "external-b",
            "--cpu-only",
            "--json",
        ]
        client = Mock()
        client.call.return_value = {
            "definition": {"recipe": "external", "definition_hash": "hash"}
        }
        client.register.side_effect = ["user.conformance-a", "user.conformance-b"]
        checks = {
            name: {"status": bc.NOT_TESTED, "detail": "unobserved"}
            for name in bc.CHECKS
        }
        output = StringIO()
        with (
            patch.dict(
                "os.environ", {"LEMONADE_CONFORMANCE_ADAPTER_LEMOND": sys.executable}
            ),
            patch.object(
                bc, "private_server", return_value=nullcontext(client)
            ) as server,
            patch.object(bc, "run", return_value={"checks": checks}),
            redirect_stdout(output),
        ):
            result = bc.main([*args, "--work-dir", str(self.root / "work")])
        self.assertEqual(result, 1)
        self.assertEqual(json.loads(output.getvalue())["earned"], 0)
        self.assertEqual(server.call_args.args[0], Path(sys.executable).resolve())
        self.assertEqual(server.call_args.args[2]["log_level"], "debug")
        self.assertEqual(
            [call.args[2] for call in client.register.call_args_list], [model, model]
        )

    def test_reference_arg_accepts_file_or_inline_json(self):
        payload = {"prompt": "hi", "max_tokens": 8, "sha256": "a" * 64}
        inline = bc.parse_reference_arg(json.dumps(payload))
        self.assertEqual(inline, payload)
        ref_file = self.root / "reference.json"
        ref_file.write_text(json.dumps(payload), encoding="utf-8")
        from_file = bc.parse_reference_arg(str(ref_file))
        self.assertEqual(from_file, payload)
        with self.assertRaisesRegex(bc.CheckError, "JSON object"):
            bc.parse_reference_arg("[]")
