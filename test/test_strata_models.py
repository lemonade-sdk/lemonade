import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "strata_prepare", ROOT / "src" / "cpp" / "resources" / "strata_prepare.py"
)
bridge = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(bridge)


class StrataModelsTest(unittest.TestCase):
    def test_qwen4_gguf_preparation(self):
        class AcquisitionRefused(RuntimeError):
            pass

        family = SimpleNamespace(
            ARCH="qwen4exp_q4_lite",
            GGUF_BUILDS=(
                "UD-Q4_K_XL",
                "UD-Q5_K_XL",
                "UD-Q6_K_XL",
                "UD-Q8_K_XL",
                "GSQ-RCO-IQ2_S",
            ),
            GGUF_PROFILE_FILE="expert-profile-40x256.bin",
            GGUF_MTP_RT="mtp-rt",
            GGUF_MTP_CHAIN=(
                "tools/mtp_fetch.py",
                "tools/mtp_pack.py",
                "tools/mtp_rt.py",
            ),
            GGUF_MTP_WORKDIR="mtp-bf16",
            GGUF_MTP_PACKED="mtp-q8_0.gguf",
            MTP_REPO="Qwen/Qwen4-35B-A3B",
            HF_REVISION="hf-revision",
            TOKENIZER_DIR="tokenizer",
            TOKENIZER_FILE="tokenizer.json",
            CHAT_TEMPLATE_FILE="chat_template.jinja",
            MTP_CONFIG_KEY="qwen4_mtp",
            MTP_MODE_KEY="qwen4_mtp_mode",
            gguf_engine_args=lambda trunk, ple, **kwargs: [
                "--native",
                str(trunk),
                "--ple-gguf",
                str(ple),
                "--max-context",
                str(kwargs["ctx"]),
            ],
            model_key=lambda build: f"qwen4-35b-a3b-{build.lower()}",
            write_uniform_profile=lambda path: path.write_text(
                "profile", encoding="utf-8"
            ),
        )
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={},
            ROOT=None,
            acquisition=SimpleNamespace(AcquisitionRefused=AcquisitionRefused),
            qwen4_gguf_prepare=Mock(),
            run=Mock(),
            refresh_draft_vocab=lambda runtime: (
                runtime / "draft_vocab.bin"
            ).write_text("vocab", encoding="utf-8"),
            qwen4_tokenizer_dir=lambda model, out, engine, data: out,
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            setup.ROOT = root / "control"
            cache = root / "cache"
            trunk = cache / "trunk40.gguf"
            mtp = cache / "mtp-rt"
            setup.qwen4_gguf_prepare.return_value = trunk
            for name in family.GGUF_MTP_CHAIN:
                tool = setup.ROOT / name
                tool.parent.mkdir(parents=True, exist_ok=True)
                tool.write_text("", encoding="utf-8")

            def prepare_mtp_runtime(command):
                if Path(command[1]).name == "mtp_rt.py":
                    runtime = Path(command[command.index("--out") + 1])
                    runtime.mkdir(parents=True, exist_ok=True)
                    for name in bridge.QWEN4_GGUF_MTP_RUNTIME_FILES:
                        if name == "draft_vocab.bin":
                            continue
                        (runtime / name).write_text("runtime", encoding="utf-8")

            setup.run.side_effect = prepare_mtp_runtime
            paths = {}
            for role, filename in (
                ("main", "Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf"),
                ("shard_2", "Qwen4-35B-A3B-UD-Q4_K_XL-00002-of-00002.gguf"),
                ("tokenizer_json", "tokenizer.json"),
                ("tokenizer_config", "tokenizer_config.json"),
                ("chat_template", "chat_template.jinja"),
                ("generation_config", "generation_config.json"),
            ):
                path = root / filename
                path.write_text(role, encoding="utf-8")
                paths[role] = str(path)
            request = {
                "backend": "rocm",
                "context": 32768,
                "parallel": 1,
                "paths": paths,
                "output": str(root),
                "cache": str(cache),
                "offline": False,
                "executable": str(root / "strata"),
                "name": "Qwen4 GGUF",
                "args": [],
                "config": str(root / "config.json"),
                "drafting": "auto",
                "selection": {
                    "family": "qwen4",
                    "model": "UD-Q4_K_XL",
                    "format": "gguf",
                    "backends": ["rocm"],
                },
            }
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertEqual(config["arch"], "qwen4exp_q4_lite")
            self.assertEqual(config["model_name"], "qwen4-35b-a3b-ud-q4_k_xl")
            self.assertEqual(config["backend"], "hip")
            self.assertEqual(config["args"][0:2], ["--native", str(trunk)])
            self.assertEqual(config["args"][3], paths["shard_2"])
            self.assertEqual(config["qwen4_mtp"], str(mtp))
            self.assertEqual(config["qwen4_mtp_mode"], "auto")
            setup.qwen4_gguf_prepare.assert_called_once_with(
                cache, Path(paths["main"]), cache, "UD-Q4_K_XL"
            )
            self.assertEqual(setup.run.call_count, 3)
            fetch_command = setup.run.call_args_list[0].args[0]
            self.assertEqual(fetch_command[0], sys.executable)
            self.assertEqual(Path(fetch_command[1]).name, "mtp_fetch.py")
            self.assertNotIn("-I", fetch_command)
            self.assertIn(
                "https://huggingface.co/Qwen/Qwen4-35B-A3B/resolve/hf-revision/",
                fetch_command,
            )
            for arguments in (["--mtp", "off"], ["--mtp=off"], ["--spec", "0"]):
                for offline in (False, True):
                    with self.subTest(arguments=arguments, offline=offline):
                        disabled = dict(
                            request,
                            args=arguments,
                            drafting="mtp",
                            offline=offline,
                            cache=str(root / "disabled-cache"),
                        )
                        with patch.dict(
                            sys.modules,
                            {"strata_control": SimpleNamespace(qwen4_family=family)},
                        ):
                            bridge.prepare(setup, root, disabled)
                        config = json.loads(
                            Path(request["config"]).read_text(encoding="utf-8")
                        )
                        self.assertNotIn("qwen4_mtp", config)
                        self.assertEqual(config["qwen4_mtp_mode"], "off")
                        self.assertEqual(setup.run.call_count, 3)
            for quant, ple_quant in (
                ("UD-Q5_K_XL", "UD-Q5_K_XL"),
                ("UD-Q6_K_XL", "UD-Q6_K_XL"),
                ("UD-Q8_K_XL", "UD-Q6_K_XL"),
            ):
                with self.subTest(quant=quant):
                    request["selection"]["model"] = quant
                    request["paths"]["main"] = str(root / f"{quant}-shard1.gguf")
                    request["paths"]["shard_2"] = str(root / f"{ple_quant}-shard2.gguf")
                    with patch.dict(
                        sys.modules,
                        {"strata_control": SimpleNamespace(qwen4_family=family)},
                    ):
                        bridge.prepare(setup, root, request)
                    config = json.loads(
                        Path(request["config"]).read_text(encoding="utf-8")
                    )
                    self.assertEqual(
                        config["model_name"], f"qwen4-35b-a3b-{quant.lower()}"
                    )
                    self.assertEqual(config["args"][3], request["paths"]["shard_2"])
                    self.assertEqual(config["qwen4_mtp"], str(mtp))
                    setup.qwen4_gguf_prepare.assert_called_with(
                        cache, Path(request["paths"]["main"]), cache, quant
                    )
            self.assertEqual(setup.run.call_count, 3)

            (mtp / "dense.txt").unlink()
            request["offline"] = True
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertNotIn("qwen4_mtp", config)
            self.assertEqual(setup.run.call_count, 3)
            request["drafting"] = "mtp"
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                with self.assertRaisesRegex(RuntimeError, "not prepared while offline"):
                    bridge.prepare(setup, root, request)
            self.assertEqual(setup.run.call_count, 3)
            request["drafting"] = "auto"
            request["offline"] = False
            (mtp / "dense.txt").write_text("runtime", encoding="utf-8")
            request["offline"] = True
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertEqual(config["qwen4_mtp"], str(mtp))
            self.assertEqual(config["qwen4_mtp_mode"], "auto")
            request["offline"] = False

            for quant, backends in bridge.QWEN4_EXTRA_GGUF_BACKENDS.items():
                with self.subTest(quant=quant):
                    request["selection"]["model"] = quant
                    request["name"] = f"Qwen4-35B-A3B-{quant}-Strata"
                    request["paths"]["main"] = str(root / f"{quant}-shard1.gguf")
                    request["paths"]["shard_2"] = str(root / f"{quant}-ple.gguf")
                    with patch.dict(
                        sys.modules,
                        {"strata_control": SimpleNamespace(qwen4_family=family)},
                    ):
                        bridge.prepare(setup, root, request)
                    config = json.loads(
                        Path(request["config"]).read_text(encoding="utf-8")
                    )
                    self.assertIn("rocm", backends)
                    self.assertEqual(config["model_name"], "qwen4-35b-a3b-ud-q4_k_xl")
                    self.assertEqual(config["aliases"], [request["name"]])
                    self.assertEqual(config["args"][3], request["paths"]["shard_2"])
                    self.assertEqual(config["qwen4_mtp"], str(mtp))
                    setup.qwen4_gguf_prepare.assert_called_with(
                        cache, Path(request["paths"]["main"]), cache, "UD-Q4_K_XL"
                    )

            family.gguf_mtp_in_file = lambda build: build == "GSQ-RCO-IQ2_S"
            embedded = cache / "embedded-mtp-runtime"
            setup.qwen4_gguf_file_mtp_rt = Mock(return_value=embedded)
            embedded.mkdir()
            for name in bridge.QWEN4_GGUF_MTP_RUNTIME_FILES:
                (embedded / name).write_text("runtime", encoding="utf-8")
            request["selection"]["model"] = "GSQ-RCO-IQ2_S"
            request["selection"]["backends"] = ["rocm"]
            request["paths"]["main"] = str(root / "GSQ-RCO-IQ2_S-shard1.gguf")
            request["paths"]["shard_2"] = str(root / "GSQ-RCO-IQ2_S-ple.gguf")
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertEqual(config["qwen4_mtp"], str(embedded))
            setup.qwen4_gguf_file_mtp_rt.assert_called_with(
                cache, "GSQ-RCO-IQ2_S", Path(request["paths"]["main"])
            )
            self.assertEqual(setup.qwen4_gguf_file_mtp_rt.call_count, 1)
            self.assertEqual(setup.run.call_count, 3)
            request["offline"] = True
            request["drafting"] = "mtp"
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertEqual(config["qwen4_mtp"], str(embedded))
            self.assertEqual(config["qwen4_mtp_mode"], "on")
            self.assertEqual(setup.run.call_count, 3)
            request["offline"] = False
            request["drafting"] = "auto"

            request["backend"] = "sycl"
            request["selection"]["backends"] = ["sycl"]
            request["selection"]["model"] = "UD-IQ2_M"
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                with self.assertRaisesRegex(ValueError, "Unsupported.*sycl.*UD-IQ2_M"):
                    bridge.prepare(setup, root, request)
                request["selection"]["model"] = "BF16"
                with self.assertRaisesRegex(ValueError, "Unsupported.*BF16"):
                    bridge.prepare(setup, root, request)
                for backend in ("cuda", "rocm", "sycl"):
                    request["backend"] = backend
                    request["selection"]["backends"] = [backend]
                    for quant in ("UD-IQ1_M", "UD-IQ1_S", "UD-IQ2_XS", "UD-IQ2_XXS"):
                        with self.subTest(backend=backend, quant=quant):
                            request["selection"]["model"] = quant
                            with self.assertRaisesRegex(
                                ValueError, f"Unsupported.*{quant}"
                            ):
                                bridge.prepare(setup, root, request)

    def test_qwen4_gguf_requested_mtp_fails_if_control_refuses_preparation(self):
        class AcquisitionRefused(RuntimeError):
            pass

        family = SimpleNamespace(
            ARCH="qwen4exp_q4_lite",
            GGUF_BUILDS=("UD-Q4_K_XL",),
            GGUF_PROFILE_FILE="expert-profile-40x256.bin",
            GGUF_MTP_RT="mtp-rt",
            GGUF_MTP_CHAIN=(
                "tools/mtp_fetch.py",
                "tools/mtp_pack.py",
                "tools/mtp_rt.py",
            ),
            GGUF_MTP_WORKDIR="mtp-bf16",
            GGUF_MTP_PACKED="mtp-q8_0.gguf",
            MTP_REPO="Qwen/Qwen4-35B-A3B",
            HF_REVISION="hf-revision",
            TOKENIZER_DIR="tokenizer",
            TOKENIZER_FILE="tokenizer.json",
            CHAT_TEMPLATE_FILE="chat_template.jinja",
            MTP_CONFIG_KEY="qwen4_mtp",
            MTP_MODE_KEY="qwen4_mtp_mode",
            gguf_engine_args=lambda *_, **__: ["--native", "trunk.gguf"],
            model_key=lambda build: f"qwen4-35b-a3b-{build.lower()}",
            write_uniform_profile=lambda path: path.write_text(
                "profile", encoding="utf-8"
            ),
        )
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={},
            ROOT=None,
            acquisition=SimpleNamespace(AcquisitionRefused=AcquisitionRefused),
            qwen4_gguf_prepare=Mock(return_value=Path("trunk.gguf")),
            run=Mock(side_effect=AcquisitionRefused("bundled Python is out of date")),
            qwen4_tokenizer_dir=lambda model, out, engine, data: out,
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            setup.ROOT = root / "control"
            for name in family.GGUF_MTP_CHAIN:
                tool = setup.ROOT / name
                tool.parent.mkdir(parents=True, exist_ok=True)
                tool.write_text("", encoding="utf-8")
            cache = root / "cache"
            paths = {}
            for role, filename in (
                ("main", "Qwen4-35B-A3B-UD-Q4_K_XL-00001-of-00002.gguf"),
                ("shard_2", "Qwen4-35B-A3B-UD-Q4_K_XL-00002-of-00002.gguf"),
                ("tokenizer_json", "tokenizer.json"),
                ("tokenizer_config", "tokenizer_config.json"),
                ("chat_template", "chat_template.jinja"),
                ("generation_config", "generation_config.json"),
            ):
                path = root / filename
                path.write_text(role, encoding="utf-8")
                paths[role] = str(path)
            request = {
                "backend": "rocm",
                "context": 32768,
                "parallel": 1,
                "paths": paths,
                "output": str(root),
                "cache": str(cache),
                "offline": False,
                "executable": str(root / "strata"),
                "name": "Qwen4 GGUF",
                "args": [],
                "config": str(root / "config.json"),
                "drafting": "mtp",
                "selection": {
                    "family": "qwen4",
                    "model": "UD-Q4_K_XL",
                    "format": "gguf",
                    "backends": ["rocm"],
                },
            }
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                with self.assertRaisesRegex(
                    RuntimeError, "MTP was requested but could not be prepared"
                ):
                    bridge.prepare(setup, root, request)
            self.assertEqual(setup.run.call_count, 1)

    def test_qwen4_gguf_mtp_stages_and_requires_complete_runtime(self):
        class AcquisitionRefused(RuntimeError):
            pass

        family = SimpleNamespace(
            GGUF_MTP_RT="mtp-rt",
            GGUF_MTP_CHAIN=(
                "tools/mtp_fetch.py",
                "tools/mtp_pack.py",
                "tools/mtp_rt.py",
            ),
            GGUF_MTP_WORKDIR="mtp-bf16",
            GGUF_MTP_PACKED="mtp-q8_0.gguf",
            MTP_REPO="Qwen/Qwen4-35B-A3B",
            HF_REVISION="hf-revision",
        )
        setup = SimpleNamespace(
            ROOT=None,
            acquisition=SimpleNamespace(AcquisitionRefused=AcquisitionRefused),
            run=Mock(),
            refresh_draft_vocab=lambda runtime: (
                runtime / "draft_vocab.bin"
            ).write_text("vocab", encoding="utf-8"),
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            setup.ROOT = root / "control"
            for name in family.GGUF_MTP_CHAIN:
                tool = setup.ROOT / name
                tool.parent.mkdir(parents=True, exist_ok=True)
                tool.write_text("", encoding="utf-8")
            cache = root / "cache"
            runtime = cache / "mtp-rt"

            def convert(command, *, complete):
                if Path(command[1]).name == "mtp_rt.py":
                    staging = Path(command[command.index("--out") + 1])
                    staging.mkdir(parents=True, exist_ok=True)
                    names = bridge.QWEN4_GGUF_MTP_RUNTIME_FILES
                    if not complete:
                        names = names[:-2]
                    for name in names:
                        if name == "draft_vocab.bin":
                            continue
                        (staging / name).write_text("runtime", encoding="utf-8")

            setup.run.side_effect = lambda command: convert(command, complete=False)
            self.assertIsNone(
                bridge.prepare_qwen4_gguf_mtp(setup, family, cache, "separate")
            )
            self.assertFalse(runtime.exists())
            self.assertFalse((cache / "mtp-rt.staging").exists())

            setup.run.side_effect = lambda command: convert(command, complete=True)
            self.assertEqual(
                bridge.prepare_qwen4_gguf_mtp(setup, family, cache, "separate"),
                runtime,
            )
            self.assertTrue(bridge.qwen4_gguf_mtp_runtime_complete(runtime))
            setup.run.reset_mock()
            self.assertEqual(
                bridge.prepare_qwen4_gguf_mtp(setup, family, cache, "separate"),
                runtime,
            )
            setup.run.assert_not_called()
            (runtime / "dense.txt").unlink()
            self.assertFalse(bridge.qwen4_gguf_mtp_runtime_complete(runtime))
            bridge.prepare_qwen4_gguf_mtp(setup, family, cache, "separate")
            self.assertEqual(setup.run.call_count, 3)

    def test_qwen4_embedded_mtp_runtime_is_resolved_from_build(self):
        class AcquisitionRefused(RuntimeError):
            pass

        family = SimpleNamespace(
            GGUF_MTP_RT="mtp-rt",
            gguf_mtp_in_file=lambda build: build == "GSQ-RCO-IQ2_S",
        )
        setup = SimpleNamespace(
            qwen4_gguf_file_mtp_rt=lambda folder, build, source: folder
            / "embedded-mtp-runtime",
            run=Mock(),
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            embedded = root / "embedded-mtp-runtime"
            embedded.mkdir()
            for name in bridge.QWEN4_GGUF_MTP_RUNTIME_FILES:
                (embedded / name).write_text("runtime", encoding="utf-8")
            self.assertEqual(
                bridge.prepare_qwen4_gguf_mtp(
                    setup, family, root, "GSQ-RCO-IQ2_S", root / "source.gguf"
                ),
                embedded,
            )
            setup.run.assert_not_called()
            (embedded / "dense.txt").unlink()
            self.assertIsNone(
                bridge.prepare_qwen4_gguf_mtp(
                    setup, family, root, "GSQ-RCO-IQ2_S", root / "source.gguf"
                )
            )
            setup.run.assert_not_called()
            self.assertEqual(
                bridge.qwen4_gguf_mtp_runtime_path(
                    setup, family, root, "separate-layer", root / "source.gguf"
                )[0],
                root / "mtp-rt",
            )

    def test_qwen4_native_preparation(self):
        family = SimpleNamespace(
            ARCH="qwen4exp_q4_lite",
            TOKENIZER_DIR="tokenizer",
            TOKENIZER_FILE="tokenizer.json",
            CHAT_TEMPLATE_FILE="chat_template.jinja",
            MTP_CONFIG_KEY="qwen4_mtp",
            MTP_MODE_KEY="qwen4_mtp_mode",
            build_of_file=lambda path: (
                "Compact" if path.name == "Qwen4-35B-A3B-Compact.strata" else None
            ),
            engine_args=lambda model, ple, ctx, backend: [
                "--model",
                str(model),
                "--ple-gguf",
                str(ple),
                "--max-ctx",
                str(ctx),
            ],
            model_key=lambda build: f"qwen4-35b-a3b-{build.lower()}",
        )
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={},
            qwen4_tokenizer_dir=lambda model, out, engine, data: out,
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            paths = {}
            for role, filename in (
                ("main", "Qwen4-35B-A3B-Compact.strata"),
                ("ple", "Qwen4-35B-A3B-PLE-Q4.gguf"),
                ("mtp", "Qwen4-35B-A3B-MTP.strata"),
                ("tokenizer_json", "tokenizer.json"),
                ("tokenizer_config", "tokenizer_config.json"),
                ("chat_template", "chat_template.jinja"),
                ("generation_config", "generation_config.json"),
            ):
                path = root / filename
                path.write_text(role, encoding="utf-8")
                paths[role] = str(path)
            request = {
                "backend": "rocm",
                "context": 32768,
                "parallel": 1,
                "paths": paths,
                "output": str(root),
                "cache": str(root / "cache"),
                "offline": True,
                "executable": str(root / "strata-q4-lite"),
                "name": "Qwen4 compact",
                "args": [],
                "config": str(root / "config.json"),
                "drafting": "auto",
                "selection": {
                    "family": "qwen4",
                    "model": "Compact",
                    "backends": ["rocm"],
                },
            }
            with patch.dict(
                sys.modules, {"strata_control": SimpleNamespace(qwen4_family=family)}
            ):
                bridge.prepare(setup, root, request)
            config = json.loads(Path(request["config"]).read_text(encoding="utf-8"))
            self.assertEqual(config["arch"], "qwen4exp_q4_lite")
            self.assertEqual(config["model_name"], "qwen4-35b-a3b-compact")
            self.assertEqual(config["backend"], "hip")
            self.assertEqual(config["args"][0:2], ["--model", paths["main"]])
            self.assertEqual(config["args"][3], paths["ple"])
            self.assertEqual(config["qwen4_mtp"], paths["mtp"])
            self.assertEqual(config["qwen4_mtp_mode"], "auto")
            self.assertEqual(
                (root / "cache" / "tokenizer-hf" / "tokenizer.json").read_text(
                    encoding="utf-8"
                ),
                "tokenizer_json",
            )

    def test_preparation(self):
        setup = SimpleNamespace(
            FAMILIES={"qwen": {"name": "qwen3.8-flash-next"}},
            OWN_PATH_FAMILIES={
                "qwen36": {"arch": "qwen35moe"},
                "ornith": {"arch": "qwen35moe"},
            },
            MODELS={"Q2_0": {}},
            get_llama_cpp=lambda: None,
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
                ("qwen36", "UD-IQ1_M", "tools/strata_tokenizer.py"),
                ("ornith", "Q4_K_M", "tools/strata_tokenizer.py"),
                ("qwen", "Q2_0", "tools/iq_pack.py"),
            ):
                with self.subTest(family=family, model=model), patch.object(
                    bridge, "run_tool"
                ) as run, patch.object(
                    bridge, "prepare_mtp", return_value=root / "mtp" / "rt"
                ), patch.object(
                    bridge, "ple_shard", return_value=root / "model.gguf"
                ), patch.dict(
                    sys.modules,
                    {
                        "strata_control": SimpleNamespace(
                            drafting=SimpleNamespace(
                                hardware_for=lambda _: ("hip", ["gfx1201"]),
                                choice_of=lambda *_, **__: "mtp",
                                blocked_by=lambda *_, **__: False,
                            ),
                            drafting_fetch=SimpleNamespace(),
                        )
                    },
                ):
                    request["selection"] = {
                        "family": family,
                        "model": model,
                        "backends": ["rocm"],
                    }
                    bridge.prepare(setup, root, request)
                    config = json.loads(Path(request["config"]).read_text())
                    if family == "qwen":
                        self.assertEqual(
                            config["model_name"], "qwen3.8-flash-next-q2_0"
                        )
                        self.assertEqual(config["aliases"], [request["name"]])
                    self.assertEqual(run.call_args.args[1], tool)
                    args = config["args"]
                    self.assertEqual(args[args.index("--max-context") + 1], "262144")
                    self.assertEqual(config["user_args"], ["--chunk", "512"])
                    self.assertNotIn("--prefill", args)
                    self.assertEqual(config["backend"], "hip")
                    self.assertEqual(
                        args[args.index("--mtp") + 1],
                        (
                            "2"
                            if family in ("qwen36", "ornith")
                            else str(root / "mtp" / "rt")
                        ),
                    )
                    apu = {"available": True, "integrated": True}
                    discrete = {"available": True, "integrated": False}
                    for gpus, user_args, mapped in (
                        ([apu], [], True),
                        ([discrete], [], False),
                        ([apu, discrete], [], False),
                        ([discrete, apu], [], False),
                        ([{"available": False, "integrated": True}], [], False),
                        ([{"available": True}], [], False),
                        ([apu], ["--shared-expert-arena", "arena.bin"], False),
                        ([apu], ["--resident-experts"], False),
                        ([apu], ["--resident-budget-gib=8"], False),
                    ):
                        with self.subTest(gpus=gpus, user_args=user_args):
                            request["amd_gpu"] = gpus
                            request["args"] = ["--chunk", "512", *user_args]
                            bridge.prepare(setup, root, request)
                            config = json.loads(Path(request["config"]).read_text())
                            self.assertEqual(
                                "--mmap-experts" in config["args"],
                                mapped and family == "qwen",
                            )
                            self.assertEqual(
                                config["user_args"],
                                [
                                    "--chunk",
                                    "512",
                                    *[
                                        part
                                        for arg in user_args
                                        for part in arg.split("=", 1)
                                    ],
                                ],
                            )
                    request.pop("amd_gpu")
                    request["args"] = ["--chunk", "512"]

    def test_additional_expert_pack_preparation(self):
        """Prepare supported quants that are absent from Strata's menu."""
        registry = json.loads(
            (ROOT / "src" / "cpp" / "resources" / "server_models.json").read_text(
                encoding="utf-8"
            )
        )
        for name in (
            "Swift-1.5-IQ3_S_G8-Strata",
            "Qwen3.8-Flash-Next-Gyro-L-Strata",
        ):
            selection = registry[name]["strata"]
            family, model = selection["family"], selection["model"]
            setup = SimpleNamespace(
                FAMILIES={
                    family: {
                        "name": f"qwen3.8-flash-next-{family}",
                        "shards": 1 if family == "gyro" else 2,
                    }
                },
                OWN_PATH_FAMILIES={},
                MODELS={},
                ram_gb=lambda: 128,
            )
            setup.model_shards = lambda definition, quant, models=setup.MODELS: models[
                quant
            ].get("shards", definition["shards"])
            setup.kv_streaming_wanted = (
                lambda quant, _context, _kv, ram, models=setup.MODELS: ram
                >= models[quant]["ram_gb"] + 4
                and ram >= models[quant]["arena_gb"] + 16
            )
            with self.subTest(model=model), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                request = {
                    "selection": selection,
                    "backend": "rocm",
                    "context": 65536,
                    "parallel": 1,
                    "drafting": "off",
                    "paths": {
                        "main": str(root / "model.gguf"),
                        "shard_2": str(root / "model-2.gguf"),
                    },
                    "output": temp,
                    "cache": str(root / "pack"),
                    "executable": str(root / "strata"),
                    "name": name,
                    "args": [],
                    "config": str(root / "config.json"),
                }
                with patch.object(bridge, "run_tool") as run, patch.object(
                    bridge, "ple_shard", return_value=root / "model.gguf"
                ) as ple, patch.dict(
                    sys.modules,
                    {
                        "strata_control": SimpleNamespace(
                            drafting=SimpleNamespace(
                                hardware_for=lambda _: ("hip", ["gfx1201"]),
                                choice_of=lambda *_, **__: "off",
                                blocked_by=lambda *_, **__: False,
                            ),
                            drafting_fetch=SimpleNamespace(),
                        )
                    },
                ):
                    bridge.prepare(setup, root, request)
                    config = json.loads(
                        Path(request["config"]).read_text(encoding="utf-8")
                    )
                    self.assertEqual(
                        config["model_name"],
                        f"qwen3.8-flash-next-{family}-{model.lower()}",
                    )
                    self.assertEqual(config["aliases"], [name])
                    self.assertIn("--kv-resident", config["args"])
                    self.assertNotIn("--mtp", config["args"])
                    self.assertEqual(run.call_args.args[1], "tools/iq_pack.py")
                    self.assertEqual(
                        len(ple.call_args.args[1]), 1 if family == "gyro" else 2
                    )
                    del setup.MODELS[model]
                    del request["selection"]["preparation"]
                    with self.assertRaisesRegex(
                        ValueError, "No Strata preparation sizing"
                    ):
                        bridge.prepare(setup, root, request)

    def test_shape_preparation(self):
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={},
            hy4_tokenizer_dir=Mock(side_effect=lambda _, out, __: out),
        )
        tokenizer = SimpleNamespace(convert_files=Mock())
        with tempfile.TemporaryDirectory() as temp, patch.dict(
            sys.modules, {"inkling_tokenizer": tokenizer}
        ):
            root = Path(temp)
            for family, arch, model_format in (
                ("hy4", "hy4flash", "ready"),
                ("inkling", "inkling2_loop", "ready"),
                ("inkling", "inkling2_loop", "gguf"),
            ):
                with self.subTest(family=family, model_format=model_format):
                    request = {
                        "selection": {
                            "family": family,
                            "model": (
                                "UD-Q4_K_XL" if model_format == "gguf" else "SQ-10"
                            ),
                            "format": model_format,
                            "backends": ["rocm"],
                        },
                        "backend": "rocm",
                        "context": 32768,
                        "parallel": 1 if family == "hy4" else 64,
                        "drafting": "off",
                        "paths": {
                            key: str(root / key)
                            for key in (
                                "main",
                                "engram",
                                "vision",
                                "tokenizer",
                                "chat_template",
                                "dflash2",
                            )
                        },
                        "output": temp,
                        "cache": str(root / family),
                        "executable": str(root / f"strata-{family}"),
                        "name": "model",
                        "args": ["--chunk", "512"],
                        "config": str(root / "config.json"),
                    }
                    bridge.prepare(setup, root, request)
                    cfg = json.loads(Path(request["config"]).read_text())
                    self.assertEqual(cfg["arch"], arch)
                    self.assertEqual(cfg["parallel"], request["parallel"])
                    self.assertEqual(cfg["drafting"], "off")
                    self.assertIn("--vision", cfg["args"])
                    self.assertNotIn("--mtp", cfg["args"])
                    self.assertNotIn("--spec", cfg["args"])
                    self.assertNotIn("--dspark", cfg["args"])
                    if family == "inkling":
                        self.assertEqual(
                            cfg["env"]["STRATA_INK_DFLASH2"],
                            request["paths"]["dflash2"],
                        )
                    self.assertNotIn("--expert-profile", cfg["args"])
                    self.assertEqual("--engram" in cfg["args"], family == "hy4")
                    self.assertEqual(
                        cfg["args"][cfg["args"].index("--draft") + 1], "off"
                    )
                    request["drafting"] = "auto"
                    request["offline"] = False
                    with patch.object(bridge, "prepare_inkling_drafting") as probe:
                        bridge.prepare(setup, root, request)
                    self.assertEqual(probe.call_count, int(family == "inkling"))
                    if family == "inkling":
                        self.assertEqual(
                            probe.call_args.args[0]["user_args"], ["--chunk", "512"]
                        )
                        self.assertEqual(
                            probe.call_args.args[1:], (root / family, False)
                        )
                    cfg = json.loads(Path(request["config"]).read_text())
                    self.assertNotIn("--draft", cfg["args"])
                    self.assertNotIn("--dspark", cfg["args"])
            self.assertEqual(tokenizer.convert_files.call_count, 4)
            self.assertEqual(setup.hy4_tokenizer_dir.call_count, 2)

    def test_inkling_drafting_probe_cache(self):
        def measure(cfg, *_args, **_kwargs):
            cfg["drafting_probe"] = {"key": cfg["args"][-1], "decision": "on"}

        probe = SimpleNamespace(
            probe_run_config=Mock(side_effect=measure),
            note=lambda _: "Drafting measurement complete",
        )
        kind = SimpleNamespace(
            needs_drafting_probe=lambda cfg: cfg.get("drafting_probe", {}).get("key")
            != cfg["args"][-1],
            engine_args=lambda cfg, *_args, **_kwargs: cfg["args"],
        )
        env = Mock(return_value={"HF_HUB_OFFLINE": "1"})
        atomic = SimpleNamespace(
            write_text=lambda path, text: path.write_text(text, encoding="utf-8")
        )
        with tempfile.TemporaryDirectory() as temp, patch.dict(
            sys.modules,
            {
                "serve": SimpleNamespace(inkling_kind=kind),
                "serve.server": SimpleNamespace(child_env=env),
                "strata_control": SimpleNamespace(atomic=atomic, inkling_probe=probe),
            },
        ):
            cache = Path(temp)
            for context, calls in (("32768", 1), ("32768", 1), ("65536", 2)):
                cfg = {"exe": "engine", "cwd": temp, "args": ["--max-context", context]}
                bridge.prepare_inkling_drafting(cfg, cache, True)
                self.assertEqual(probe.probe_run_config.call_count, calls)
                self.assertEqual(cfg["drafting_probe"]["key"], context)
                self.assertEqual(
                    json.loads((cache / "drafting.json").read_text()),
                    cfg["drafting_probe"],
                )
            self.assertTrue(env.call_args.kwargs["offline"])
            self.assertEqual(
                probe.probe_run_config.call_args.kwargs["env"],
                {"HF_HUB_OFFLINE": "1"},
            )

    def test_ling32_join_keeps_parts_and_reuses_current_join(self):
        setup = SimpleNamespace(
            FAMILIES={},
            OWN_PATH_FAMILIES={},
            ling32_tokenizer_dir=lambda _model, out, _engine: out,
        )
        ling32_family = SimpleNamespace(join_parts=Mock())
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            main, shard = root / "part-aa", root / "part-ab"
            main.write_bytes(b"main")
            shard.write_bytes(b"shard")
            joined = root / "cache" / "Ling-3.2-Air-SQ-96.strata"
            ling32_family.join_parts.side_effect = lambda parts, dst, **kwargs: Path(
                dst
            ).write_bytes(b"".join(Path(part).read_bytes() for part in parts))
            request = {
                "selection": {
                    "family": "ling32",
                    "model": "SQ-96",
                    "backends": ["rocm"],
                },
                "backend": "rocm",
                "context": 32768,
                "parallel": 1,
                "drafting": "off",
                "paths": {"main": str(main), "shard_2": str(shard)},
                "output": str(root),
                "cache": str(root / "cache"),
                "executable": str(root / "strata-ling32"),
                "name": "Ling-3.2-Air",
                "args": [],
                "config": str(root / "config.json"),
            }
            with patch.dict(
                sys.modules,
                {"strata_control": SimpleNamespace(ling32_family=ling32_family)},
            ):
                bridge.prepare(setup, root, request)
                ling32_family.join_parts.assert_called_once()
                self.assertTrue(ling32_family.join_parts.call_args.kwargs["keep_parts"])
                self.assertTrue(main.is_file())
                self.assertTrue(shard.is_file())

                bridge.prepare(setup, root, request)
                self.assertEqual(ling32_family.join_parts.call_count, 1)

                replacement = root / "replacement"
                replacement.write_bytes(b"other")
                os.utime(
                    replacement,
                    ns=(shard.stat().st_atime_ns, shard.stat().st_mtime_ns),
                )
                request["paths"]["shard_2"] = str(replacement)
                bridge.prepare(setup, root, request)
                self.assertEqual(ling32_family.join_parts.call_count, 2)

                shard.write_bytes(b"newer")
                request["paths"]["shard_2"] = str(shard)
                os.utime(
                    shard,
                    ns=(
                        shard.stat().st_atime_ns + 1_000_000_000,
                        shard.stat().st_mtime_ns + 1_000_000_000,
                    ),
                )
                bridge.prepare(setup, root, request)
                self.assertEqual(ling32_family.join_parts.call_count, 3)

    def test_dflash2_rejected_on_hip_before_cache_preparation(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            cache = root / "cache"
            request = {
                "selection": {
                    "family": "qwen",
                    "model": "model",
                    "backends": ["rocm"],
                },
                "backend": "rocm",
                "context": 32768,
                "drafting": "dflash2",
                "cache": str(cache),
            }
            setup = SimpleNamespace(FAMILIES={"qwen": {}}, OWN_PATH_FAMILIES={})
            with patch.object(bridge, "prepare_mtp") as mtp:
                with self.assertRaisesRegex(
                    ValueError, "DFlash2 is not supported on HIP"
                ):
                    bridge.prepare(setup, root, request)
                mtp.assert_not_called()
            self.assertFalse(cache.exists())

    def test_dflash_preparation_and_offline_reuse(self):
        drafting = SimpleNamespace(
            hardware_for=lambda _: ("cuda", ["sm_89"]),
            choice_of=lambda *_, **__: "dflash2",
            blocked_by=Mock(return_value=False),
            data_dir_of=lambda _: Path("cache"),
            drafter_ready=Mock(return_value=True),
            provide_vocab=Mock(return_value=Path("draft_vocab.bin")),
        )
        fetch = SimpleNamespace(ensure_for=Mock(return_value=Path("draft.pack")))
        with patch.dict(
            sys.modules,
            {
                "strata_control": SimpleNamespace(
                    drafting=drafting, drafting_fetch=fetch
                )
            },
        ), patch.object(bridge, "prepare_mtp") as mtp:
            request = {
                "parallel": 1,
                "drafting": "auto",
                "offline": False,
                "version": "v0.2.26",
            }
            cfg = {"backend": "cuda", "model_name": "qwen3.8-flash-next-iq3_s"}
            args = ["--pack", "cache/packs/model"]
            extra = bridge.prepare_drafting(
                None, None, request, cfg, args, ["--spec", "6"], "qwen"
            )
            fetch.ensure_for.assert_called_once()
            self.assertEqual(
                fetch.ensure_for.call_args.kwargs["feed"],
                "https://github.com/Niko1221/Strata/releases/download/v0.2.26/strata-feed.json",
            )
            mtp.assert_not_called()
            self.assertNotIn("--mtp", args)
            self.assertEqual(extra, ["--spec", "6"])
            request["offline"] = True
            fetch.ensure_for.reset_mock()
            bridge.prepare_drafting(None, None, request, cfg, args, [], "qwen")
            fetch.ensure_for.assert_not_called()
            drafting.drafter_ready.return_value = False
            with self.assertRaisesRegex(RuntimeError, "offline"):
                bridge.prepare_drafting(None, None, request, cfg, args, [], "qwen")
            request["offline"] = False
            fetch.ensure_for.return_value = None
            with self.assertRaisesRegex(RuntimeError, "could not be downloaded"):
                bridge.prepare_drafting(None, None, request, cfg, args, [], "qwen")

    def test_metal_mtp_preparation_and_offline_reuse(self):
        setup = SimpleNamespace(
            fetch_mtp=Mock(return_value=True),
            refresh_draft_vocab=lambda runtime: (
                runtime / "draft_vocab.bin"
            ).write_bytes(b"vocab"),
        )
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            cache = root / "mtp"

            def pack(_, tool, *args):
                self.assertEqual(tool, "tools/mtp_pack.py")
                Path(args[args.index("--out") + 1]).write_bytes(b"GGUF")

            with patch.object(bridge, "run_tool", side_effect=pack) as run:
                runtime = bridge.prepare_mtp(setup, root, cache, metal=True)
                run.assert_called_once()
                bridge.prepare_mtp(setup, root, cache, offline=True, metal=True)
                run.assert_called_once()
                setup.fetch_mtp.assert_called_once()
                self.assertEqual(runtime, cache / "rt")
                (cache / "mtp-q2_0.gguf").unlink()
                with self.assertRaisesRegex(RuntimeError, "offline"):
                    bridge.prepare_mtp(setup, root, cache, offline=True, metal=True)
                setup.fetch_mtp.return_value = False
                with self.assertRaisesRegex(RuntimeError, "could not be downloaded"):
                    bridge.prepare_mtp(setup, root, cache, metal=True)

    def test_catalog(self):
        registry = json.loads(
            (ROOT / "src" / "cpp" / "resources" / "server_models.json").read_text()
        )
        models = [row for row in registry.values() if row.get("recipe") == "strata"]
        self.assertTrue(models)
        for row in models:
            sources = row.get("checkpoints", {"main": row.get("checkpoint")})
            revisions = row["strata"].get("revisions")
            if revisions is not None:
                self.assertEqual(set(sources), set(revisions))
            else:
                self.assertEqual(len(row["strata"]["revision"]), 40)


if __name__ == "__main__":
    unittest.main()
