import importlib.util
import json
import os
import sys
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "strata_prepare", ROOT / "src" / "cpp" / "resources" / "strata_prepare.py"
)
bridge = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(bridge)


class StrataModelsTest(unittest.TestCase):
    def test_preparation(self):
        setup = SimpleNamespace(
            FAMILIES={"qwen": {}},
            OWN_PATH_FAMILIES={"qwen36": {"arch": "qwen35moe"}},
            get_llama_cpp=lambda: Path("llama.cpp"),
            ram_gb=lambda: 64,
            kv_streaming_wanted=lambda *_: True,
            model_shards=lambda *_: 2,
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            request = {
                "backend": "rocm",
                "context": 262144,
                "parallel": 1,
                "paths": {
                    "main": str(root / "model.gguf"),
                    "shard_2": str(root / "model-2.gguf"),
                },
                "output": str(root),
                "cache": str(root / "cache"),
                "mtp_cache": str(root / "mtp"),
                "offline": False,
                "executable": str(root / "strata"),
                "name": "model",
                "args": ["--chunk", "512"],
                "config": str(root / "config.json"),
            }
            for family, model, tool in (
                ("qwen36", "Q8_0", "tools/strata_tokenizer.py"),
                ("qwen", "Q2_0", "tools/iq_pack.py"),
            ):
                with self.subTest(family=family), patch.object(
                    bridge, "run_tool"
                ) as run, patch.object(
                    bridge, "prepare_mtp", return_value=root / "mtp" / "rt"
                ), patch.object(
                    bridge, "ple_shard", return_value=root / "model.gguf"
                ):
                    request["selection"] = {
                        "family": family,
                        "model": model,
                        "backends": ["rocm"],
                    }
                    bridge.prepare(setup, root, request)
                    config = json.loads(Path(request["config"]).read_text())
                    self.assertEqual(run.call_args.args[1], tool)
                    args = config["args"]
                    self.assertEqual(args[args.index("--max-context") + 1], "262144")
                    self.assertEqual(config["user_args"], ["--chunk", "512"])
                    self.assertNotIn("--prefill", args)
                    self.assertEqual(config["backend"], "hip")
                    self.assertEqual(
                        args[args.index("--mtp") + 1],
                        "2" if family == "qwen36" else str(root / "mtp" / "rt"),
                    )

    def test_vision(self):
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={"qwen36": {"arch": "qwen35moe"}},
        )
        calls = []
        modes = {}

        def choose(folder, asked, *, windows, mac=False):
            calls.append((Path(folder), asked, windows, mac))
            mode, note = modes.get(asked, ("gpu", ""))
            folder = Path(folder)
            return SimpleNamespace(
                mode=mode,
                exe=folder
                / ("strata-vision-hip" if mode == "gpu" else "strata-vision"),
                cpu_exe=folder / "strata-vision",
                note=note,
            )

        def vision_section(reader, base):
            out = {**base, "exe": str(reader.exe), "gpu": reader.mode == "gpu"}
            if reader.mode == "gpu":
                out["cpu_exe"] = str(reader.cpu_exe)
            return out

        vision_reader = SimpleNamespace(choose=choose, vision_section=vision_section)
        modules = {
            "strata_control": SimpleNamespace(vision_reader=vision_reader),
            "strata_control.vision_reader": vision_reader,
        }

        def prepare(backend, args, with_vision=True):
            calls.clear()
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                paths = {"main": str(root / "model.gguf")}
                if with_vision:
                    paths["vision"] = str(root / "mmproj.gguf")
                request = {
                    "backend": backend,
                    "context": 8192,
                    "parallel": 1,
                    "paths": paths,
                    "selection": {
                        "family": "qwen36",
                        "model": "Q8_0",
                        "backends": [backend],
                    },
                    "output": str(root),
                    "cache": str(root / "cache"),
                    "mtp_cache": str(root / "mtp"),
                    "offline": False,
                    "executable": str(root / "strata"),
                    "name": "model",
                    "args": args,
                    "config": str(root / "config.json"),
                }
                with patch.object(bridge, "run_tool"), patch.dict(sys.modules, modules):
                    bridge.prepare(setup, root, request)
                config = json.loads(Path(request["config"]).read_text())
                return root, config

        root, config = prepare("rocm", [])
        self.assertEqual(calls, [(root, "yes", os.name == "nt", False)])
        self.assertEqual(
            config["vision"],
            {
                "mmproj": str(root / "mmproj.gguf"),
                "model": str(root / "model.gguf"),
                "exe": str(root / "strata-vision-hip"),
                "gpu": True,
                "cpu_exe": str(root / "strata-vision"),
            },
        )
        self.assertEqual(config["args"][-3:], ["--vision", "--vram-reserve-mib", "700"])

        modes["cpu"] = ("cpu", "")
        for args in (["--vision", "cpu"], ["--vision=cpu"]):
            root, config = prepare("rocm", args)
            self.assertEqual(calls[0][1], "cpu")
            self.assertFalse(config["vision"]["gpu"])
            self.assertEqual(config["args"][-1], "--vision")
            self.assertNotIn("--vram-reserve-mib", config["args"])
            self.assertEqual(config["user_args"], [])

        _, config = prepare("rocm", ["--vram-reserve-mib", "1024"])
        self.assertEqual(config["args"][-1], "--vision")
        self.assertEqual(config["user_args"], ["--vram-reserve-mib", "1024"])

        prepare("metal", [])
        self.assertTrue(calls[0][3])

        modes["off"] = ("none", "")
        _, config = prepare("rocm", ["--vision", "off"])
        self.assertNotIn("vision", config)
        self.assertNotIn("--vision", config["args"])
        self.assertEqual(config["user_args"], [])

        modes["yes"] = ("none", "this engine has no picture reader: pictures off")
        with patch("builtins.print") as printed:
            _, config = prepare("rocm", [])
        self.assertNotIn("vision", config)
        self.assertIn("pictures off", printed.call_args.args[0])
        del modes["yes"]

        with self.assertRaisesRegex(ValueError, "--vision"):
            prepare("rocm", ["--vision", "bogus"])

        _, config = prepare("rocm", ["--vision", "off"], with_vision=False)
        self.assertEqual(calls, [])
        self.assertNotIn("vision", config)
        self.assertNotIn("--vision", config["args"])
        self.assertEqual(config["user_args"], [])

    def test_catalog(self):
        registry = json.loads(
            (ROOT / "src" / "cpp" / "resources" / "server_models.json").read_text()
        )
        models = [row for row in registry.values() if row.get("recipe") == "strata"]
        self.assertTrue(models)
        for row in models:
            self.assertEqual(
                "vision" in row.get("labels", []),
                "vision" in row.get("checkpoints", {}),
            )
            self.assertNotIn("DeepSeek", str(row))
            self.assertNotIn("NVFP4-QAD", str(row))
            sources = row.get("checkpoints", {"main": row.get("checkpoint")})
            revisions = row["strata"].get("revisions")
            if revisions is not None:
                self.assertEqual(set(sources), set(revisions))
            else:
                self.assertEqual(len(row["strata"]["revision"]), 40)


if __name__ == "__main__":
    unittest.main()
