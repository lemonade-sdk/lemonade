import importlib.util
import unittest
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


if __name__ == "__main__":
    unittest.main()
