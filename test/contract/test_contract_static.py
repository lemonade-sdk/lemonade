"""Offline guard for the downstream API contract (no server needed).

Checks contract.json against the checked-in sources and against
contract-lock.json. Once a major is released, a locked field may not be removed
or retyped and a row may not be dropped; additions stay free.

Run:  python test/contract/test_contract_static.py
      python test/contract/test_contract_static.py --update   # refresh the lock
"""

import glob
import json
import os
import re
import subprocess
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from contract_lib import (  # noqa: E402
    CONTRACT_DIR,
    LOCK_PATH,
    REPO_ROOT,
    flatten_fields,
    load_consumers,
    load_contract,
    load_json,
    parse_path,
    parse_typespec,
    rows_by_id,
)

RESOURCES = os.path.join(REPO_ROOT, "src", "cpp", "resources")
SERVER_SRC = os.path.join(REPO_ROOT, "src", "cpp", "server")
ROUTES_SRC = os.path.join(SERVER_SRC, "routes")
ID_RE = re.compile(r"^C-\d{2}$")
LOCKED_LISTS = ("protected_labels", "flm_passthrough_labels", "stable_recipes")


def _route_specs():
    specs = set()
    for path in glob.glob(os.path.join(ROUTES_SRC, "**", "*.cpp"), recursive=True):
        with open(path, "r", encoding="utf-8", errors="ignore") as handle:
            text = handle.read()
        methods = re.search(r"s\.methods\s*=\s*\{([^}]*)\}", text)
        paths = re.search(r"s\.paths\s*=\s*\{((?:\"[^\"]*\"|[^\"{}])*)\}", text)
        if not methods or not paths:
            continue
        prefixes = re.search(r"s\.prefixes\s*=\s*Prefixes::(\w+)", text)
        prefix_set = prefixes.group(1) if prefixes else "Quad"
        for method in re.findall(r"\"([A-Z]+)\"", methods.group(1)):
            for route in re.findall(r"\"([^\"]*)\"", paths.group(1)):
                specs.add((method, route, prefix_set))
    return specs


def _source_text(root, extensions=(".cpp", ".h")):
    chunks = []
    for dirpath, _, filenames in os.walk(root):
        for name in filenames:
            if name.endswith(extensions):
                with open(
                    os.path.join(dirpath, name), "r", encoding="utf-8", errors="ignore"
                ) as handle:
                    chunks.append(handle.read())
    return "\n".join(chunks)


def _has_key_path(obj, dotted):
    for part in dotted.split("."):
        if not isinstance(obj, dict) or part not in obj:
            return False
        obj = obj[part]
    return True


def _test_method_ids():
    ids = set()
    for path in glob.glob(os.path.join(CONTRACT_DIR, "*.py")):
        with open(path, "r", encoding="utf-8") as handle:
            for match in re.finditer(r"def test_c(\d{2})_", handle.read()):
                ids.add(f"C-{match.group(1)}")
    return ids


def _lock_row(row):
    locked = {
        "control": row["control"],
        "status": row.get("status", "active"),
        "fields": flatten_fields(row),
    }
    lists = {key: sorted(row[key]) for key in LOCKED_LISTS if key in row}
    if lists:
        locked["lists"] = lists
    return locked


def build_lock(contract):
    return {
        "major": contract["major"],
        "released": False,
        "rows": {row["id"]: _lock_row(row) for row in contract["rows"]},
    }


def update_lock():
    contract = load_contract()
    new_lock = build_lock(contract)
    if os.path.exists(LOCK_PATH):
        old = load_json(LOCK_PATH)
        if old.get("released") and old.get("major") == contract["major"]:
            problems = lock_violations(old, contract)
            if problems:
                raise SystemExit(
                    "refusing to re-lock a released major with breaking changes:\n  "
                    + "\n  ".join(problems)
                )
        if old.get("major") == contract["major"]:
            new_lock["released"] = old.get("released", False)
    with open(LOCK_PATH, "w", encoding="utf-8") as handle:
        json.dump(new_lock, handle, indent=2, sort_keys=True)
        handle.write("\n")
    print(f"wrote {os.path.relpath(LOCK_PATH, REPO_ROOT)}")


def _base_lock():
    ref = os.environ.get("CONTRACT_BASE_REF")
    if not ref:
        return None

    def git(*args):
        return subprocess.run(
            ["git", *args], cwd=REPO_ROOT, capture_output=True, text=True, check=False
        )

    if git("rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}").returncode:
        raise RuntimeError(f"CONTRACT_BASE_REF {ref} is not a fetched commit")
    blob = f"{ref}:{os.path.relpath(LOCK_PATH, REPO_ROOT).replace(os.sep, '/')}"
    if git("cat-file", "-e", blob).returncode:
        return None
    return json.loads(git("show", blob).stdout)


def lock_violations(lock, contract):
    rows = rows_by_id(contract)
    problems = []
    for row_id, locked in lock["rows"].items():
        if row_id not in rows:
            problems.append(f"{row_id} was removed")
            continue
        current = flatten_fields(rows[row_id])
        if locked["control"] == "gated" and rows[row_id]["control"] != "gated":
            problems.append(f"{row_id} was downgraded from gated")
        if (
            locked["control"] == "gated"
            and locked.get("status", "active") == "active"
            and rows[row_id].get("status", "active") != "active"
        ):
            problems.append(f"{row_id} was moved from active to pending")
        for key, values in locked.get("lists", {}).items():
            for value in sorted(set(values) - set(rows[row_id].get(key, []))):
                problems.append(f"{row_id} {key} lost {value}")
        for field, typespec in locked["fields"].items():
            if field not in current:
                problems.append(f"{row_id} {field} was removed")
            elif current[field] != typespec:
                problems.append(
                    f"{row_id} {field} changed type {typespec} -> {current[field]}"
                )
    return problems


class ContractSpecTest(unittest.TestCase):
    def setUp(self):
        self.contract = load_contract()

    def test_row_ids_unique_and_well_formed(self):
        ids = [row["id"] for row in self.contract["rows"]]
        self.assertEqual(len(ids), len(set(ids)), "duplicate row id")
        for row_id in ids:
            self.assertRegex(row_id, ID_RE)

    def test_rows_have_valid_control_and_status(self):
        for row in self.contract["rows"]:
            with self.subTest(row=row["id"]):
                self.assertIn(row["control"], ("gated", "tested"))
                self.assertIn(row.get("status", "active"), ("active", "pending"))
                self.assertIn(row.get("tier", "core"), ("core", "heavy"))

    def test_field_paths_and_types_parse(self):
        for row in self.contract["rows"]:
            for field, typespec in flatten_fields(row).items():
                with self.subTest(row=row["id"], field=field):
                    parse_path(field.split(":", 1)[1])
                    parse_typespec(typespec)

    def test_every_active_row_has_a_test(self):
        tested = _test_method_ids()
        missing = [
            row["id"]
            for row in self.contract["rows"]
            if row.get("status", "active") == "active" and row["id"] not in tested
        ]
        self.assertEqual(
            missing, [], "active rows need a test_cNN_* method in test/contract/"
        )

    def test_consumers_reference_known_rows(self):
        ids = {row["id"] for row in self.contract["rows"]}
        for name, consumer in load_consumers().items():
            with self.subTest(consumer=name):
                unknown = sorted(set(consumer["depends_on"]) - ids)
                self.assertEqual(unknown, [], f"{name} depends on unknown rows")

    def test_every_gated_row_has_a_consumer(self):
        used = set()
        for consumer in load_consumers().values():
            used.update(consumer["depends_on"])
        orphans = [
            row["id"]
            for row in self.contract["rows"]
            if row["control"] == "gated" and row["id"] not in used
        ]
        self.assertEqual(
            orphans, [], "every gated row must trace to a consumer call site"
        )


class ContractLockTest(unittest.TestCase):
    def test_lock_is_current(self):
        contract = load_contract()
        lock = load_json(LOCK_PATH)
        if lock.get("released") and lock.get("major") == contract["major"]:
            problems = lock_violations(lock, contract)
            self.assertEqual(
                problems,
                [],
                "released contract major changed incompatibly; additions are free, "
                "but removals and retypes need a new major and a release note",
            )
        expected = build_lock(contract)
        expected["released"] = lock.get("released", False)
        self.assertEqual(
            lock,
            expected,
            "contract.json changed without refreshing the lock; run "
            "`python test/contract/test_contract_static.py --update` and commit both",
        )

    def test_base_branch_lock_still_holds(self):
        base = _base_lock()
        if base is None:
            self.skipTest("no base branch lock to compare against")
        contract = load_contract()
        self.assertGreaterEqual(
            contract["major"], base["major"], "contract major went backwards"
        )
        if not base.get("released") or base["major"] != contract["major"]:
            return
        problems = lock_violations(base, contract)
        if not load_json(LOCK_PATH).get("released"):
            problems.append("the lock was un-released")
        self.assertEqual(
            problems,
            [],
            "this change breaks the contract released on the base branch; "
            "removals and retypes need a new major and a release note",
        )


class SourceAgreementTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.contract = load_contract()
        cls.rows = rows_by_id(cls.contract)
        cls.specs = _route_specs()
        cls.server_text = _source_text(SERVER_SRC)
        cls.models = load_json(os.path.join(RESOURCES, "server_models.json"))
        cls.backend_versions = load_json(
            os.path.join(RESOURCES, "backend_versions.json")
        )
        cls.defaults = load_json(os.path.join(RESOURCES, "defaults.json"))

    def test_c11_routes_registered_on_both_prefixes(self):
        for row in self.contract["rows"]:
            for route in row.get("routes", []):
                method, path = route.split(" ", 1)
                with self.subTest(row=row["id"], route=route):
                    if path.startswith("/internal/"):
                        key = (method, path[len("/internal/") :], "Internal")
                    else:
                        key = (method, path, "Quad")
                    self.assertIn(
                        key,
                        self.specs,
                        f"{row['id']} route {route} is not declared with prefix set "
                        f"{key[2]} in src/cpp/server/routes",
                    )

    def test_c15_launch_flags_declared(self):
        cli = os.path.join(SERVER_SRC, "cli_parser.cpp")
        with open(cli, "r", encoding="utf-8") as handle:
            text = handle.read()
        for token in (
            '"cache_dir"',
            '"config_dir"',
            '"--port"',
            '"--host"',
            "!--no-broadcast",
            '"--log-file"',
        ):
            with self.subTest(token=token):
                self.assertIn(token, text)
        self.assertIn(
            '"LEMONADE_API_KEY"', _source_text(os.path.join(REPO_ROOT, "src", "cpp"))
        )

    def test_c16_config_keys_exist(self):
        for key in self.rows["C-16"]["config_keys"]:
            with self.subTest(key=key):
                self.assertTrue(
                    _has_key_path(self.defaults, key),
                    f"config.json key {key} is missing from defaults.json",
                )

    def test_c16_backend_version_grammar(self):
        for key in self.rows["C-16"]["backend_version_keys"]:
            with self.subTest(key=key):
                self.assertTrue(_has_key_path(self.backend_versions, key))
        for repo, versions in self.backend_versions["checksums"]["github"].items():
            for version, assets in versions.items():
                for asset, digest in assets.items():
                    with self.subTest(asset=f"{repo}/{version}/{asset}"):
                        self.assertRegex(digest, r"^sha256:[0-9a-f]{64}$")

    def test_c18_backend_states_still_emitted(self):
        for state in ("installed", "installable"):
            with self.subTest(state=state):
                self.assertIn(f'"{state}"', self.server_text)

    def test_c23_protected_labels_still_emitted(self):
        catalog = set()
        for entry in self.models.values():
            if isinstance(entry, dict):
                catalog.update(entry.get("labels", []))
        for label in self.rows["C-23"]["protected_labels"]:
            with self.subTest(label=label):
                self.assertTrue(
                    label in catalog or f'"{label}"' in self.server_text,
                    f"protected label {label} no longer appears in server_models.json "
                    f"or the server sources",
                )

    def test_c24_stable_recipe_names(self):
        for recipe in self.rows["C-24"]["stable_recipes"]:
            with self.subTest(recipe=recipe):
                self.assertIn(recipe, self.backend_versions)
                self.assertIn(f'"{recipe}"', self.server_text)


if __name__ == "__main__":
    if "--update" in sys.argv:
        update_lock()
    else:
        unittest.main(verbosity=2)
