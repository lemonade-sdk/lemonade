import importlib.util
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
_SPEC = importlib.util.spec_from_file_location(
    "gen_universe", REPO_ROOT / "docs" / "tools" / "gen_universe.py"
)
gen_universe = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(gen_universe)

REFERENCE = """\
<!-- BEGIN GENERATED: backends-overview -->
| Recipe | Name | Selectable backend | Uses ctx_size | Backends |
|--------|------|--------------------|---------------|----------|
| `alpha` | Alpha Engine | yes | yes | cpu, rocm |
<!-- END GENERATED: backends-overview -->

<!-- BEGIN GENERATED: backends-matrix -->
| Recipe | Backend | Tier | Format | OS | Device families |
|--------|---------|------|--------|----|-----------------|
| `alpha` | rocm | guest | container | linux | amd_gpu (gfx1151, gfx120X); cpu (x86_64) |
| `alpha` | cpu | core | native | linux, windows | cpu |
<!-- END GENERATED: backends-matrix -->
"""
DESCRIPTORS = {
    "alpha": {"modes": ["chat"], "slot_policy": "Standard"},
    "beta": {"modes": ["tts"], "slot_policy": "Unmetered"},
}


def universe(**overrides):
    data = {
        "groups": [
            {"id": "engines", "labels": ["area::engines"]},
            {"id": "clients"},
        ],
        "nodes": [
            {
                "id": "alpha",
                "g": "engines",
                "recipe": "alpha",
                "labels": ["engine::alpha"],
            },
            {
                "id": "beta",
                "g": "engines",
                "labels": ["engine::beta"],
                "links": ["alpha"],
            },
            {"id": "cli", "g": "clients", "labels": ["area::cli"]},
        ],
        "flows": [["clients", "engines"]],
        "tours": [{"id": "t", "steps": [{"node": "cli"}]}],
        "layers": [{"groups": ["clients", "engines"]}],
        "releaseNodes": [{"id": "r-main"}, {"id": "r-users"}],
        "releaseEdges": [{"from": "r-main", "to": "r-users"}],
    }
    data.update(overrides)
    return data


def issue(number, *labels, pull_request=False):
    item = {
        "number": number,
        "title": f"Issue {number}",
        "labels": [{"name": name} for name in labels],
        "created_at": "2026-01-01T00:00:00Z",
        "comments": 0,
    }
    if pull_request:
        item["pull_request"] = {"url": "x"}
    return item


class BackendsTests(unittest.TestCase):
    def setUp(self):
        self.backends = gen_universe.build_backends(REFERENCE, DESCRIPTORS)

    def test_support_rows_come_from_the_reference_matrix(self):
        alpha = self.backends["alpha"]
        self.assertEqual(alpha["name"], "Alpha Engine")
        self.assertTrue(alpha["uses_ctx_size"])
        self.assertEqual(
            alpha["support"][0],
            {
                "backend": "rocm",
                "tier": "guest",
                "format": "container",
                "os": ["linux"],
                "devices": [
                    {"device": "amd_gpu", "families": ["gfx1151", "gfx120X"]},
                    {"device": "cpu", "families": ["x86_64"]},
                ],
            },
        )
        self.assertEqual(alpha["support"][1]["os"], ["linux", "windows"])

    def test_a_descriptor_without_support_rows_is_still_listed(self):
        self.assertEqual(
            self.backends["beta"],
            {
                "name": "beta",
                "modes": ["tts"],
                "slot_policy": "Unmetered",
                "uses_ctx_size": False,
                "support": [],
            },
        )

    def test_a_reference_recipe_without_a_descriptor_is_an_error(self):
        with self.assertRaises(SystemExit):
            gen_universe.build_backends(REFERENCE, {"beta": DESCRIPTORS["beta"]})

    def test_rendered_file_round_trips(self):
        rendered = gen_universe.render_backends_js(self.backends)
        self.assertEqual(
            gen_universe.json_after_assignment(rendered, "UNIVERSE_BACKENDS"),
            self.backends,
        )


class ValidationTests(unittest.TestCase):
    def setUp(self):
        self.backends = gen_universe.build_backends(REFERENCE, DESCRIPTORS)

    def errors(self, data):
        return gen_universe.validate_universe(data, self.backends)

    def test_consistent_data_has_no_errors(self):
        self.assertEqual(self.errors(universe()), [])

    def test_broken_references_are_reported(self):
        data = universe()
        data["nodes"][1]["links"] = ["nowhere"]
        data["nodes"][0]["recipe"] = "gamma"
        data["nodes"][2]["files"] = ["no/such/file.cpp"]
        data["tours"][0]["steps"][0]["node"] = "ghost"
        errors = "\n".join(self.errors(data))
        for expected in ("'nowhere'", "'gamma'", "no/such/file.cpp", "'ghost'"):
            self.assertIn(expected, errors)

    def test_an_unknown_backend_of_a_known_recipe_is_reported(self):
        data = universe()
        data["nodes"][0]["backend"] = "vulkan"
        self.assertIn("no backend 'vulkan'", "\n".join(self.errors(data)))

    def test_duplicate_ids_and_unplaced_groups_are_reported(self):
        data = universe(layers=[{"groups": ["clients"]}])
        data["nodes"].append({"id": "cli", "g": "clients"})
        errors = "\n".join(self.errors(data))
        self.assertIn("duplicate node id 'cli'", errors)
        self.assertIn("group 'engines' is not placed", errors)


class IssueSnapshotTests(unittest.TestCase):
    def snapshot(self, items):
        return gen_universe.build_issue_snapshot(
            universe(),
            gen_universe.issues_from_api(items),
            "o/r",
            "2026-01-01T00:00:00Z",
        )

    def test_pull_requests_are_not_issues(self):
        snap = self.snapshot(
            [issue(1, "engine::alpha"), issue(2, "engine::alpha", pull_request=True)]
        )
        self.assertEqual(snap["open_issues"], 1)
        self.assertEqual(snap["nodes"]["alpha"], [1])

    def test_a_planet_counts_each_issue_once(self):
        snap = self.snapshot(
            [
                issue(1, "engine::alpha", "engine::beta"),
                issue(2, "area::engines"),
                issue(3, "engine::beta", "area::engines"),
            ]
        )
        self.assertEqual(snap["nodes"], {"alpha": [1], "beta": [1, 3], "cli": []})
        self.assertEqual(snap["groups"]["engines"], [1, 2, 3])
        self.assertEqual(snap["groups"]["clients"], [])

    def test_issues_without_a_tracked_label_are_unmapped(self):
        snap = self.snapshot([issue(1, "area::cli"), issue(2, "bug"), issue(3)])
        self.assertEqual(snap["unmapped"], [2, 3])
        self.assertEqual(snap["groups"]["clients"], [1])

    def test_priority_and_bug_flags(self):
        snap = self.snapshot(
            [issue(1, "priority::🔥hot", "bug"), issue(2, "priority::😎warm"), issue(3)]
        )
        self.assertEqual(snap["issues"]["1"]["priority"], "hot")
        self.assertTrue(snap["issues"]["1"]["bug"])
        self.assertEqual(snap["issues"]["2"]["priority"], "warm")
        self.assertEqual(snap["issues"]["3"]["priority"], "")


class CommittedDataTests(unittest.TestCase):
    def setUp(self):
        self.backends = gen_universe.build_backends(
            gen_universe.BACKENDS_REFERENCE.read_text(encoding="utf-8"),
            gen_universe.parse_descriptors(),
        )

    def test_universe_data_is_consistent(self):
        self.assertEqual(
            gen_universe.validate_universe(gen_universe.load_universe(), self.backends),
            [],
        )

    def test_backends_file_is_current(self):
        self.assertEqual(
            gen_universe.UNIVERSE_BACKENDS.read_text(encoding="utf-8"),
            gen_universe.render_backends_js(self.backends),
            "Run: python docs/tools/gen_universe.py",
        )

    def test_every_descriptor_is_parsed(self):
        headers = [
            h
            for h in gen_universe.DESCRIPTOR_DIR.glob("*/*.h")
            if h.stem == h.parent.name
        ]
        self.assertEqual(len(gen_universe.parse_descriptors()), len(headers))


NOW = datetime(2026, 12, 9, 12, 0, tzinfo=timezone.utc)
CI_RULES = {
    "jobRules": [
        {"workflow": "^Pipeline", "job": r"^Test (\w+)", "node": "$1"},
        {"workflow": "^Pipeline", "node": "cli"},
        {"workflow": "^Nightly", "node": "beta"},
    ],
    "runnerRules": [
        {"match": "^ephemeral-", "node": "cli"},
        {"match": "halo", "node": "alpha"},
    ],
}


def ago(**delta):
    return (NOW - timedelta(**delta)).strftime("%Y-%m-%dT%H:%M:%SZ")


def run(run_id, name="Pipeline", event="merge_group", conclusion="success", **extra):
    out = {
        "id": run_id,
        "name": name,
        "event": event,
        "status": "completed",
        "conclusion": conclusion,
        "run_attempt": 1,
        "html_url": f"https://github.com/o/r/actions/runs/{run_id}",
        # A higher id is a newer run.
        "created_at": ago(hours=100 - run_id),
    }
    out.update(extra)
    return out


def job(name, conclusion="success", **extra):
    out = {
        "name": name,
        "status": "completed",
        "conclusion": conclusion,
        "runner_name": "GitHub Actions 1",
        "labels": ["ubuntu-latest"],
        "created_at": ago(hours=3),
        "completed_at": ago(hours=2),
        "html_url": f"https://github.com/o/r/actions/runs/1/job/{name}",
    }
    out.update(extra)
    return out


def ci_snapshot(**raw):
    return gen_universe.build_ci_snapshot(universe(ci=CI_RULES), raw, "o/r", NOW)


class CiRuleTests(unittest.TestCase):
    NODES = {"alpha", "beta", "cli"}

    def node(self, workflow, job_name):
        return gen_universe.node_for_job(
            CI_RULES["jobRules"], workflow, job_name, self.NODES
        )

    def test_a_job_pattern_can_name_its_moon(self):
        self.assertEqual(self.node("Pipeline", "Test alpha"), "alpha")

    def test_a_captured_name_that_is_not_a_moon_falls_through(self):
        self.assertEqual(self.node("Pipeline", "Test gamma"), "cli")

    def test_a_workflow_without_job_rules_maps_as_a_whole(self):
        self.assertEqual(self.node("Nightly Perf", "anything"), "beta")
        self.assertEqual(self.node("Nightly Perf", None), "beta")
        self.assertEqual(self.node("Pipeline", None), "cli")

    def test_an_unmatched_workflow_has_no_moon(self):
        self.assertIsNone(self.node("Something Else", "job"))

    def test_validation_reports_unmapped_workflows_and_unknown_moons(self):
        data = universe(ci={"jobRules": [{"workflow": "^Pipeline", "node": "ghost"}]})
        errors = "\n".join(
            gen_universe.validate_ci_rules(data, ["Pipeline", "Brand New Workflow"])
        )
        self.assertIn("unknown node 'ghost'", errors)
        self.assertIn("workflow 'Brand New Workflow' matches no", errors)
        self.assertNotIn("workflow 'Pipeline'", errors)


class CiSnapshotTests(unittest.TestCase):
    def test_job_states(self):
        snap = ci_snapshot(
            runs=[
                run(1, conclusion="failure"),
                run(2, conclusion="failure"),
                run(3, conclusion="failure"),
                run(4),
                run(5, conclusion="failure"),
            ],
            jobs={
                "1": [job("Test beta", "failure"), job("Test cli", "failure")],
                "2": [job("Test beta", "failure")],
                "3": [job("Test beta", "failure")],
                "5": [job("Test alpha", "failure"), job("Test beta")],
            },
        )
        states = {
            j["job"]: (j["state"], j["failures"], j["runs"]) for j in snap["jobs"]
        }
        self.assertEqual(states["Test alpha"], ("failing", 1, 5))
        self.assertEqual(states["Test beta"], ("recurring", 3, 5))
        self.assertEqual(states["Test cli"], ("flaky", 1, 5))
        self.assertEqual(
            [j["job"] for j in snap["jobs"]], ["Test alpha", "Test beta", "Test cli"]
        )
        self.assertEqual(snap["nodes"]["alpha"]["state"], "failing")
        self.assertEqual(snap["nodes"]["beta"]["state"], "recurring")
        self.assertEqual(snap["nodes"]["cli"]["jobs"], [2])

    def test_a_retried_success_is_flaky(self):
        snap = ci_snapshot(
            runs=[run(1, run_attempt=2)],
            first_attempt_jobs={"1": [job("Test alpha", "failure"), job("Test beta")]},
        )
        self.assertEqual(
            [(j["job"], j["state"], j["failures"], j["retried"]) for j in snap["jobs"]],
            [("Test alpha", "flaky", 0, 1)],
        )

    def test_passing_checks_are_counted_per_moon(self):
        snap = ci_snapshot(
            runs=[run(1), run(2, name="Nightly Perf", event="schedule")],
            jobs={"1": [job("Test alpha"), job("Test beta"), job("Build", "skipped")]},
        )
        self.assertEqual(snap["jobs"], [])
        self.assertEqual(
            snap["nodes"]["alpha"], {"checks": 1, "state": "passing", "jobs": []}
        )
        # Test beta, plus the Nightly Perf workflow as a whole.
        self.assertEqual(snap["nodes"]["beta"]["checks"], 2)
        self.assertEqual(snap["workflows"]["Nightly Perf"]["node"], "beta")

    def test_a_failed_run_without_job_details_still_shows(self):
        snap = ci_snapshot(
            runs=[run(1, name="Nightly Perf", event="schedule", conclusion="failure")]
        )
        self.assertEqual(
            [(j["job"], j["node"], j["state"]) for j in snap["jobs"]],
            [("(whole workflow)", "beta", "failing")],
        )

    def test_queue_status(self):
        entry = {
            "position": 1,
            "state": "AWAITING_CHECKS",
            "enqueuedAt": ago(minutes=30),
            "pullRequest": {"number": 7, "title": "A change"},
        }
        self.assertEqual(ci_snapshot()["queue"]["status"], "empty")
        self.assertEqual(ci_snapshot(queue=[entry])["queue"]["status"], "moving")
        slow = dict(entry, enqueuedAt=ago(hours=3))
        self.assertEqual(ci_snapshot(queue=[slow])["queue"]["status"], "slow")
        old = dict(entry, enqueuedAt=ago(hours=7))
        blocked = ci_snapshot(queue=[old])["queue"]
        self.assertEqual(blocked["status"], "blocked")
        self.assertIn("waited 7 h", blocked["reasons"][0])
        self.assertEqual(blocked["entries"][0]["pr"], 7)

    def test_two_failed_queue_runs_in_a_row_block_the_queue(self):
        entry = {
            "position": 1,
            "state": "QUEUED",
            "enqueuedAt": ago(minutes=5),
            "pullRequest": {"number": 7, "title": "A change"},
        }
        streak = [run(1), run(2, conclusion="failure"), run(3, conclusion="failure")]
        queue = ci_snapshot(runs=streak, queue=[entry])["queue"]
        self.assertEqual(queue["status"], "blocked")
        self.assertIn(
            "Pipeline failed in its last 2 merge-queue runs", queue["reasons"]
        )
        recovered = streak + [run(4)]
        self.assertEqual(
            ci_snapshot(runs=recovered, queue=[entry])["queue"]["status"], "moving"
        )

    def test_a_job_waiting_on_a_lab_machine_blocks_the_queue(self):
        entry = {
            "position": 1,
            "state": "AWAITING_CHECKS",
            "enqueuedAt": ago(minutes=95),
            "pullRequest": {"number": 7, "title": "A change"},
        }
        active = run(9, status="in_progress", conclusion=None)
        queued = dict(
            status="queued", conclusion=None, runner_name=None, completed_at=None
        )
        snap = ci_snapshot(
            runs=[active],
            queue=[entry],
            jobs={
                "9": [
                    job(
                        "Test alpha",
                        labels=["self-hosted", "rocm"],
                        created_at=ago(minutes=90),
                        **queued,
                    ),
                    job(
                        "Test beta",
                        labels=["ubuntu-latest"],
                        created_at=ago(minutes=90),
                        **queued,
                    ),
                    job(
                        "Test cli",
                        labels=["self-hosted"],
                        created_at=ago(minutes=5),
                        **queued,
                    ),
                ]
            },
        )
        self.assertEqual(
            [(w["job"], w["minutes"], w["node"]) for w in snap["waiting"]],
            [("Test alpha", 90, "alpha")],
        )
        self.assertEqual(snap["queue"]["status"], "blocked")
        self.assertIn(
            "Test alpha has waited 90 min for a runner (self-hosted, rocm)",
            snap["queue"]["reasons"],
        )

    def test_runner_state_comes_from_job_activity(self):
        def on(runner, **when):
            return job("Test alpha", runner_name=runner, completed_at=ago(**when))

        snap = ci_snapshot(
            runs=[run(1), run(2, status="in_progress", conclusion=None)],
            jobs={
                "1": [
                    on("lab-halo-1", hours=2),
                    on("lab-halo-1", hours=30),
                    on("lab-halo-2", hours=40),
                    on("ephemeral-a", hours=1),
                ],
                "2": [
                    job(
                        "Test beta",
                        runner_name="lab-halo-3",
                        status="in_progress",
                        conclusion=None,
                        completed_at=None,
                        started_at=ago(minutes=4),
                    )
                ],
            },
            heartbeat_jobs=[on("lab-halo-4", hours=200)],
            runners=["lab-halo-1", "lab-halo-2", "lab-halo-4", "lab-never-seen"],
        )
        states = {r["name"]: r["state"] for r in snap["runners"]}
        self.assertEqual(
            states,
            {
                "lab-halo-1": "active",
                "lab-halo-2": "quiet",
                "lab-halo-4": "stale",
                "lab-never-seen": "stale",
                "lab-halo-3": "busy",
            },
        )
        by_name = {r["name"]: r for r in snap["runners"]}
        self.assertEqual(by_name["lab-halo-1"]["last_active"], ago(hours=2))
        self.assertEqual(by_name["lab-halo-1"]["node"], "alpha")
        self.assertIsNone(by_name["lab-never-seen"]["node"])
        self.assertNotIn("GitHub Actions 1", states)
        self.assertEqual(snap["ephemeral"], {"node": "cli", "busy": 0, "recent": 1})

    def test_fetch_errors_are_passed_through(self):
        self.assertEqual(
            ci_snapshot(errors=["merge queue: 403"])["errors"], ["merge queue: 403"]
        )


if __name__ == "__main__":
    unittest.main()
