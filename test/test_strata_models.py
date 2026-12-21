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
        wanted_calls = []
        choose_calls = []
        suffix = ".exe" if os.name == "nt" else ""

        class Reader:
            def __init__(self, mode, exe=None, cpu_exe=None, note=""):
                self.mode, self.exe, self.cpu_exe, self.note = mode, exe, cpu_exe, note

        def wanted(asked, vram_gb, make="", *, unified=False):
            wanted_calls.append((asked, vram_gb, make, unified))
            if asked in ("no", "none", "off"):
                return "none"
            if asked in ("gpu", "cpu"):
                return asked
            if unified:
                return "gpu"
            if make == "intel":
                return "cpu"
            return "cpu" if vram_gb and vram_gb < 23.5 else "gpu"

        def choose(folder, asked, *, windows, mac=False):
            choose_calls.append((Path(folder), asked, windows, mac))
            sfx = ".exe" if windows else ""
            have = {
                name: folder / (name + sfx)
                for name in ("strata-vision", "strata-vision-hip", "strata-vision-sycl")
                if (folder / (name + sfx)).is_file()
            }
            cpu = have.get("strata-vision")
            gpu = have.get("strata-vision-hip") or have.get("strata-vision-sycl")
            if mac:
                gpu = cpu
            if asked == "cpu":
                return (
                    Reader("cpu", cpu)
                    if cpu
                    else Reader(
                        "none", note="this engine has no picture reader: pictures off"
                    )
                )
            if gpu:
                return Reader("gpu", gpu, cpu)
            if cpu:
                return Reader(
                    "cpu",
                    cpu,
                    note="this engine has no GPU picture reader: pictures are read on the CPU",
                )
            return Reader(
                "none", note="this engine has no picture reader: pictures off"
            )

        def vision_section(reader, base):
            out = {**base, "exe": str(reader.exe), "gpu": reader.mode == "gpu"}
            if reader.mode == "gpu" and reader.cpu_exe:
                out["cpu_exe"] = str(reader.cpu_exe)
            else:
                out.pop("cpu_exe", None)
            return out

        vision_reader = SimpleNamespace(
            Reader=Reader, wanted=wanted, choose=choose, vision_section=vision_section
        )
        modules = {
            "strata_control": SimpleNamespace(vision_reader=vision_reader),
            "strata_control.vision_reader": vision_reader,
        }

        def prepare(
            backend, args, readers=("strata-vision",), vram=32, with_vision=True
        ):
            wanted_calls.clear()
            choose_calls.clear()
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                for name in readers:
                    (root / (name + suffix)).touch()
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
                    "vram_gb": vram,
                    "gpu_make": "intel" if backend == "sycl" else "",
                }
                with patch.object(bridge, "run_tool"), patch.dict(sys.modules, modules):
                    bridge.prepare(setup, root, request)
                return root, json.loads(Path(request["config"]).read_text())

        both = ("strata-vision", "strata-vision-hip")
        root, config = prepare("rocm", [], both)
        self.assertEqual(wanted_calls, [("yes", 32, "", False)])
        self.assertEqual(choose_calls, [(root, "gpu", os.name == "nt", False)])
        self.assertEqual(
            config["vision"],
            {
                "mmproj": str(root / "mmproj.gguf"),
                "model": str(root / "model.gguf"),
                "exe": str(root / ("strata-vision-hip" + suffix)),
                "gpu": True,
                "cpu_exe": str(root / ("strata-vision" + suffix)),
            },
        )
        self.assertEqual(config["args"][-3:], ["--vision", "--vram-reserve-mib", "700"])

        root, config = prepare("rocm", [], both, vram=8)
        self.assertEqual(wanted_calls, [("yes", 8, "", False)])
        self.assertEqual(choose_calls, [(root, "cpu", os.name == "nt", False)])
        self.assertFalse(config["vision"]["gpu"])
        self.assertEqual(config["args"][-1], "--vision")
        self.assertNotIn("--vram-reserve-mib", config["args"])

        for args in (["--vision", "cpu"], ["--vision=cpu"]):
            _, config = prepare("rocm", args, both)
            self.assertEqual(wanted_calls[0][0], "cpu")
            self.assertFalse(config["vision"]["gpu"])
            self.assertEqual(config["user_args"], [])

        _, config = prepare("rocm", ["--vram-reserve-mib", "1024"], both)
        self.assertEqual(config["args"][-1], "--vision")
        self.assertEqual(config["user_args"], ["--vram-reserve-mib", "1024"])

        root, config = prepare("cuda", [])
        self.assertEqual(wanted_calls, [("yes", 32, "", False)])
        self.assertEqual(choose_calls, [])
        self.assertEqual(
            config["vision"],
            {
                "mmproj": str(root / "mmproj.gguf"),
                "model": str(root / "model.gguf"),
                "exe": str(root / ("strata-vision" + suffix)),
                "gpu": True,
            },
        )
        self.assertEqual(config["args"][-3:], ["--vision", "--vram-reserve-mib", "700"])

        _, config = prepare("cuda", [], vram=8)
        self.assertFalse(config["vision"]["gpu"])
        self.assertNotIn("--vram-reserve-mib", config["args"])

        with patch("builtins.print") as printed:
            _, config = prepare("cuda", [], ())
        self.assertNotIn("vision", config)
        self.assertNotIn("--vision", config["args"])
        self.assertIn("not found", printed.call_args.args[0])

        _, config = prepare("cuda", ["--vision", "gpu"], vram=8)
        self.assertTrue(config["vision"]["gpu"])

        _, config = prepare("sycl", [], ("strata-vision", "strata-vision-sycl"))
        self.assertEqual(wanted_calls[0][2], "intel")
        self.assertFalse(config["vision"]["gpu"])

        root, config = prepare("metal", [])
        self.assertTrue(wanted_calls[0][3])
        self.assertEqual(choose_calls, [(root, "gpu", os.name == "nt", True)])
        self.assertTrue(config["vision"]["gpu"])

        _, config = prepare("rocm", ["--vision", "off"], both)
        self.assertNotIn("vision", config)
        self.assertNotIn("--vision", config["args"])
        self.assertEqual(config["user_args"], [])

        with patch("builtins.print") as printed:
            _, config = prepare("rocm", [], ())
        self.assertNotIn("vision", config)
        self.assertIn("pictures off", printed.call_args.args[0])

        with self.assertRaisesRegex(ValueError, "--vision"):
            prepare("rocm", ["--vision", "bogus"], both)

        _, config = prepare("rocm", [], with_vision=False)
        self.assertEqual(wanted_calls, [])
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
