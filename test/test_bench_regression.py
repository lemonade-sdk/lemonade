from copy import deepcopy
import os
import runpy
import tempfile
from pathlib import Path

runner = runpy.run_path(
    str(
        Path(__file__).resolve().parents[1]
        / ".github/scripts/validate_backend_bench.py"
    )
)
annotate_pp = runner["annotate_pp"]
check_regression = runner["check_regression"]
check_regression_detail = runner["check_regression_detail"]
find_previous_results = runner["find_previous_results"]
prefill_tps_mean = runner["prefill_tps_mean"]
update_leaderboard = runner["update_leaderboard"]


def result(version, tps, ttft, *, context=4096, output_tokens=None):
    scenario = {"name": "chat"}
    if tps is not None:
        scenario["tps"] = tps
    if ttft is not None:
        scenario["ttft_ms"] = ttft
    if output_tokens is not None:
        scenario["output_tokens"] = output_tokens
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


def main():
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

    ttft_only = result(2, None, ttft)
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), ttft_only, "fork", "model"
    )
    assert alerts == [], alerts
    assert [(u["metric"], u["reason"]) for u in unavailable] == [
        ("tps", "no comparable baseline measurement")
    ], unavailable
    older_ok = result(2, backend, ttft)
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), ttft_only, "fork", "model", [older_ok]
    )
    assert {a["metric"] for a in alerts} == {"tps"}, alerts
    assert unavailable == [], unavailable

    alerts, unavailable = check_regression_detail(
        result(2, None, slow_ttft), previous, "fork", "model"
    )
    assert {a["metric"] for a in alerts} == {"ttft_ms"}, alerts
    assert [(u["metric"], u["reason"]) for u in unavailable] == [
        ("tps", "current measurement missing")
    ], unavailable

    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft),
        result(2, backend, ttft, context=32768),
        "fork",
        "model",
        [previous],
    )
    assert {a["metric"] for a in alerts} == {"tps"}, alerts
    assert unavailable == [], unavailable

    prefix_tps = {"method": "backend", "mean": 1000000.0}
    prefixed = result(2, prefix_tps, ttft, output_tokens=1)
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), prefixed, "fork", "model"
    )
    assert alerts == [], alerts
    assert [(u["metric"], u["reason"]) for u in unavailable] == [
        ("tps", "no comparable baseline measurement")
    ], unavailable
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), prefixed, "fork", "model", [previous]
    )
    assert {a["metric"] for a in alerts} == {"tps"}, alerts
    assert unavailable == [], unavailable

    mixed = result(
        2,
        {"method": "backend", "mean": 100.0, "max": 100.0, "samples": 2},
        ttft,
        output_tokens=1,
    )
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), mixed, "fork", "model"
    )
    assert {a["metric"] for a in alerts} == {"tps"}, alerts
    assert unavailable == [], unavailable

    contaminated = result(
        2,
        {"method": "backend", "mean": 333366.0, "max": 1000000.0},
        ttft,
        output_tokens=2,
    )
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), contaminated, "fork", "model"
    )
    assert alerts == [], alerts
    assert [(u["metric"], u["reason"]) for u in unavailable] == [
        ("tps", "no comparable baseline measurement")
    ], unavailable
    alerts, unavailable = check_regression_detail(
        result(2, slow_tps, ttft), contaminated, "fork", "model", [previous]
    )
    assert {a["metric"] for a in alerts} == {"tps"}, alerts
    assert unavailable == [], unavailable

    with tempfile.TemporaryDirectory() as tmp:
        model_dir = Path(tmp) / "fork" / "model"
        model_dir.mkdir(parents=True)
        older = model_dir / "run-20260101T000000Z.json"
        newer = model_dir / "run-20260102T000000Z.json"
        older.write_text("{}")
        newer.write_text("{}")
        # A restore step can rewrite mtimes; the filename timestamp decides.
        os.utime(older, (200, 200))
        os.utime(newer, (100, 100))
        assert find_previous_results(Path(tmp), "fork", "model", limit=1) == [newer]

    lb = {}
    fork = {"fork_id": "fork", "label": "F", "repo": "r"}
    update_leaderboard(lb, fork, "v1", "model", result(2, backend, ttft))
    update_leaderboard(lb, fork, "v2", "model", result(2, None, slow_ttft))
    entries = lb["model|chat"]
    assert len(entries) == 1 and entries[0]["fork_version"] == "v2", entries
    assert entries[0]["ranked"] is False and entries[0]["tps_mean"] is None, entries
    assert entries[0]["ttft_ms_mean"] == 200, entries
    update_leaderboard(lb, fork, "v3", "model", result(2, slow_tps, slow_ttft))
    entries = lb["model|chat"]
    assert [(e["fork_version"], e["ranked"]) for e in entries] == [
        ("v3", True)
    ], entries
    print("Benchmark regression comparison checks passed.")


if __name__ == "__main__":
    main()
