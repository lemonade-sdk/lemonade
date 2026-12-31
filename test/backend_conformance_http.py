"""Exercise the conformance CLI and health identity with a private fake engine."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

TEST = Path(__file__).resolve().parent
REPO = TEST.parent


def main(lemond):
    with tempfile.TemporaryDirectory(
        dir=Path.cwd(), prefix="conformance-http-"
    ) as directory:
        root = Path(directory)
        definition = json.loads((TEST / "fixtures" / "catalog-fourth.json").read_text())
        definition["launch"]["argv"][0]["args"].insert(
            0, str(TEST / "fake_catalog_engine.py")
        )
        source = root / "fourth.json"
        source.write_text(json.dumps(definition))
        config = root / "settings.json"
        config.write_text(json.dumps({"catalog_fourth": {"cpu_bin": sys.executable}}))
        main_model, other = root / "first.model", root / "second.model"
        main_model.write_text("first local model fixture")
        other.write_text("second local model fixture")
        command = [
            sys.executable,
            "-B",
            str(REPO / "tools" / "backend_conformance.py"),
            "--lemond",
            lemond,
            "--definition",
            str(source),
            "--engine-config",
            str(config),
            "--model",
            str(main_model),
            "--other",
            str(other),
            "--work-dir",
            str(root / "work"),
            "--require",
            "lifecycle",
            "--require",
            "inference",
            "--require",
            "eviction",
            "--json",
        ]
        result = subprocess.run(command, capture_output=True, text=True, timeout=100)
        report = json.loads(result.stdout)
        if result.returncode:
            logs = "\n".join(
                log.read_text(errors="replace")
                for log in (root / "work").glob("*/lemond.log")
            )
            raise AssertionError(f"{report}\n{result.stderr}\n{logs[-6000:]}")
        assert report["execution"]["backend"] == "cpu", report
        assert (
            report["definition"]["definition_hash"]
            == report["execution"]["definition_hash"]
        ), report
        assert (
            report["definition"]["execution_id"] == report["execution"]["execution_id"]
        ), report
        assert report["checks"]["telemetry"]["status"] == "not applicable", report
        assert report["checks"]["memory"]["status"] == "not applicable", report
        assert main_model.with_suffix(".observations.jsonl").exists()
        log = Path(report["log"]).read_text(errors="replace")
        assert "watchdog disabled" in log, log
        assert os.path.isfile(report["log"])

        telemetry_definition = dict(definition)
        telemetry_definition["id"] = "catalog-fourth-telemetry"
        telemetry_definition["recipe"] = "catalog-fourth-telemetry"
        telemetry_definition["telemetry"] = {
            "memory_path": "/memory",
            "json_path": "/stats",
        }
        telemetry_source = root / "fourth-telemetry.json"
        telemetry_source.write_text(json.dumps(telemetry_definition))
        expected_text = "fake batch=2 tag=initial"
        reference = {
            "prompt": "What is a lighthouse for?",
            "max_tokens": 16,
            "sha256": hashlib.sha256(expected_text.encode("utf-8")).hexdigest(),
        }
        telemetry_command = [
            sys.executable,
            "-B",
            str(REPO / "tools" / "backend_conformance.py"),
            "--lemond",
            lemond,
            "--definition",
            str(telemetry_source),
            "--engine-config",
            str(config),
            "--model",
            str(main_model),
            "--reference",
            json.dumps(reference),
            "--work-dir",
            str(root / "work-telemetry"),
            "--require",
            "lifecycle",
            "--require",
            "inference",
            "--require",
            "reference",
            "--require",
            "telemetry",
            "--require",
            "memory",
            "--json",
        ]
        telemetry_result = subprocess.run(
            telemetry_command, capture_output=True, text=True, timeout=100
        )
        telemetry_report = json.loads(telemetry_result.stdout)
        if telemetry_result.returncode:
            logs = "\n".join(
                p.read_text(errors="replace")
                for p in (root / "work-telemetry").glob("*/lemond.log")
            )
            raise AssertionError(
                f"{telemetry_report}\n{telemetry_result.stderr}\n{logs[-6000:]}"
            )
        assert (
            telemetry_report["checks"]["reference"]["status"] == "pass"
        ), telemetry_report
        assert (
            telemetry_report["checks"]["telemetry"]["status"] == "pass"
        ), telemetry_report
        assert (
            telemetry_report["checks"]["memory"]["status"] == "pass"
        ), telemetry_report
        print(
            "Observed exact definition and backend, lifecycle, chat, reference, eviction, telemetry, memory and disabled watchdog"
        )


if __name__ == "__main__":
    main(sys.argv[1])
