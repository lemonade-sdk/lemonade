"""Exercise the conformance CLI and health identity with a private fake engine."""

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
        assert main_model.with_suffix(".observations.jsonl").exists()
        log = Path(report["log"]).read_text(errors="replace")
        assert "watchdog disabled" in log, log
        assert os.path.isfile(report["log"])
        print(
            "Observed exact definition and backend, lifecycle, chat, eviction and disabled watchdog"
        )


if __name__ == "__main__":
    main(sys.argv[1])
