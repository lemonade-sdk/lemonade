"""Offline tests for the llamacpp and sd-cpp pin checks."""

import copy
import dataclasses
import hashlib
import http.client
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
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


def fetched(names, checksums):
    """What fetch_release() reads for a release that holds `names` and a
    checksums.txt whose download gives `checksums` (None: nothing)."""
    assets = [
        {"name": name, "state": "uploaded", "digest": f"sha256:{digest(name)}"}
        for name in names
    ]
    assets.append(
        {"name": "checksums.txt", "state": "uploaded", "browser_download_url": "sums"}
    )

    def get(url, auth=True):
        if url == "sums":
            return checksums
        return json.dumps(assets if "/assets?" in url else {"id": 1}).encode()

    with patch.object(bp, "_get", get):
        return bp.fetch_release("lemonade-sdk/llama.cpp", "b200")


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

    def test_excluded_families_are_not_read_as_devices(self):
        vulkan = self.support["llamacpp"]["vulkan"]
        self.assertEqual(vulkan.devices["amd_gpu"], frozenset())
        self.assertEqual(vulkan.excluded, {"amd_gpu": {"gfx950"}})
        self.assertEqual(self.support["llamacpp"]["rocm"].excluded, {})

    def test_a_row_is_read_by_field_position(self):
        rows = bp.read_support(
            "x.h",
            """
            {"rocm", BackendTier::Core, BackendFormat::Native, {"linux"}, // {"macos"}
             {{"amd_gpu", {"gfx110X", "gfx1151"}}}, "AMD {GPUs}", /* {"gfx999"} */
             {{"gfx1151", {/*os*/ {"linux"}, /*channels*/ {"stable"}}}},
             /*excluded_families*/ {{"amd_gpu", {"gfx1151"}}}},
            {"cuda", BackendTier::Core, BackendFormat::Native, {"linux"},
             {{"nvidia_gpu", {"sm_75", "sm_80"}}}, "", {}, {{"nvidia_gpu", {"sm_75"}}}},
            {"cpu", BackendTier::Core, BackendFormat::Native, {"linux"}, {{"cpu", {}}}},
            """,
        )
        rocm = rows["rocm"]
        self.assertEqual(rocm.os, {"linux"})
        self.assertEqual(rocm.devices, {"amd_gpu": {"gfx110X", "gfx1151"}})
        self.assertEqual(rocm.gates, {"gfx1151": ({"linux"}, {"stable"})})
        self.assertEqual(rocm.excluded, {"amd_gpu": {"gfx1151"}})
        self.assertEqual(rows["cpu"].gates, {})
        self.assertEqual(rows["cpu"].excluded, {})
        families = {"gfx1100": "gfx110X"}
        self.assertEqual(
            bp.rocm_targets(rocm, families, "linux", "stable"), ["gfx110X"]
        )
        self.assertEqual(bp.cuda_targets(rows["cuda"]), ["sm_80"])
        cuda = dataclasses.replace(rows["cuda"], excluded={"nvidia_gpu": {"sm_7X"}})
        self.assertEqual(bp.cuda_targets(cuda), ["sm_80"])
        with self.assertRaises(bp.PinCheckError):
            bp.read_support(
                "x.h", '{"cpu", BackendTier::Core, BackendFormat::Native, {"linux"}},'
            )

    def test_an_excluded_family_covers_the_isas_it_matches(self):
        rocm = dataclasses.replace(
            self.support["llamacpp"]["rocm"], excluded={"amd_gpu": {"gfx110X"}}
        )
        families = {"gfx1100": "gfx110X", "gfx1200": "gfx120X"}
        targets = bp.rocm_targets(rocm, families, "linux", "nightly", ["gfx1101"])
        self.assertNotIn("gfx110X", targets)
        self.assertNotIn("gfx1101", targets)
        self.assertIn("gfx120X", targets)

    def test_an_empty_excluded_set_excludes_every_family(self):
        rocm = dataclasses.replace(
            self.support["llamacpp"]["rocm"], excluded={"amd_gpu": frozenset()}
        )
        self.assertEqual(bp.rocm_targets(rocm, {}, "linux", "stable"), [])
        cuda = dataclasses.replace(
            self.support["llamacpp"]["cuda"], excluded={"nvidia_gpu": frozenset()}
        )
        with self.assertRaises(bp.PinCheckError):
            bp.cuda_targets(cuda)

    def test_sections_that_are_not_objects_read_as_empty(self):
        versions = {**VERSIONS, "rocm_asset_families": ["gfx1100"]}
        _, plan = bp.downloads(
            "llamacpp", "rocm-nightly", "b1300", versions, self.support
        )
        self.assertIn(
            "llama-b1300-ubuntu-rocm-gfx1100-x64.zip", [item.name for item in plan]
        )
        versions = {"therock": "10.2.0", "rocm_asset_families": ["gfx1100"]}
        self.assertEqual(bp.known_isas(versions), frozenset())
        self.assertEqual(
            bp.known_isas({"therock": {"architectures": ["gfx1100", 7]}}),
            frozenset({"gfx1100"}),
        )
        with self.assertRaises(bp.PinCheckError):
            bp.therock_version(versions, True)
        for section in ([], "b100", None):
            with self.subTest(section=section), self.assertRaises(bp.PinCheckError):
                bp.pins({**VERSIONS, "sd-cpp": section})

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

    def test_known_isas_are_the_ones_either_catalog_names(self):
        self.assertLessEqual({"gfx1100", "gfx1151", "gfx1200"}, bp.known_isas(VERSIONS))
        self.assertEqual(bp.known_isas({}), frozenset())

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

    def test_therock_version_is_read_as_the_servers_read_it(self):
        # (therock.version, llamacpp's get_therock_version(), sd-cpp's)
        for value, llama, sd in (
            ("10.2.0", "10.2", "10.2.0"),
            ("v10.2.0", "10.2", "10.2.0"),
            ("vv10.2.0", "v10.2", "v10.2.0"),
            ("V10.2.0", "V10.2", "V10.2.0"),
            ("10", "10", "10"),
            ("10.2", "10.2", "10.2"),
            ("10.2.0.1", "10.2", "10.2.0.1"),
            ("10..0", "10.", "10..0"),
            ("10. 2.0", "10. 2", "10. 2.0"),
        ):
            versions = {"therock": {"version": value}}
            with self.subTest(value=value):
                self.assertEqual(bp.therock_version(versions, True), llama)
                self.assertEqual(bp.therock_version(versions, False), sd)

    def test_a_padded_or_missing_therock_version_is_an_error(self):
        for value in (
            " 10.2.0",
            "10.2.0 ",
            "\t10.2.0",
            "10.2.0\n",
            " v10.2.0",
            " ",
            "",
            None,
            10,
        ):
            for major_minor in (True, False):
                with self.subTest(value=value, major_minor=major_minor):
                    with self.assertRaises(bp.PinCheckError):
                        bp.therock_version({"therock": {"version": value}}, major_minor)

    def test_only_ascii_digits_count_in_a_tag(self):
        self.assertEqual(bp.sd_short_version("master-672-1f9ee88"), "master-1f9ee88")
        for tag in (
            "master-٣-abc",
            "master-²-abc",
            "master--abc",
            "master-67a-abc",
            "master-672",
        ):
            with self.subTest(tag=tag):
                self.assertEqual(bp.sd_short_version(tag), tag)
        self.assertTrue(bp.llamacpp_has_sm_all("b12644"))
        self.assertTrue(bp.llamacpp_has_sm_all("b012644"))
        for tag in (
            "b12643",
            "b１２６４４",
            "B12644",
            "b12644 ",
            "b1234567890",
            "12644",
        ):
            with self.subTest(tag=tag):
                self.assertFalse(bp.llamacpp_has_sm_all(tag))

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
        self.assertTrue(result.incomplete)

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
        self.assertTrue(result.incomplete)

    def test_a_padded_therock_version_fails_the_rocm_stable_pins(self):
        versions = copy.deepcopy(VERSIONS)
        versions["therock"]["version"] = " 10.2.0"
        for recipe, tag, repo in (
            ("llamacpp", "b200", self.LEMONADE),
            ("sd-cpp", "master-20-def5678", self.SD),
        ):
            # The release holds every file the unpadded version names.
            release = make_release(complete(recipe, "rocm-stable", tag))
            result = checker({(repo, tag): release}, versions).check(
                recipe, "rocm-stable", tag
            )
            with self.subTest(recipe=recipe):
                self.assertEqual(len(result.problems), 1)
                self.assertIn("surrounding whitespace", result.problems[0])
                self.assertFalse(result.incomplete)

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
        self.assertTrue(result.incomplete)

    def test_an_incomplete_checksums_upload_fails(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        release.assets["checksums.txt"]["state"] = "open"
        release.checksums = None
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertEqual(
            result.problems, ["checksums.txt is not fully uploaded (state open)"]
        )
        self.assertTrue(result.incomplete)

    def test_a_checksums_txt_that_cannot_be_read_fails(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        listed = f"{digest(names[0])}  {names[0]}\n".encode()
        line = "is not a '<sha256>  <file>' line"
        for body, problem in (
            (None, "checksums.txt could not be downloaded"),
            (b"", "checksums.txt lists no file"),
            (b"\xff\xfe", "checksums.txt is not UTF-8 text"),
            (b"SHA256 (a.zip) = " + b"0" * 64, f"checksums.txt line 1 {line}"),
            (b"0123abcd  a.zip\n", f"checksums.txt line 1 {line}"),
            (listed + b"0" * 64 + b"  a.zip  b\n", f"checksums.txt line 2 {line}"),
        ):
            with self.subTest(body=body):
                result = self.check(
                    "llamacpp",
                    "rocm-stable",
                    "b200",
                    fetched(names, body),
                    self.LEMONADE,
                )
                self.assertEqual(result.problems, [problem])
                self.assertEqual(result.warnings, [])
                self.assertFalse(result.incomplete)

    def test_a_checksums_txt_is_compared_however_sha256sum_wrote_it(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        archives = [name for name in names if not name.startswith("qualification-")]

        def check(digests, start=b""):
            lines = [f"{d} *./{name}" for d, name in zip(digests, archives)]
            release = fetched(names, start + "\r\n\r\n".join(lines).encode())
            return self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)

        digests = [digest(name).upper() for name in archives]
        for start in (b"", b"\xef\xbb\xbf"):
            with self.subTest(start=start):
                result = check(digests, start)
                self.assertEqual((result.problems, result.warnings), ([], []))
        result = check(["0" * 64] + digests[1:])
        self.assertEqual(len(result.problems), 1)
        self.assertIn("but GitHub publishes", result.problems[0])

    def test_a_checksum_that_differs_from_githubs_fails(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        release.checksums[names[0]] = "0" * 64
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertEqual(len(result.problems), 1)
        self.assertIn("but GitHub publishes", result.problems[0])
        self.assertEqual(result.warnings, [])
        self.assertFalse(result.incomplete)

    def test_an_archive_checksums_txt_does_not_list_is_a_warning(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        del release.checksums[names[2]]
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertTrue(result.ok)
        self.assertEqual(
            result.warnings,
            [f"checksums.txt does not list 1 archive(s) the release holds: {names[2]}"],
        )

    def test_unlisted_archives_share_one_warning(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        unlisted = [name for name in names if name in release.checksums][:2]
        for name in unlisted:
            del release.checksums[name]
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertTrue(result.ok)
        self.assertEqual(
            result.warnings,
            [
                "checksums.txt does not list 2 archive(s) the release holds: "
                + ", ".join(unlisted)
            ],
        )

    def test_a_listed_archive_without_a_github_digest_fails(self):
        names = complete("llamacpp", "rocm-stable", "b200")
        release = make_release(names)
        del release.assets[names[0]]["digest"]
        result = self.check("llamacpp", "rocm-stable", "b200", release, self.LEMONADE)
        self.assertEqual(
            result.problems, [f"GitHub publishes no SHA-256 for {names[0]}"]
        )
        self.assertFalse(result.incomplete)

    def test_a_pin_with_whitespace_fails_without_a_lookup(self):
        for tag in ("b100 ", " b100", "b1 00", "b1\t00", "b100\n"):
            with self.subTest(tag=tag):
                result = checker({}).check("llamacpp", "cpu", tag)
                self.assertEqual(len(result.problems), 1)
                self.assertIn("whitespace", result.problems[0])
                self.assertFalse(result.incomplete)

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

    def test_an_isa_removed_from_both_catalogs_fails_rocm_nightly(self):
        names = complete("llamacpp", "rocm-nightly", "b1300")
        head = copy.deepcopy(VERSIONS)
        del head["rocm_asset_families"]["gfx1100"]
        head["therock"]["architectures"].remove("gfx1100")
        releases = {("lemonade-sdk/llamacpp-rocm", "b1300"): make_release(names)}
        result = bp.Checker(
            head, fetch=Fetcher(releases), isas=bp.known_isas(VERSIONS)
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
        missing = checker({}).check("llamacpp", "cpu", "b1")
        self.assertEqual(missing.problems, ["no such release"])
        self.assertTrue(missing.incomplete)
        unknown = checker({}).check("sd-cpp", "rocm-nightly", "x")
        self.assertIn("no download rule", unknown.problems[0])
        self.assertFalse(unknown.incomplete)


class FetchTests(unittest.TestCase):
    def test_a_request_that_fails_is_named_after_its_retries(self):
        class CutShort:
            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

            def read(self):
                raise http.client.IncompleteRead(b"")

        def refused(code):
            return bp.urllib.error.HTTPError("https://x/y", code, "refused", {}, None)

        for failure, attempts in (
            (TimeoutError("timed out"), 3),
            (OSError("network down"), 3),
            (None, 3),
            (refused(500), 3),
            (refused(403), 1),
        ):
            requests = []

            def urlopen(request, timeout):
                requests.append(request.full_url)
                if failure:
                    raise failure
                return CutShort()

            with self.subTest(failure=failure), patch.object(
                bp.urllib.request, "urlopen", urlopen
            ), patch.object(bp.time, "sleep", lambda seconds: None):
                with self.assertRaisesRegex(
                    bp.PinCheckError, "^cannot fetch https://x/y: "
                ):
                    bp._get("https://x/y")
                self.assertEqual(requests, ["https://x/y"] * attempts)


class ChangedPinTests(unittest.TestCase):
    def setUp(self):
        self.support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}

    def test_a_base_section_that_is_not_an_object_rechecks_its_pins(self):
        base = copy.deepcopy(VERSIONS)
        base["llamacpp"] = "b100"
        base["sd-cpp"] = []
        self.assertEqual(
            bp.changed_pins(VERSIONS, base, self.support, self.support),
            bp.pins(VERSIONS),
        )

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

    def test_an_isa_removed_from_both_catalogs_rechecks_rocm_nightly(self):
        head = copy.deepcopy(VERSIONS)
        del head["rocm_asset_families"]["gfx1100"]
        head["therock"]["architectures"].remove("gfx1100")
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support),
            [("llamacpp", "rocm-nightly", "b1300")],
        )

    def test_an_isa_removed_with_its_family_token_needs_no_archive(self):
        head = copy.deepcopy(VERSIONS)
        del head["rocm_asset_families"]["gfx1100"]
        head["therock"]["architectures"].remove("gfx1100")
        support = copy.deepcopy(self.support)
        rocm = support["llamacpp"]["rocm"]
        support["llamacpp"]["rocm"] = dataclasses.replace(
            rocm,
            devices={"amd_gpu": rocm.devices["amd_gpu"] - {"gfx110X"}},
        )
        _, wanted = bp.downloads(
            "llamacpp", "rocm-nightly", "b1300", head, support, bp.known_isas(VERSIONS)
        )
        self.assertEqual([item.name for item in wanted if "gfx110" in item.name], [])

    def test_an_isa_added_without_a_mapping_rechecks_rocm_nightly(self):
        head = copy.deepcopy(VERSIONS)
        head["therock"]["architectures"].append("gfx1104")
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

    def test_a_padded_therock_version_rechecks_the_rocm_stable_pins(self):
        for value in (" 10.2.0", "10.2.0 ", "10.2.0\n"):
            head = copy.deepcopy(VERSIONS)
            head["therock"]["version"] = value
            with self.subTest(value=value):
                self.assertEqual(
                    bp.changed_pins(head, VERSIONS, self.support, self.support),
                    [
                        ("llamacpp", "rocm-stable", "b200"),
                        ("sd-cpp", "rocm-stable", "master-20-def5678"),
                    ],
                )

    def test_a_v_prefix_on_the_therock_version_changes_no_release_archive(self):
        head = copy.deepcopy(VERSIONS)
        head["therock"]["version"] = "v10.2.0"
        self.assertEqual(
            bp.changed_pins(head, VERSIONS, self.support, self.support), []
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


# What follows reads the servers' get_install_params() the way a compiler would,
# one build target and one backend at a time, so the drift test below can compare
# the repo and file each backend downloads on each OS with the Python rules.
SERVERS = {
    "llamacpp": (
        "src/cpp/server/backends/llamacpp/llamacpp_server.cpp",
        "LlamaCppServer::get_install_params",
    ),
    "sd-cpp": (
        "src/cpp/server/backends/sdcpp/sdcpp_server.cpp",
        "SDServer::get_install_params",
    ),
}
RULES = {"llamacpp": bp._llamacpp_files, "sd-cpp": bp._sdcpp_files}
BACKEND_VARIABLE = "resolved_backend"
# The build targets read, as the macros the servers branch on.
PLATFORMS = {
    ("windows", "x64"): {"_WIN32", "_WIN64", "_M_X64"},
    ("linux", "x64"): {"__linux__", "__x86_64__"},
    ("linux", "arm64"): {"__linux__", "__aarch64__"},
    ("macos", "arm64"): {"__APPLE__", "__aarch64__", "__arm64__"},
}
KNOWN_MACROS = set().union(*PLATFORMS.values())
LITERAL = r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\''
PARAMS_WRITE_RE = re.compile(
    r"\bparams\s*\.\s*(repo|filename)\s*(\+?=(?!=)|\.\s*\w+\s*\()"
)
OPERATOR_RE = re.compile(r"&&|\|\||!(?!=)|\(|\)")


class CppReadError(Exception):
    """get_install_params() uses C++ this reader does not understand."""


def blank_literals(text):
    def blank(match):
        found = match.group(0)
        return found[0] + " " * (len(found) - 2) + found[-1]

    return re.sub(LITERAL, blank, text)


def truth(text, atoms):
    """Evaluate a C++ boolean expression made of !, &&, || and parentheses
    around `atoms`, a list of (regex, function returning the match's value)."""
    tokens, at = [], 0
    while at < len(text):
        if text[at].isspace():
            at += 1
            continue
        for regex, value in atoms:
            match = regex.match(text, at)
            if match:
                tokens.append(bool(value(match)))
                break
        else:
            match = OPERATOR_RE.match(text, at)
            if not match:
                raise CppReadError(f"cannot evaluate `{text.strip()}`")
            tokens.append(match.group(0))
        at = match.end()

    def take():
        if not tokens:
            raise CppReadError(f"cannot evaluate `{text.strip()}`")
        return tokens.pop(0)

    def operand():
        token = take()
        if token == "!":
            return not operand()
        if token == "(":
            value = either()
            if take() != ")":
                raise CppReadError(f"cannot evaluate `{text.strip()}`")
            return value
        if not isinstance(token, bool):
            raise CppReadError(f"cannot evaluate `{text.strip()}`")
        return token

    def both():
        value = operand()
        while tokens[:1] == ["&&"]:
            take()
            value = operand() and value
        return value

    def either():
        value = both()
        while tokens[:1] == ["||"]:
            take()
            value = both() or value
        return value

    value = either()
    if tokens:
        raise CppReadError(f"cannot evaluate `{text.strip()}`")
    return value


def preprocess(code, macros):
    """`code` as one build sees it: lines of untaken #if branches blanked."""

    def defined(name):
        if name not in KNOWN_MACROS:
            raise CppReadError(f"unknown preprocessor macro {name}")
        return name in macros

    atoms = [
        (
            re.compile(r"defined\s*\(\s*(\w+)\s*\)|defined\s+(\w+)"),
            lambda match: defined(match.group(1) or match.group(2)),
        )
    ]
    # stack: one [enclosing branch taken, an arm taken, this arm taken] per open #if
    lines, stack = [], []
    for line in code.split("\n"):
        directive = re.match(r"\s*#\s*(\w+)\s*(.*)", line)
        if not directive:
            lines.append(line if all(frame[2] for frame in stack) else "")
            continue
        lines.append("")
        word, rest = directive.group(1), directive.group(2).strip()
        if word in ("if", "ifdef", "ifndef"):
            if word == "if":
                value = truth(rest, atoms)
            else:
                value = defined(rest) == (word == "ifdef")
            enclosing = all(frame[2] for frame in stack)
            stack.append([enclosing, value, enclosing and value])
        elif word in ("elif", "else", "endif") and stack:
            frame = stack[-1]
            if word == "endif":
                stack.pop()
                continue
            value = not frame[1] and (word == "else" or truth(rest, atoms))
            frame[1] = frame[1] or value
            frame[2] = frame[0] and value
        else:
            raise CppReadError(f"cannot read the preprocessor line `{line.strip()}`")
    if stack:
        raise CppReadError("an #if has no #endif")
    return "\n".join(lines)


def backend_condition(text, variable, backend, source):
    """Whether a condition on the backend name holds, or None when it tests
    anything else. One-line `bool f(const std::string& b) { return ...; }`
    predicates defined in `source` are followed."""

    def predicate(match):
        definition = re.search(
            rf"\bbool\s+{match.group(1)}\s*\(\s*const\s+std::string\s*&\s*(\w+)\s*\)"
            r"\s*\{\s*return\b([^;{}]*);\s*\}",
            source,
        )
        if not definition:
            raise CppReadError(f"cannot read the predicate {match.group(1)}()")
        value = backend_condition(
            definition.group(2), definition.group(1), backend, source
        )
        if value is None:
            raise CppReadError(f"cannot read the predicate {match.group(1)}()")
        return value

    atoms = [
        (
            re.compile(rf'{variable}\s*(==|!=)\s*"([^"]*)"'),
            lambda match: (match.group(2) == backend) == (match.group(1) == "=="),
        ),
        (re.compile(rf"(\w+)\s*\(\s*{variable}\s*\)"), predicate),
    ]
    try:
        return truth(text, atoms)
    except CppReadError:
        return None


def closing(shape, start):
    pairs, expected = {"(": ")", "{": "}", "[": "]"}, []
    for index in range(start, len(shape)):
        if shape[index] in pairs:
            expected.append(pairs[shape[index]])
        elif expected and shape[index] == expected[-1]:
            expected.pop()
            if not expected:
                return index
    raise CppReadError("unbalanced brackets in get_install_params()")


def install_params(code, backend, source):
    """What one build of a get_install_params() body leaves in params.repo and
    params.filename for `backend`, as C++ expressions (None when not assigned),
    or None when it throws. `code` is preprocessed and holds no comments."""
    shape = blank_literals(code)
    found = {"repo": None, "filename": None}

    def line(at):
        return code[code.rfind("\n", 0, at) + 1 :].split("\n", 1)[0].strip()

    def expect(at, char):
        at = re.compile(r"\s*").match(shape, at).end()
        if shape[at : at + 1] != char:
            raise CppReadError(f"expected `{char}` in `{line(at)}`")
        return at

    def run(at, end):
        while True:
            at = re.compile(r"\s*").match(shape, at).end()
            if at >= end:
                return None
            if re.compile(r"if\b").match(shape, at):
                arms = []
                while True:
                    opened = expect(at + 2, "(")
                    closed = closing(shape, opened)
                    brace = expect(closed + 1, "{")
                    arms.append(
                        (code[opened + 1 : closed], brace, closing(shape, brace))
                    )
                    at = arms[-1][2] + 1
                    more = re.compile(r"\s*else\b").match(shape, at)
                    if not more:
                        break
                    again = re.compile(r"\s*if\b").match(shape, more.end())
                    if again:
                        at = again.end() - 2
                        continue
                    brace = expect(more.end(), "{")
                    arms.append((None, brace, closing(shape, brace)))
                    at = arms[-1][2] + 1
                    break
                values = [
                    (
                        True
                        if text is None
                        else backend_condition(text, BACKEND_VARIABLE, backend, source)
                    )
                    for text, _, _ in arms
                ]
                if None in values:
                    if PARAMS_WRITE_RE.search(shape, arms[0][1], arms[-1][2]):
                        unread = arms[values.index(None)][0].strip()
                        raise CppReadError(
                            f"cannot tell which backends `if ({unread})` holds for, "
                            "and its branches set params.repo or params.filename"
                        )
                    continue
                for value, (_, start, stop) in zip(values, arms):
                    if value:
                        outcome = run(start + 1, stop)
                        if outcome:
                            return outcome
                        break
                continue
            stop = at
            while shape[stop] not in ";{":
                stop = closing(shape, stop) + 1 if shape[stop] in "([" else stop + 1
                if stop >= end:
                    raise CppReadError(f"cannot find the end of `{line(at)}`")
            if shape[stop] == "{":
                stop = closing(shape, stop)
                if PARAMS_WRITE_RE.search(shape, at, stop):
                    raise CppReadError(
                        f"params.repo or params.filename is set inside `{line(at)}`"
                    )
                at = stop + 1
                continue
            statement = code[at:stop].strip()
            at = stop + 1
            if re.match(r"return\b", statement):
                return "return"
            if re.match(r"throw\b", statement):
                return "throw"
            assigned = re.fullmatch(
                r"params\s*\.\s*(repo|filename)\s*=(?!=)(.*)", statement, re.S
            )
            if assigned:
                found[assigned.group(1)] = assigned.group(2).strip()
            elif PARAMS_WRITE_RE.search(blank_literals(statement)):
                raise CppReadError(f"cannot read `{statement}`")

    return None if run(1, len(code) - 1) == "throw" else found


def filename_regex(expression, tag):
    """A regex for the names a C++ filename expression can build: its string
    literals verbatim, `version` as the pinned tag, anything else as a wildcard."""
    parts = []
    for match in re.finditer(r'"((?:\\.|[^"\\])*)"|[^+"]+', expression):
        operand = match.group(0).strip()
        if match.group(1) is not None:
            parts.append(re.escape(match.group(1)))
        elif operand == "version":
            parts.append(re.escape(tag))
        elif operand and parts[-1:] != [".+"]:
            parts.append(".+")
    return "".join(parts)


def server_downloads(recipe, backend, tag, text=None):
    """{(os, arch): (repo, filename regex)}: what the server downloads for a
    backend on each build target. `text` replaces the server's source file."""
    path, function = SERVERS[recipe]
    if text is None:
        text = Path(path).read_text(encoding="utf-8")
    source = bp._without_comments(text)
    (body,) = bp.function_bodies(path, [function], source)
    downloads = {}
    for platform, macros in PLATFORMS.items():
        params = install_params(preprocess(body, macros), backend, source)
        if params is None or params["filename"] is None:
            continue
        repo = params["repo"]
        if repo is not None:
            literal = re.fullmatch(r'"([^"]*)"', repo)
            if not literal:
                raise CppReadError(f"cannot read the repo `{repo}`")
            repo = literal.group(1)
        downloads[platform] = (repo, filename_regex(params["filename"], tag))
    return downloads


def rule_drift(recipe, text=None):
    """How backend_pins.py's rules for a recipe differ from what its server
    downloads, per backend and build target. `text` replaces the server's
    source file."""
    path = SERVERS[recipe][0]
    support = {r: bp.read_support(p) for r, p in bp.DESCRIPTORS.items()}
    problems = []
    for backend, tag in VERSIONS[recipe].items():
        if bp.CONTAINER_PIN_RE.search(tag):
            continue
        served = server_downloads(recipe, backend, tag, text)
        _, repo, _, files = RULES[recipe](backend, tag, VERSIONS, support)
        for os_name in sorted({os_name for os_name, _ in PLATFORMS} | set(files)):
            where = f"{recipe}.{backend} on {os_name}"
            asked = {
                arch: download
                for (served_os, arch), download in served.items()
                if served_os == os_name
            }
            # An archive's name states its architecture.
            listed = [getattr(item, "name", item) for item in files.get(os_name, [])]
            names = {name: "arm64" if "arm64" in name else "x64" for name in listed}
            if names:
                for other in sorted({str(r) for r, _ in asked.values()} - {repo}):
                    problems.append(
                        f"{where}: {path} downloads from {other}, "
                        f"backend_pins.py checks {repo}"
                    )
            for arch, (_, pattern) in sorted(asked.items()):
                matched = {n for n in names if re.fullmatch(pattern, n)}
                if not matched:
                    problems.append(
                        f"{where}: backend_pins.py has no rule for {pattern} in {path}"
                    )
                elif arch in names.values() and arch not in {names[n] for n in matched}:
                    problems.append(
                        f"{where}: {path} downloads {pattern} on {arch}, "
                        f"which backend_pins.py names for another architecture"
                    )
            for name in sorted(names):
                if not any(re.fullmatch(p, name) for _, p in asked.values()):
                    problems.append(f"{where}: {path} names no download like {name}")
    return list(dict.fromkeys(problems))


def edit_function(recipe, *edits):
    """The server's source with regex `edits` applied once each, inside
    get_install_params() only."""
    path, function = SERVERS[recipe]
    text = bp._without_comments(Path(path).read_text(encoding="utf-8"))
    (body,) = bp.function_bodies(path, [function], text)
    edited = body
    for pattern, replacement in edits:
        edited, count = re.subn(pattern, replacement, edited)
        if count != 1:
            raise AssertionError(f"{pattern} matches {count} times in {function}")
    return text.replace(body, edited)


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

    def test_comments_and_literals_do_not_end_a_function_body(self):
        source = (
            "int before() { return 0; }\n"
            "std::string Server::get_install_params(const std::string& b) {\n"
            "    // an early } in a comment\n"
            "    /* and { another\n       one } } */\n"
            "    char brace = '}';\n"
            '    params.repo = "odd } \\" name";\n'
            "    return params;\n"
            "}\n"
            "int after() { return 1; }\n"
        )
        (body,) = bp.function_bodies("x.cpp", ["Server::get_install_params"], source)
        self.assertTrue(body.startswith("{") and body.endswith("return params;\n}"))
        self.assertIn('"odd } \\" name"', body)
        self.assertNotIn("early", body)
        self.assertNotIn("after", body)

    def test_a_digit_separator_does_not_open_a_literal(self):
        source = (
            "int f() { int a = 1'000; char c = '}'; return a; }\n"
            "int g() { return 2; }\n"
        )
        (body,) = bp.function_bodies("x.cpp", ["f"], source)
        self.assertEqual(body, "{ int a = 1'000; char c = '}'; return a; }")

    def test_comment_markers_inside_a_literal_are_kept(self):
        source = (
            'int f() { auto s = "http://x"; auto t = "/* } */"; return 1; }\n'
            "int g() { return 2; }\n"
        )
        (body,) = bp.function_bodies("x.cpp", ["f"], source)
        self.assertEqual(body, '{ auto s = "http://x"; auto t = "/* } */"; return 1; }')

    def test_a_moved_rule_function_is_an_error(self):
        with self.assertRaises(bp.PinCheckError):
            bp.function_bodies("x.cpp", ["Gone::get_install_params"], "int f() {}")

    def test_the_rules_name_what_the_servers_download(self):
        for recipe in SERVERS:
            self.assertEqual(rule_drift(recipe), [])

    def test_a_server_change_the_rules_lack_is_drift(self):
        def swap(first, second):
            return [
                (re.escape(first), "\0"),
                (re.escape(second), first),
                ("\0", second),
            ]

        cases = {
            "the CPU and CUDA repos swapped": (
                "llamacpp",
                [
                    (
                        r'(== "cuda"\) \{\s*params\.repo = ")[^"]*',
                        r"\1ggml-org/llama.cpp",
                    ),
                    (
                        r'(== "cpu"\) \{\s*params\.repo = ")[^"]*',
                        r"\1lemonade-sdk/llama.cpp",
                    ),
                ],
                "llamacpp.cpu on linux: src/cpp/server/backends/llamacpp/llamacpp_server.cpp "
                "downloads from lemonade-sdk/llama.cpp, backend_pins.py checks ggml-org/llama.cpp",
            ),
            "two backends' archives swapped": (
                "llamacpp",
                swap("-bin-win-cpu-x64.zip", "-bin-win-vulkan-x64.zip"),
                "llamacpp.cpu on windows: backend_pins.py has no rule for",
            ),
            "a backend's Windows and Linux archives swapped": (
                "llamacpp",
                swap("-bin-win-vulkan-x64.zip", "-bin-ubuntu-vulkan-x64.tar.gz"),
                "llamacpp.vulkan on windows: backend_pins.py has no rule for",
            ),
            "a backend's x64 and arm64 archives swapped": (
                "llamacpp",
                swap("-arm64.tar.xz", "-x64.tar.xz"),
                "llamacpp.cuda on linux: src/cpp/server/backends/llamacpp/llamacpp_server.cpp "
                "downloads llama",
            ),
            "the tag and the ROCm version swapped": (
                "llamacpp",
                [
                    (
                        r'version( \+ "-bin-win-rocm-" \+ )therock_ver',
                        r"therock_ver\1version",
                    )
                ],
                "llamacpp.rocm-stable on windows: backend_pins.py has no rule for",
            ),
            "the repo set for one backend only": (
                "sd-cpp",
                [
                    (r'(InstallParams params;\s*)params\.repo = "[^"]*";', r"\1"),
                    (
                        r'(== "metal"\) \{)',
                        r'\1 params.repo = "lemonade-sdk/stable-diffusion.cpp";',
                    ),
                ],
                "sd-cpp.cpu on linux: src/cpp/server/backends/sdcpp/sdcpp_server.cpp "
                "downloads from None, backend_pins.py checks lemonade-sdk/stable-diffusion.cpp",
            ),
            "two backends' conditions swapped": (
                "sd-cpp",
                swap(
                    'resolved_backend == "vulkan"', "is_cuda_backend(resolved_backend)"
                ),
                "sd-cpp.vulkan on windows: backend_pins.py has no rule for",
            ),
        }
        for case, (recipe, edits, problem) in cases.items():
            with self.subTest(case):
                found = rule_drift(recipe, edit_function(recipe, *edits))
                self.assertTrue(any(p.startswith(problem) for p in found), found)

    def test_server_code_the_reader_cannot_follow_is_named(self):
        cases = {
            "llamacpp": (
                [(re.escape('resolved_backend == "cpu"'), "use_cpu(resolved_backend)")],
                "cannot tell which backends `if (use_cpu(resolved_backend))` holds for",
            ),
            "sd-cpp": (
                [(r"#if defined\(__APPLE__\)", "#if defined(__FreeBSD__)")],
                "unknown preprocessor macro __FreeBSD__",
            ),
        }
        for recipe, (edits, message) in cases.items():
            with self.subTest(recipe):
                with self.assertRaises(CppReadError) as raised:
                    rule_drift(recipe, edit_function(recipe, *edits))
                self.assertIn(message, str(raised.exception))


class VersionsFileTests(unittest.TestCase):
    def test_a_versions_file_that_is_not_json_fails_cleanly(self):
        errors = StringIO()
        with tempfile.TemporaryDirectory() as directory:
            versions = Path(directory) / "versions.json"
            versions.write_text("{", encoding="utf-8")
            with redirect_stderr(errors):
                code = bp.main(["--versions", str(versions)])
        self.assertEqual(code, 1)
        self.assertEqual(len(errors.getvalue().splitlines()), 1)
        self.assertIn("error", errors.getvalue())


class BaseRefRunTests(unittest.TestCase):
    def run_main(self, head, base, releases):
        def show(command, **_):
            path = command[2].split(":", 1)[1]
            if base is None:  # a ref git does not know
                raise subprocess.CalledProcessError(
                    128, command, stderr="fatal: invalid object name 'BASE'.\n"
                )
            if path == bp.VERSIONS_PATH:
                stdout = json.dumps(base)
            else:
                stdout = Path(path).read_text(encoding="utf-8")
            return subprocess.CompletedProcess(command, 0, stdout=stdout)

        real_checker = bp.Checker
        output = StringIO()
        with tempfile.TemporaryDirectory() as directory:
            versions = Path(directory) / "versions.json"
            versions.write_text(json.dumps(head), encoding="utf-8")
            with patch.object(bp.subprocess, "run", show), patch.object(
                bp,
                "Checker",
                lambda data: real_checker(data, fetch=Fetcher(releases)),
            ), redirect_stdout(output), redirect_stderr(output):
                code = bp.main(["--versions", str(versions), "--base-ref", "BASE"])
        return code, output.getvalue()

    def test_an_isa_removed_from_both_catalogs_fails_the_run(self):
        head = copy.deepcopy(VERSIONS)
        head["therock"]["architectures"].remove("gfx1100")
        del head["rocm_asset_families"]["gfx1100"]
        releases = {
            ("lemonade-sdk/llamacpp-rocm", "b1300"): make_release(
                complete("llamacpp", "rocm-nightly", "b1300", versions=head)
            )
        }
        code, output = self.run_main(head, VERSIONS, releases)
        self.assertEqual(code, 1)
        self.assertIn("missing llama-b1300-ubuntu-rocm-gfx1100-x64.zip", output)
        self.assertNotIn("llamacpp.cpu", output)

    def test_an_unchanged_file_checks_nothing(self):
        code, output = self.run_main(VERSIONS, VERSIONS, {})
        self.assertEqual(code, 0)
        self.assertIn("No llamacpp or sd-cpp pin differs from BASE.", output)

    def test_only_a_release_that_lacks_something_gets_the_advice_to_repin(self):
        advice = "pin a release that holds it, or wait until the producer"
        head = copy.deepcopy(VERSIONS)
        head["sd-cpp"]["cuda"] = "master-30-0123456"
        code, output = self.run_main(head, VERSIONS, {})
        self.assertEqual(code, 1)
        self.assertIn(
            "These pins failed the check: sd-cpp.cuda = master-30-0123456 "
            "(lemonade-sdk/stable-diffusion.cpp).",
            output,
        )
        self.assertIn(advice, output)
        head = copy.deepcopy(VERSIONS)
        head["therock"]["version"] = " 10.2.0"
        code, output = self.run_main(head, VERSIONS, {})
        self.assertEqual(code, 1)
        self.assertIn(
            "These pins failed the check: llamacpp.rocm-stable = b200; "
            "sd-cpp.rocm-stable = master-20-def5678.",
            output,
        )
        self.assertNotIn(advice, output)

    def test_a_failed_git_show_is_one_line_with_what_git_said(self):
        code, output = self.run_main(VERSIONS, None, {})
        said = "fatal: invalid object name 'BASE'."
        self.assertEqual(code, 1)
        self.assertEqual(output, bp.annotate("error", f"git show failed: {said}\n"))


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

    def test_sdcpp_rejects_a_release_with_whitespace(self):
        argv = ["x", "--verify", "--release", "master-30-0123456 ", "--backends", "cpu"]
        with patch.object(sys, "argv", argv), self.assertRaises(SystemExit) as stopped:
            update_sdcpp.main()
        self.assertIn(
            "Invalid stable-diffusion.cpp release tag", str(stopped.exception)
        )

    def verify_while_github_fails(self, updater, *args):
        """What `updater` --verify exits with when every GitHub request fails."""

        def get(url, auth=True):
            raise bp.PinCheckError("cannot fetch it")

        env = {
            "LLAMACPP_RELEASE": "b100",
            "LLAMACPP_ROCM_RELEASE": "b1300",
            "LLAMACPP_LEMONADE_RELEASE": "b200",
            "GITHUB_OUTPUT": "",
        }
        with patch.dict(os.environ, env), patch.object(
            sys, "argv", ["x", "--verify", *args]
        ), patch.object(bp, "_get", get):
            with self.assertRaises(SystemExit) as stopped:
                updater.main()
        return stopped.exception.code

    def test_llamacpp_verify_names_a_failed_request_in_one_line(self):
        self.assertEqual(
            self.verify_while_github_fails(update_llamacpp),
            bp.annotate("error", "cannot fetch it"),
        )

    def test_sdcpp_verify_names_a_failed_request_in_one_line(self):
        args = ("--release", "master-30-0123456", "--backends", "cpu")
        self.assertEqual(
            self.verify_while_github_fails(update_sdcpp, *args),
            bp.annotate("error", "cannot fetch it"),
        )


if __name__ == "__main__":
    unittest.main()
