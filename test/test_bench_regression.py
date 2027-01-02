from copy import deepcopy
import os
import runpy
from tempfile import TemporaryDirectory
from pathlib import Path

runner = runpy.run_path(
    str(
        Path(__file__).resolve().parents[1]
        / ".github/scripts/validate_backend_bench.py"
    )
)
annotate_pp = runner["annotate_pp"]
check_regression = runner["check_regression"]
find_previous_result = runner["find_previous_result"]
prefill_tps_mean = runner["prefill_tps_mean"]


def result(version, tps, ttft, *, context=4096):
    scenario = {"name": "chat"}
    if tps is not None:
        scenario["tps"] = tps
    if ttft is not None:
        scenario["ttft_ms"] = ttft
    model = {
        "model": "model",
        "results": [
            {
                "recipe": "llamacpp",
                "backend": "cpu",
                "ctx_size": context,
                "scenarios": [scenario],
            }
        ],
    }
    if version is not None:
        model["metrics_version"] = version
    return {"models": [model]}


def metrics(current, previous):
    return {
        alert["metric"]
        for alert in check_regression(current, previous, "fork", "model")
    }


def test_prefill_annotations():
    prefill = {"mean": 800, "min": 700, "samples": 2, "method": "backend"}
    scenario = {"input_tokens": 1000, "ttft_ms": {"min": 50}}
    v2 = {
        "metrics_version": 2,
        "results": [
            {
                "scenarios": [
                    {**scenario, "pp_tps": prefill},
                    scenario,
                    {**scenario, "pp_tps": None},
                ]
            }
        ],
    }
    expected = deepcopy(v2)
    legacy = {"results": [{"scenarios": [dict(scenario)]}]}
    annotate_pp({"models": [v2, legacy]})
    assert v2 == expected, v2
    assert [prefill_tps_mean(sc) for sc in v2["results"][0]["scenarios"]] == [
        800,
        None,
        None,
    ]
    assert legacy["results"][0]["scenarios"][0]["pp_tps"] == 20000, legacy
    annotate_pp(v2)
    assert v2 == expected


def test_previous_result():
    with TemporaryDirectory() as directory:
        root = Path(directory)
        current = root / "run-20270102T000000Z.json"
        assert find_previous_result(current) is None

        older = root / "run-20261231T235959Z.json"
        older.touch()
        assert find_previous_result(current) == older

        latest = root / "run-20270101T010000Z.json"
        latest.touch()
        os.utime(latest, (1, 1))
        assert find_previous_result(current) == latest

        current.touch()
        (root / "run-20270103T000000Z.json").touch()
        (root / "run-20270101T020000Z.ctx4096.json").touch()
        (root / "run-20270101T020000Z-regression.json").touch()
        assert find_previous_result(current) == latest


def main():
    test_previous_result()
    test_prefill_annotations()
    backend = {"method": "backend", "mean": 100}
    ttft = {"method": "backend_prefill", "mean": 100}
    slow_tps = {"method": "backend", "mean": 50}
    slow_ttft = {"method": "backend_prefill", "mean": 200}
    previous = result(2, backend, ttft)
    current = result(2, slow_tps, slow_ttft)
    assert metrics(current, previous) == {"tps", "ttft_ms"}
    assert metrics(current, result(1, backend, ttft)) == set()
    assert metrics(current, result(None, backend, ttft)) == set()
    assert metrics(current, result(2, backend, ttft, context=32768)) == set()

    for bad_tps in (
        None,
        {},
        {"method": "backend", "mean": 0},
        {"method": "backend", "mean": None},
        {"method": "mixed", "mean": 50},
        {"method": "client_arrival_estimate", "mean": 50},
        {"mean": 50},
    ):
        assert metrics(result(2, bad_tps, slow_ttft), previous) == {"ttft_ms"}
        assert metrics(current, result(2, bad_tps, ttft)) == {"ttft_ms"}
    assert metrics(
        result(2, slow_tps, {"method": "client_ttft", "mean": 200}), previous
    ) == {"tps"}
    assert metrics(
        result(2, {"method": "mixed", "mean": 50}, slow_ttft),
        result(2, {"method": "mixed", "mean": 100}, ttft),
    ) == {"ttft_ms"}
    assert metrics(current["models"][0], previous["models"][0]) == {"tps", "ttft_ms"}
    print("Benchmark regression comparison checks passed.")


if __name__ == "__main__":
    main()
