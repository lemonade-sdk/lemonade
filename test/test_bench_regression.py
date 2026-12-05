import runpy
from pathlib import Path

check_regression = runpy.run_path(
    str(
        Path(__file__).resolve().parents[1]
        / ".github/scripts/validate_backend_bench.py"
    )
)["check_regression"]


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


def main():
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
