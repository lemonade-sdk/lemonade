import base64
import copy
import hashlib
import json
import tempfile
import unittest
import zipfile
from pathlib import Path

from tools import sglang_rocm_profile as profile_tool

TARGET = "gfx1151"
TORCH = "2.11.0+rocm10.0.0"
ROCM_INDEX = "https://rocm.example.invalid/whl"
SGLANG = f"1.0.0+lemonade.{TARGET}.g16f6c248.rocm100"
KERNEL = f"0.4.12+lemonade.{TARGET}.g16f6c248.rocm100"
CORE = "aiter/jit/module_aiter_core.cpython-312-x86_64-linux-gnu.so"
COMMON_OPS = "sgl_kernel/common_ops.cpython-312-x86_64-linux-gnu.so"
FIXTURES = Path(__file__).resolve().parent / "cpp" / "fixtures" / "sglang_profiles.json"


def record_hash(data):
    digest = hashlib.sha256(data).digest()
    return "sha256=" + base64.urlsafe_b64encode(digest).rstrip(b"=").decode()


def write_wheel(directory, name, version, tag, files, requires=()):
    dist = name.replace("-", "_")
    info = f"{dist}-{version}.dist-info"
    metadata = f"Metadata-Version: 2.1\nName: {name}\nVersion: {version}\n"
    metadata += "Classifier: one\nClassifier: two\n"
    metadata += "".join(f"Requires-Dist: {r}\n" for r in requires)
    members = dict(files)
    members[f"{info}/METADATA"] = metadata.encode()
    members[f"{info}/WHEEL"] = f"Wheel-Version: 1.0\nTag: {tag}\n".encode()
    record = "".join(f"{k},{record_hash(v)},{len(v)}\n" for k, v in members.items())
    path = directory / f"{dist}-{version}-{tag}.whl"
    with zipfile.ZipFile(path, "w") as wheel:
        for member, data in members.items():
            wheel.writestr(member, data)
        wheel.writestr(f"{info}/RECORD", record + f"{info}/RECORD,,\n")
    return path


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def remote(name, version, url):
    return {
        "name": name,
        "version": version,
        "url": url,
        "sha256": "a" * 64,
        "size": 10,
    }


def fixture_profile(valid, case):
    """Apply a case of test/cpp/fixtures/sglang_profiles.json, as the C++ test does."""

    def locate(document, pointer):
        parts = pointer.lstrip("/").split("/")
        for part in parts[:-1]:
            document = document[int(part) if isinstance(document, list) else part]
        last = parts[-1]
        return document, int(last) if isinstance(document, list) else last

    profile = copy.deepcopy(valid)
    for pointer, value in case.get("set", {}).items():
        parent, key = locate(profile, pointer)
        parent[key] = value
    for pointer in case.get("remove", []):
        parent, key = locate(profile, pointer)
        del parent[key]
    if "add_package" in case:
        profile["packages"].append(case["add_package"])
    return profile


class SharedProfileCaseTests(unittest.TestCase):
    """The release tool must never pin a profile Lemonade refuses, nor refuse one it takes."""

    def setUp(self):
        self.fixtures = json.loads(FIXTURES.read_text())

    def test_accepts_what_lemonade_accepts(self):
        for case in self.fixtures["accepted"]:
            with self.subTest(case["label"]):
                profile_tool.check_profile(
                    fixture_profile(self.fixtures["valid"], case),
                    case.get("local", False),
                )

    def test_rejects_what_lemonade_rejects(self):
        for case in self.fixtures["rejected"]:
            with self.subTest(case["label"]):
                with self.assertRaises(profile_tool.ProfileError):
                    profile_tool.check_profile(
                        fixture_profile(self.fixtures["valid"], case),
                        case.get("local", False),
                    )


class SGLangProfileTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.dist = self.root / "dist"
        self.dist.mkdir()
        self.remote = [
            remote("numpy", "2.2.6", "https://files.pythonhosted.org/numpy.whl"),
            remote("torch", TORCH, f"{ROCM_INDEX}/torch-2.11.0%2Brocm10.0.0.whl"),
        ]

    def tearDown(self):
        self.temp.cleanup()

    def make_dist(
        self,
        kernel_blob=None,
        aiter_core=True,
        sglang_requires=("numpy",),
        tag="cp312-cp312-linux_x86_64",
    ):
        sglang = write_wheel(
            self.dist,
            "sglang",
            SGLANG,
            tag,
            {"sglang/__init__.py": b""},
            requires=[*sglang_requires, 'pytest; extra == "test"'],
        )
        blob = b"\x7fELF amdgcn-amd-amdhsa--" + TARGET.encode()
        kernel = write_wheel(
            self.dist,
            "sglang-kernel",
            KERNEL,
            tag,
            {COMMON_OPS: blob if kernel_blob is None else kernel_blob},
        )
        aiter_files = {"aiter/__init__.py": b""}
        if aiter_core:
            aiter_files[CORE] = b"\x7fELF"
        aiter = write_wheel(
            self.dist, "amd-aiter", "0.0.0+lemonade.gfx1151.g09497204", tag, aiter_files
        )
        rocm = write_wheel(
            self.dist, "rocm", "10.0.0", "py3-none-any", {"rocm_sdk/__init__.py": b""}
        )
        plugin = write_wheel(
            self.dist,
            "lemonade-sglang-rocm",
            "0.1.0",
            "py3-none-any",
            {"lemonade_sglang_rocm/__init__.py": b""},
            requires=["sglang"],
        )
        self.built = [sglang, kernel, aiter, rocm, plugin]
        self.manifest = {
            "target": TARGET,
            "source": "16f6c2486550c81cb373efd13c5e02c74035cb1f",
            "aiter": "09497204a230a265b419f27965563ed5325c9562",
            "glibc": "2.39",
            "torch": TORCH,
            "hip": "7.15.26333",
            "cxx11_abi": True,
            "hardware_tested": False,
            "wheels": {
                p.name: {"sha256": sha256(p), "bytes": p.stat().st_size}
                for p in self.built
            },
        }
        versions = {"sglang": SGLANG, "sglang-kernel": KERNEL}
        self.profile = {
            "schema_version": 1,
            "id": "sglang-test-rocm10.0.0",
            "target": TARGET,
            "python": "3.12.13",
            "min_glibc": "2.39",
            "sglang_source": "https://github.com/sgl-project/sglang/tree/16f6c2486550c81cb373efd13c5e02c74035cb1f",
            "hardware_tested": False,
            "expect": {
                **versions,
                "torch": TORCH,
                "hip": "7.15.26333",
                "cxx11_abi": True,
                "aiter": True,
            },
            "packages": [
                {
                    "name": profile_tool.normalize(p.name.split("-")[0]),
                    "version": p.name.split("-")[1],
                    "url": p.name,
                    "sha256": sha256(p),
                    "size": p.stat().st_size,
                }
                for p in self.built
            ]
            + self.remote,
        }
        self.finish()

    def finish(self):
        (self.dist / "manifest.json").write_text(json.dumps(self.manifest))
        (self.dist / "lemonade-profile.json").write_text(json.dumps(self.profile))
        lines = [
            f"{sha256(p)}  ./{p.name}"
            for p in sorted(self.dist.iterdir())
            if p.name != "SHA256SUMS"
        ]
        (self.dist / "SHA256SUMS").write_text("\n".join(lines) + "\n")

    def package(self, name):
        return next(p for p in self.profile["packages"] if p["name"] == name)

    def assert_rejected(self, fragment):
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.check_dist(self.dist)
        self.assertIn(fragment, str(caught.exception))

    def test_valid_wheel_directory_passes(self):
        self.make_dist()
        profile, manifest = profile_tool.check_dist(self.dist)
        self.assertEqual(profile["id"], "sglang-test-rocm10.0.0")
        self.assertEqual(manifest["target"], TARGET)
        self.assertIn("7 wheels", profile_tool.summary(profile))

    def test_changed_file_is_rejected(self):
        self.make_dist()
        with self.built[0].open("ab") as stream:
            stream.write(b"x")
        self.assert_rejected("does not match SHA256SUMS")

    def test_unlisted_wheel_is_rejected(self):
        self.make_dist()
        write_wheel(self.dist, "extra", "1.0", "py3-none-any", {})
        self.assert_rejected("missing from SHA256SUMS")

    def test_profile_must_pin_the_built_wheels(self):
        self.make_dist()
        self.package("sglang")["sha256"] = "b" * 64
        self.finish()
        self.assert_rejected("does not pin")

    def test_kernel_for_another_target_is_rejected(self):
        self.make_dist(kernel_blob=b"\x7fELF amdgcn-amd-amdhsa--gfx942")
        self.assert_rejected(f"no {TARGET} code")

    def test_wheel_for_another_platform_or_abi_is_rejected(self):
        for tag in ("cp312-cp312-macosx_10_9_x86_64", "cp312-cp311-linux_x86_64"):
            with self.subTest(tag):
                for wheel in self.dist.iterdir():
                    wheel.unlink()
                self.make_dist(tag=tag)
                self.assert_rejected("not a CPython 3.12 Linux x86_64 wheel")

    def test_manylinux_and_abi3_wheels_pass(self):
        self.make_dist(tag="cp312-abi3-manylinux_2_28_x86_64.manylinux2014_x86_64")
        profile_tool.check_dist(self.dist)

    def test_manifest_that_is_not_an_object_is_rejected(self):
        self.make_dist()
        self.manifest = []
        self.finish()
        self.assert_rejected("manifest.json")

    def test_aiter_without_prebuilt_core_is_rejected(self):
        self.make_dist(aiter_core=False)
        self.assert_rejected("module_aiter_core")

    def test_missing_dependency_is_rejected(self):
        self.make_dist(sglang_requires=("numpy", "requests"))
        self.assert_rejected("requests")

    def test_glibc_floor_must_match_the_build(self):
        self.make_dist()
        self.profile["min_glibc"] = "2.35"
        self.finish()
        self.assert_rejected("min_glibc")

    def test_local_file_not_built_here_is_rejected(self):
        self.make_dist()
        self.profile["packages"].append(
            remote("six", "1.0", "six-1.0-py3-none-any.whl")
        )
        self.finish()
        self.assert_rejected("not built here")

    def test_pypi_torch_is_rejected(self):
        self.make_dist()
        self.package("torch")["url"] = "https://files.pythonhosted.org/torch.whl"
        self.finish()
        self.assert_rejected("from PyPI")

    def test_cuda_dependency_is_rejected(self):
        self.make_dist()
        self.profile["packages"].append(
            remote("nvidia-nccl-cu12", "2.21", "https://h.invalid/nccl.whl")
        )
        self.finish()
        self.assert_rejected("CUDA package")

    def test_pin_downloads_every_wheel_and_writes_the_resource(self):
        self.make_dist()
        published = json.loads(json.dumps(self.profile))
        for entry in published["packages"]:
            if "/" not in entry["url"]:
                entry["url"] = (
                    "https://github.com/o/r/releases/download/t/" + entry["url"]
                )
        resource = self.root / "profiles.json"
        resource.write_text(
            json.dumps(
                {"targets": {TARGET: {"profile": None, "missing": ["a release"]}}}
            )
        )
        fetched = []
        profile_tool.pin(published, True, resource, fetched.append)
        self.assertEqual(len(fetched), len(published["packages"]))
        written = json.loads(resource.read_text())["targets"][TARGET]
        self.assertEqual(written, {"profile": published})

    def test_pin_refuses_local_file_names(self):
        self.make_dist()
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.pin(self.profile, False, fetch=lambda entry: None)
        self.assertIn("https", str(caught.exception))

    def test_pin_reports_a_download_mismatch(self):
        self.make_dist()
        published = json.loads(json.dumps(self.profile))
        published["packages"] = [p for p in published["packages"] if "/" in p["url"]]
        published["packages"] += [
            remote(n, v, f"https://h.invalid/{n.replace('-', '_')}.whl")
            for n, v in (
                ("sglang", SGLANG),
                ("sglang-kernel", KERNEL),
                ("amd-aiter", "0.1"),
                ("lemonade-sglang-rocm", "0.1.0"),
            )
        ]

        def mismatch(entry):
            raise profile_tool.ProfileError(f"{entry['url']}: downloaded SHA-256")

        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.pin(published, False, fetch=mismatch)
        self.assertIn("downloaded SHA-256", str(caught.exception))

    def test_pin_refuses_an_entry_that_names_another_wheel(self):
        self.make_dist()
        published = json.loads(json.dumps(self.profile))
        for entry in published["packages"]:
            if "/" not in entry["url"]:
                entry["url"] = "https://h.invalid/" + entry["url"]
        published["packages"][-1]["url"] = "https://h.invalid/six-1.0-py3-none-any.whl"
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.pin(published, False, fetch=lambda entry: None)
        self.assertIn("points at the wheel six-1.0", str(caught.exception))

    def test_download_stops_past_the_pinned_size(self):
        oversized = self.root / "big.whl"
        oversized.write_bytes(b"x" * 64)
        entry = remote("big", "1.0", oversized.as_uri())
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.verify_download(entry)
        self.assertIn("more than the pinned 10 bytes", str(caught.exception))

    def test_pin_refuses_a_profile_without_the_plugin(self):
        self.make_dist()
        published = json.loads(json.dumps(self.profile))
        published["packages"] = [
            p for p in published["packages"] if p["name"] != "lemonade-sglang-rocm"
        ]
        for entry in published["packages"]:
            if "/" not in entry["url"]:
                entry["url"] = "https://h.invalid/" + entry["url"]
        resource = self.root / "profiles.json"
        resource.write_text(json.dumps({"targets": {TARGET: {"profile": None}}}))
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.pin(published, True, resource, fetch=lambda entry: None)
        self.assertIn("lemonade-sglang-rocm", str(caught.exception))
        self.assertIsNone(
            json.loads(resource.read_text())["targets"][TARGET]["profile"]
        )

    def test_cli_reports_errors_without_traceback(self):
        self.make_dist(aiter_core=False)
        self.assertEqual(profile_tool.main(["check", str(self.dist)]), 1)


if __name__ == "__main__":
    unittest.main()
