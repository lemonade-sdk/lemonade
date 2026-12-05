"""Offline tests for the llamacpp and sd-cpp pin checks."""

import copy
import dataclasses
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
sys.path.insert(0, str(HERE))


def load(name):
    spec = importlib.util.spec_from_file_location(name, HERE / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


import backend_pins as bp  # noqa: E402

update_llamacpp = load("update_backend_versions")
update_sdcpp = load("update_sdcpp_versions")

VERSIONS = {
    "therock": {"version": "10.2.0", "architectures": ["gfx1100", "gfx1151"]},
    "rocm_asset_families": {
        "comment": "ignored",
        "gfx1100": "gfx110X",
        "gfx1200": "gfx120X",
    },
    "llamacpp": {
        "vulkan": "b100",
        "rocm-stable": "b200",
        "rocm-nightly": "b1300",
        "cuda": "b200",
        "metal": "b100",
        "cpu": "b100",
        "halobox": "rocm@sha256:" + "a" * 64,
    },
    "sd-cpp": {
        "cpu": "master-10-abc1234",
        "rocm-stable": "master-20-def5678",
        "vulkan": "master-10-abc1234",
        "cuda": "master-10-abc1234",
        "metal": "master-10-abc1234",
    },
}


def digest(name):
    return hashlib.sha256(name.encode()).hexdigest()


def make_release(names, checksums=True, state="uploaded"):
    assets = {
        name: {"name": name, "state": state, "digest": f"sha256:{digest(name)}"}
        for name in names
    }
    release = bp.Release(assets)
    if checksums:
        assets["checksums.txt"] = {"name": "checksums.txt", "state": "uploaded"}
        release.checksums = {
            name: digest(name)
            for name in names
            if not name.startswith("qualification-")
        }
    return release


def complete(recipe, backend, tag, versions=VERSIONS, records=True):
    support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}
    _, wanted = bp.downloads(recipe, backend, tag, versions, support)
    names = []
    for item in wanted:
        name = item.name.replace("*", "26.7.2")
        names.append(name)
        if item.record and records:
            names.append(bp.record_name(name))
    return names


class Fetcher:
    def __init__(self, releases):
        self.releases = releases

    def __call__(self, repo, tag):
        return self.releases.get((repo, tag))


def checker(releases, versions=VERSIONS):
    return bp.Checker(copy.deepcopy(versions), fetch=Fetcher(releases))


def setUpModule():
    global _cwd
    _cwd = os.getcwd()
    os.chdir(REPO)


def tearDownModule():
    os.chdir(_cwd)


class DescriptorTests(unittest.TestCase):
    def setUp(self):
        self.support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}

    def test_reads_rocm_gates_and_cuda_targets(self):
        rocm = self.support["llamacpp"]["rocm"]
        self.assertEqual(rocm.os, {"windows", "linux"})
        self.assertIn("gfx1151", rocm.devices["amd_gpu"])
        self.assertEqual(rocm.gates["gfx950"], ({"linux"}, {"stable"}))
        self.assertIn("sm_121", bp.cuda_targets(self.support["sd-cpp"]["cuda"]))

    def test_nightly_targets_follow_the_os_and_channel_gates(self):
        rocm = self.support["llamacpp"]["rocm"]
        families = VERSIONS["rocm_asset_families"]
        windows = bp.rocm_targets(rocm, families, "windows", "nightly")
        linux = bp.rocm_targets(rocm, families, "linux", "nightly")
        self.assertNotIn("gfx908", windows)
        self.assertIn("gfx908", linux)
        self.assertNotIn("gfx950", linux)
        self.assertIn("gfx950", bp.rocm_targets(rocm, families, "linux", "stable"))

    def test_nightly_targets_follow_each_isa_mapping(self):
        rocm = self.support["llamacpp"]["rocm"]
        families = {**VERSIONS["rocm_asset_families"], "gfx1100": "gfx1100"}
        linux = bp.rocm_targets(rocm, families, "linux", "nightly")
        self.assertIn("gfx1100", linux)
        self.assertIn("gfx110X", linux)

    def test_an_isa_without_a_mapping_needs_its_own_archive(self):
        rocm = self.support["llamacpp"]["rocm"]
        families = {"gfx1200": "gfx120X"}
        self.assertNotIn("gfx1100", bp.rocm_targets(rocm, families, "linux", "nightly"))
        self.assertIn(
            "gfx1100",
            bp.rocm_targets(rocm, families, "linux", "nightly", ["gfx1100"]),
        )

    def test_rocm_archives_use_each_servers_version_format(self):
        _, llama = bp.downloads(
            "llamacpp", "rocm-stable", "b200", VERSIONS, self.support
        )
        _, sd = bp.downloads(
            "sd-cpp", "rocm-stable", "master-20-def5678", VERSIONS, self.support
        )
        self.assertEqual(
            [item.name for item in llama],
            [
                "llama-b200-bin-win-rocm-10.2-x64.zip",
                "llama-b200-bin-ubuntu-rocm-10.2-x64.tar.gz",
            ],
        )
        self.assertEqual(
            [item.name for item in sd],
            [
                "sd-master-def5678-bin-win-rocm-10.2.0-x64.zip",
                "sd-master-def5678-bin-Linux-Ubuntu-24.04-x86_64-rocm-10.2.0.zip",
            ],
        )
        self.assertTrue(all(item.record for item in llama + sd))

    def test_container_pins_are_skipped(self):
        self.assertNotIn(
            ("llamacpp", "halobox", VERSIONS["llamacpp"]["halobox"]), bp.pins(VERSIONS)
        )

    def test_record_name_strips_the_archive_suffix(self):
        self.assertEqual(
            bp.record_name("llama-b1-bin-ubuntu-rocm-10.2-x64.tar.gz"),
            "qualification-llama-b1-bin-ubuntu-rocm-10.2-x64.json",
        )


class CheckTests(unittest.TestCase):
    SD = "lemonade-sdk/stable-diffusion.cpp"
    LEMONADE = "lemonade-sdk/llama.cpp"

    def check(self, recipe, backend, tag, release, repo):
        return checker({(repo, tag): release}).check(recipe, backend, tag)

    def test_complete_rocm_release_passes(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        result = self.check(
            "llamacpp", "rocm-stable", "b200", make_release(names), self.LEMONADE
        )
        self.assertEqual(result.problems, [])

    def test_missing_record_fails(self):
        names = complete("sd-cpp", "rocm-stable", "master-20-def5678", records=False)
        result = self.check(
            "sd-cpp", "rocm-stable", "master-20-def5678", make_release(names), self.SD
        )
        self.assertFalse(result.ok)
        self.assertTrue(all("qualification-" in problem for problem in result.problems))

    def test_other_rocm_version_does_not_count(self):
        versions = copy.deepcopy(VERSIONS)
        versions["therock"]["version"] = "10.1.0"
        names = complete("llamacpp", "rocm-stable", "b200", versions=versions)
        result = self.check(
            "llamacpp", "rocm-stable", "b200", make_release(names), self.LEMONADE
        )
        self.assertEqual(
            result.problems,
            [
                "missing llama-b200-bin-win-rocm-10.2-x64.zip",
                "missing llama-b200-bin-ubuntu-rocm-10.2-x64.tar.gz",
            ],
        )

    def test_incomplete_upload_fails(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        result = self.check(
            "llamacpp",
            "rocm-stable",
            "b200",
            make_release(names, state="open"),
            self.LEMONADE,
        )
        self.assertIn("not fully uploaded", result.problems[0])

    def test_checksums_must_list_github_digests(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        archive = names[0]
        release.checksums[archive] = "0" * 64
        del release.checksums[names[2]]
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertEqual(len(result.problems), 2)
        self.assertIn("but GitHub publishes", result.problems[0])
        self.assertIn("does not list", result.problems[1])

    def test_release_without_checksums_passes(self):
        names = complete("sd-cpp", "cpu", "master-10-abc1234")
        result = self.check(
            "sd-cpp",
            "cpu",
            "master-10-abc1234",
            make_release(names, checksums=False),
            self.SD,
        )
        self.assertTrue(result.ok)

    def test_metal_wildcard_matches_the_published_name(self):
        names = complete("sd-cpp", "metal", "master-10-abc1234")
        self.assertEqual(names, ["sd-master-abc1234-bin-Darwin-macOS-26.7.2-arm64.zip"])
        result = self.check(
            "sd-cpp", "metal", "master-10-abc1234", make_release(names), self.SD
        )
        self.assertTrue(result.ok)

    def test_sd_arm64_cuda_builds_are_warnings(self):
        names = [
            name
            for name in complete("sd-cpp", "cuda", "master-10-abc1234")
            if not name.endswith("arm64.tar.xz") or "sm_121" in name
        ]
        result = self.check(
            "sd-cpp", "cuda", "master-10-abc1234", make_release(names), self.SD
        )
        self.assertTrue(result.ok)
        self.assertEqual(len(result.warnings), 7)

    def test_sd_arm64_cuda_sm_121_is_required(self):
        names = [
            name
            for name in complete("sd-cpp", "cuda", "master-10-abc1234")
            if not name.endswith("arm64.tar.xz")
        ]
        result = self.check(
            "sd-cpp", "cuda", "master-10-abc1234", make_release(names), self.SD
        )
        self.assertEqual(
            result.problems,
            ["missing sd-master-abc1234-ubuntu-cuda-sm_121-arm64.tar.xz"],
        )

    def test_a_removed_isa_mapping_fails_rocm_nightly(self):
        names = complete("llamacpp", "rocm-nightly", "b1300")
        versions = copy.deepcopy(VERSIONS)
        del versions["rocm_asset_families"]["gfx1100"]
        result = checker(
            {("lemonade-sdk/llamacpp-rocm", "b1300"): make_release(names)}, versions
        ).check("llamacpp", "rocm-nightly", "b1300")
        self.assertEqual(
            result.problems,
            [
                "missing llama-b1300-windows-rocm-gfx1100-x64.zip",
                "missing llama-b1300-ubuntu-rocm-gfx1100-x64.zip",
            ],
        )

    def test_llamacpp_arm64_cuda_builds_are_required(self):
        names = [
            n for n in complete("llamacpp", "cuda", "b200") if "sm_75-arm64" not in n
        ]
        result = self.check(
            "llamacpp", "cuda", "b200", make_release(names), self.LEMONADE
        )
        self.assertEqual(
            result.problems, ["missing llama-b200-ubuntu-cuda-sm_75-arm64.tar.xz"]
        )

    def test_llamacpp_sm_all_is_required_from_b12644(self):
        def missing(tag):
            names = [n for n in complete("llamacpp", "cuda", tag) if "sm_all" not in n]
            return self.check(
                "llamacpp", "cuda", tag, make_release(names), self.LEMONADE
            ).problems

        self.assertEqual(missing("b12643"), [])
        self.assertEqual(
            missing("b12644"),
            [
                "missing llama-b12644-windows-cuda-sm_all-x64.7z",
                "missing llama-b12644-ubuntu-cuda-sm_all-x64.tar.xz",
                "missing llama-b12644-ubuntu-cuda-sm_all-arm64.tar.xz",
            ],
        )
        support = bp.read_support(bp.DESCRIPTORS["llamacpp"])
        self.assertNotIn("sm_all", bp.cuda_targets(support["cuda"]))

    def test_missing_release_and_unknown_backend_fail(self):
        self.assertEqual(
            checker({}).check("llamacpp", "cpu", "b1").problems, ["no such release"]
        )
        self.assertIn(
            "no download rule",
            checker({}).check("sd-cpp", "rocm-nightly", "x").problems[0],
        )


class ChangedPinTests(unittest.TestCase):
    def setUp(self):
        self.support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}

    def test_unchanged_pins_are_not_checked(self):
        self.assertEqual(
            bp.changed_pins(
                VERSIONS, copy.deepcopy(VERSIONS), self.support, self.support
            ),
            [],
        )

    def test_a_changed_isa_mapping_rechecks_rocm_nightly(self):
        head = copy.deepcopy(VERSIONS)
        head["rocm_asset_families"]["gfx1100"] = "gfx1100"
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support),
            [("llamacpp", "rocm-nightly", "b1300")],
        )

    def test_a_removed_isa_mapping_rechecks_rocm_nightly(self):
        head = copy.deepcopy(VERSIONS)
        del head["rocm_asset_families"]["gfx1100"]
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support),
            [("llamacpp", "rocm-nightly", "b1300")],
        )

    def test_changed_download_rules_recheck_every_pin_of_the_recipe(self):
        self.assertEqual(
            bp.changed_pins(VERSIONS, VERSIONS, self.support, self.support, {"sd-cpp"}),
            [pin for pin in bp.pins(VERSIONS) if pin[0] == "sd-cpp"],
        )

    def test_a_new_tag_is_checked(self):
        head = copy.deepcopy(VERSIONS)
        head["sd-cpp"]["cuda"] = "master-30-0123456"
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support),
            [("sd-cpp", "cuda", "master-30-0123456")],
        )

    def test_a_therock_bump_rechecks_the_rocm_stable_pins(self):
        head = copy.deepcopy(VERSIONS)
        head["therock"]["version"] = "10.3.0"
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support),
            [
                ("llamacpp", "rocm-stable", "b200"),
                ("sd-cpp", "rocm-stable", "master-20-def5678"),
            ],
        )

    def test_a_descriptor_change_rechecks_its_pins(self):
        head = copy.deepcopy(self.support)
        cuda = head["llamacpp"]["cuda"]
        head["llamacpp"]["cuda"] = dataclasses.replace(
            cuda,
            devices={
                **cuda.devices,
                "nvidia_gpu": cuda.devices["nvidia_gpu"] | {"sm_122"},
            },
        )
        self.assertEqual(
            bp.changed_pins(VERSIONS, VERSIONS, head, self.support),
            [("llamacpp", "cuda", "b200")],
        )


class DownloadRuleTests(unittest.TestCase):
    def base(self, edits=None, missing=()):
        def show(path):
            if path in missing:
                raise subprocess.CalledProcessError(128, "git show")
            text = Path(path).read_text(encoding="utf-8")
            for old, new in (edits or {}).get(path, []):
                self.assertIn(old, text)
                text = text.replace(old, new)
            return text

        return show

    def test_unchanged_rules_recheck_nothing(self):
        self.assertEqual(bp.changed_rules(self.base()), set())

    def test_a_renamed_archive_rechecks_its_recipe(self):
        path = "src/cpp/server/backends/sdcpp/sdcpp_server.cpp"
        edits = {path: [("-bin-win-vulkan-x64.zip", "-bin-windows-vulkan-x64.zip")]}
        self.assertEqual(bp.changed_rules(self.base(edits)), {"sd-cpp"})

    def test_a_changed_isa_lookup_rechecks_llamacpp(self):
        path = "src/cpp/server/system_info.cpp"
        edits = {
            path: [
                ('"rocm_asset_families", json::object()', '"families", json::object()')
            ]
        }
        self.assertEqual(bp.changed_rules(self.base(edits)), {"llamacpp"})

    def test_a_changed_version_helper_rechecks_its_recipe(self):
        for recipe, path in (
            ("llamacpp", "src/cpp/server/backends/llamacpp/llamacpp_server.cpp"),
            ("sd-cpp", "src/cpp/server/backends/sdcpp/sdcpp_server.cpp"),
        ):
            edits = {path: [("version[0] == 'v'", "version[0] == 'V'")]}
            self.assertEqual(bp.changed_rules(self.base(edits)), {recipe})

    def test_a_changed_sm_all_cutoff_rechecks_llamacpp(self):
        path = "src/cpp/server/system_info_utils.h"
        edits = {path: [("(tag) >= 12644", "(tag) >= 12700")]}
        self.assertEqual(bp.changed_rules(self.base(edits)), {"llamacpp"})

    def test_code_outside_the_rules_rechecks_nothing(self):
        path = "src/cpp/server/system_info.cpp"
        edits = {
            path: [
                (
                    "std::string SystemInfo::select_rocm_arch",
                    "std::string  SystemInfo::select_rocm_arch",
                )
            ]
        }
        self.assertEqual(bp.changed_rules(self.base(edits)), set())

    def test_a_changed_or_new_script_rechecks_everything(self):
        edits = {bp.SELF_PATH: [("class PinCheckError", "class  PinCheckError")]}
        self.assertEqual(bp.changed_rules(self.base(edits)), set(bp.RULE_SOURCES))
        self.assertEqual(
            bp.changed_rules(self.base(missing={bp.SELF_PATH})), set(bp.RULE_SOURCES)
        )

    def test_a_moved_rule_function_is_an_error(self):
        with self.assertRaises(bp.PinCheckError):
            bp.function_bodies("x.cpp", ["Gone::get_install_params"], "int f() {}")

    def test_the_rules_name_what_the_servers_download(self):
        support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}
        sources = {
            "llamacpp": (
                "src/cpp/server/backends/llamacpp/llamacpp_server.cpp",
                "LlamaCppServer::get_install_params",
            ),
            "sd-cpp": (
                "src/cpp/server/backends/sdcpp/sdcpp_server.cpp",
                "SDServer::get_install_params",
            ),
        }
        for recipe, (path, function) in sources.items():
            (body,) = bp.function_bodies(path, [function])
            patterns = {
                ".+".join(re.escape(part) for part in re.findall(r'"([^"]*)"', value))
                for value in re.findall(r"params\.filename\s*=([^;]*);", body)
            }
            repos = set(re.findall(r'params\.repo\s*=\s*"([^"]*)"', body))
            names, used = set(), set()
            for backend, tag in VERSIONS[recipe].items():
                if bp.CONTAINER_PIN_RE.search(tag):
                    continue
                repo, wanted = bp.downloads(recipe, backend, tag, VERSIONS, support)
                used.add(repo)
                names |= {item.name for item in wanted}
            self.assertEqual(used, repos)
            for name in names:
                self.assertTrue(
                    any(re.fullmatch(p, name) for p in patterns),
                    f"{path} names no download like {name}",
                )
            for pattern in patterns:
                self.assertTrue(
                    any(re.fullmatch(pattern, name) for name in names),
                    f"backend_pins.py has no rule for {pattern} in {path}",
                )


class UpdaterTests(unittest.TestCase):
    def test_llamacpp_verify_writes_eligible_backends(self):
        releases = {}
        for repo, tag, backends in (
            ("ggml-org/llama.cpp", "b100", ("vulkan", "cpu", "metal")),
            ("lemonade-sdk/llama.cpp", "b200", ("rocm-stable", "cuda")),
            ("lemonade-sdk/llamacpp-rocm", "b1300", ("rocm-nightly",)),
        ):
            names = [n for b in backends for n in complete("llamacpp", b, tag)]
            releases[(repo, tag)] = make_release(
                [n for n in names if "bin-macos" not in n and "gfx942" not in n]
            )
        real_checker = bp.Checker
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "output"
            env = {
                "LLAMACPP_RELEASE": "b100",
                "LLAMACPP_ROCM_RELEASE": "b1300",
                "LLAMACPP_LEMONADE_RELEASE": "b200",
                "GITHUB_OUTPUT": str(output),
            }
            with patch.dict(os.environ, env), patch.object(
                update_llamacpp.backend_pins,
                "Checker",
                lambda data: real_checker(data, fetch=Fetcher(releases)),
            ), redirect_stdout(StringIO()):
                update_llamacpp.verify(copy.deepcopy(VERSIONS))
            values = dict(
                line.split("=", 1) for line in output.read_text().splitlines()
            )
        self.assertEqual(values["ggml_update_backends"], "vulkan,cpu")
        self.assertEqual(values["rocm_update_backends"], "rocm-nightly")
        self.assertEqual(values["lemonade_update_backends"], "rocm-stable,cuda")
        self.assertEqual(values["metal_available"], "false")
        self.assertEqual(values["ggml_missing_count"], "1")
        self.assertEqual(values["rocm_nightly_missing_count"], "0")

    def test_llamacpp_verify_holds_rocm_nightly_when_a_family_is_missing(self):
        releases = {}
        for repo, tag, backends in (
            ("ggml-org/llama.cpp", "b100", ("vulkan", "cpu", "metal")),
            ("lemonade-sdk/llama.cpp", "b200", ("rocm-stable", "cuda")),
            ("lemonade-sdk/llamacpp-rocm", "b1300", ("rocm-nightly",)),
        ):
            names = [n for b in backends for n in complete("llamacpp", b, tag)]
            releases[(repo, tag)] = make_release(
                [n for n in names if not (tag == "b1300" and "gfx1151" in n)]
            )
        real_checker = bp.Checker
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "output"
            env = {
                "LLAMACPP_RELEASE": "b100",
                "LLAMACPP_ROCM_RELEASE": "b1300",
                "LLAMACPP_LEMONADE_RELEASE": "b200",
                "GITHUB_OUTPUT": str(output),
            }
            with patch.dict(os.environ, env), patch.object(
                update_llamacpp.backend_pins,
                "Checker",
                lambda data: real_checker(data, fetch=Fetcher(releases)),
            ), redirect_stdout(StringIO()):
                update_llamacpp.verify(copy.deepcopy(VERSIONS))
            values = dict(
                line.split("=", 1) for line in output.read_text().splitlines()
            )
        self.assertEqual(values["rocm_update_backends"], "")
        self.assertNotEqual(values["rocm_nightly_missing_count"], "0")

    def test_sdcpp_verify_fails_without_changing_the_pins(self):
        tag = "master-30-0123456"
        releases = {
            ("lemonade-sdk/stable-diffusion.cpp", tag): make_release(
                complete("sd-cpp", "rocm-stable", tag, records=False)
            )
        }
        real_checker = bp.Checker
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "versions.json"
            path.write_text(json.dumps(VERSIONS), encoding="utf-8")
            argv = [
                "x",
                "--verify",
                "--release",
                tag,
                "--backends",
                "rocm-stable",
                "--path",
                str(path),
            ]
            with patch.object(sys, "argv", argv), patch.object(
                update_sdcpp.backend_pins,
                "Checker",
                lambda data: real_checker(data, fetch=Fetcher(releases)),
            ), redirect_stdout(StringIO()):
                self.assertEqual(update_sdcpp.main(), 1)
            self.assertEqual(json.loads(path.read_text(encoding="utf-8")), VERSIONS)


if __name__ == "__main__":
    unittest.main()
