import copy
import hashlib
import json
import tempfile
import unittest
import zipfile
from pathlib import Path

from tools import thenoise_rocm_profile as profile_tool

from test.test_sglang_rocm_profile import fixture_profile, write_wheel

FIXTURES = (
    Path(__file__).resolve().parent / "cpp" / "fixtures" / "thenoise_profiles.json"
)
GLUE_FILE = "lemonade_triton_hip/hip_utils.cpython-314-x86_64-linux-gnu.so"

BUILD_SCRIPT = """\
gfx110_devices="device-gfx1100,device-gfx1101"
gfx115_devices="device-gfx1150,device-gfx1151"
PYVER="${PYVER:-3.14}"
TORCH_VER="${TORCH_VER:-2.14.0+rocm10.3.0}"
TORCHVISION_VER="${TORCHVISION_VER:-0.29.0+rocm10.3.0}"
TORCH_INDEX="${TORCH_INDEX:-https://repo.example.invalid/whl/}"
COMFY_WHEEL="${COMFY_KITCHEN_ROCM_WHEEL:-https://h.example.invalid/comfy.whl}"
"""


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class SharedProfileCaseTests(unittest.TestCase):
    """The release tool must never pin a profile Lemonade refuses, nor refuse one it takes."""

    def setUp(self):
        self.fixtures = json.loads(FIXTURES.read_text())

    def check(self, case):
        profile_tool.check_profile(
            fixture_profile(self.fixtures["valid"], case), case.get("local", False)
        )

    def test_accepts_what_lemonade_accepts(self):
        for case in self.fixtures["accepted"]:
            with self.subTest(case["label"]):
                self.check(case)

    def test_rejects_what_lemonade_rejects(self):
        for case in self.fixtures["rejected"]:
            with self.subTest(case["label"]):
                with self.assertRaises(profile_tool.ProfileError):
                    self.check(case)

    def test_the_resource_covers_every_target(self):
        resource = json.loads(profile_tool.RESOURCE.read_text())
        self.assertEqual(set(resource["targets"]), profile_tool.TARGETS)


class WheelDirectoryTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.dist = Path(self.temp.name) / "dist"
        self.dist.mkdir()
        self.profile = copy.deepcopy(json.loads(FIXTURES.read_text())["valid"])
        self.triton = self.profile["expect"]["triton"]

    def tearDown(self):
        self.temp.cleanup()

    def make_dist(self, glue_files=None, thenoise_requires=("numpy", "torch")):
        built = [
            write_wheel(
                *(
                    self.dist,
                    "thenoise",
                    "0.21.0",
                    "py3-none-any",
                    {"thenoise.py": b""},
                ),
                requires=thenoise_requires,
            ),
            write_wheel(self.dist, "rocm", "10.3.0", "py3-none-any", {"r.py": b""}),
            profile_tool.write_wheel(
                *(
                    self.dist,
                    profile_tool.GLUE,
                    self.triton,
                    "cp314-cp314-linux_x86_64",
                ),
                {GLUE_FILE: b"\x7fELF"} if glue_files is None else glue_files,
                (f"Requires-Dist: triton=={self.triton}",),
            ),
        ]
        local = [profile_tool.local_wheel(path) for path in built]
        names = {entry["name"] for entry in local}
        remote = [p for p in self.profile["packages"] if p["name"] not in names]
        self.profile["packages"] = remote + local
        profile_tool.write_dist(self.dist, self.profile, "https://h.example.invalid/r/")

    def assert_rejected(self, fragment):
        with self.assertRaises(profile_tool.ProfileError) as caught:
            profile_tool.check_dist(self.dist)
        self.assertIn(fragment, str(caught.exception))

    def test_valid_directory_passes(self):
        self.make_dist()
        self.assertEqual(profile_tool.check_dist(self.dist)["target"], "gfx1151")

    def test_published_profile_names_every_wheel_by_url(self):
        self.make_dist()
        published = json.loads(
            (self.dist / "lemonade-profile-gfx1151.json").read_text()
        )
        resource = self.dist / "resource.json"
        resource.write_text(json.dumps({"targets": {"gfx1151": {"profile": None}}}))
        fetched = []
        profile_tool.pin(published, True, resource, fetched.append)
        self.assertEqual(len(fetched), 8)
        self.assertEqual(
            json.loads(resource.read_text())["targets"]["gfx1151"],
            {"profile": published},
        )

    def test_changed_wheel_is_rejected(self):
        self.make_dist()
        with next(self.dist.glob("thenoise-*.whl")).open("ab") as stream:
            stream.write(b"x")
        self.assert_rejected("does not match SHA256SUMS")

    def test_missing_dependency_is_rejected(self):
        self.make_dist(thenoise_requires=("fastapi",))
        self.assert_rejected("requires ['fastapi']")

    def test_glue_wheel_without_glue_is_rejected(self):
        self.make_dist(glue_files={"lemonade_triton_hip/__init__.py": b""})
        self.assert_rejected("no prebuilt hip_utils")

    def test_written_wheel_records_its_files(self):
        self.make_dist()
        with zipfile.ZipFile(next(self.dist.glob("lemonade_triton_hip-*"))) as wheel:
            record = next(n for n in wheel.namelist() if n.endswith("/RECORD"))
            listed = {
                line.split(",")[0] for line in wheel.read(record).decode().splitlines()
            }
            self.assertEqual(listed, set(wheel.namelist()))


class BuildInputTests(unittest.TestCase):
    def check_launcher(self, lines):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "build-scripts/thenoise-launcher"
            path.parent.mkdir()
            path.write_text("".join(f"        {line}\n" for line in lines))
            profile_tool.check_launcher(Path(temp))

    def test_launcher_variables_must_be_known_to_lemonade(self):
        known = json.loads(FIXTURES.read_text())["launcher_env"]
        self.assertEqual(profile_tool.LAUNCHER_ENV, known)
        launcher = ["export LD_LIBRARY_PATH", 'export CC="$CLANG"']
        launcher += [f"export {name}={value}" for name, value in known.items()]
        self.check_launcher(launcher)
        for changed in (
            launcher[:-1],
            [*launcher, "export HSA_ENABLE_SDMA=0"],
            [*launcher[:-1], "export TRITON_DEFAULT_FP_FUSION=0"],
        ):
            with self.subTest(changed[-1]):
                with self.assertRaises(profile_tool.ProfileError):
                    self.check_launcher(changed)

    def pins(self, script):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "build-scripts/build_portable.sh"
            path.parent.mkdir()
            path.write_text(script)
            return profile_tool.script_pins(Path(temp))

    def test_versions_come_from_the_build_script(self):
        pins = self.pins(BUILD_SCRIPT)
        self.assertEqual(pins["TORCH_VER"], "2.14.0+rocm10.3.0")
        self.assertEqual(pins["COMFY_WHEEL"], "https://h.example.invalid/comfy.whl")
        self.assertEqual(profile_tool.device_extras("gfx1151", pins), "device-gfx1151")
        self.assertEqual(
            profile_tool.device_extras("gfx110X", pins), "device-gfx1100,device-gfx1101"
        )
        with self.assertRaises(profile_tool.ProfileError):
            profile_tool.device_extras("gfx120X", pins)

    def test_missing_version_is_reported(self):
        with self.assertRaises(profile_tool.ProfileError) as caught:
            self.pins(BUILD_SCRIPT.replace("TORCH_INDEX=", "INDEX="))
        self.assertIn("TORCH_INDEX", str(caught.exception))

    def test_released_wheel_must_be_of_the_checkouts_version(self):
        with tempfile.TemporaryDirectory() as temp:
            source, out = Path(temp) / "source", Path(temp) / "out"
            source.mkdir()
            out.mkdir()
            (source / "pyproject.toml").write_text('[project]\nversion = "0.21.0"\n')
            wheel = Path(temp) / "thenoise-0.21.0-py3-none-any.whl"
            wheel.write_bytes(b"released")
            taken = profile_tool.released_wheel(source, wheel, out)
            self.assertEqual(taken, out / wheel.name)
            self.assertEqual(taken.read_bytes(), b"released")
            other = wheel.rename(wheel.with_name("thenoise-0.20.1-py3-none-any.whl"))
            with self.assertRaises(profile_tool.ProfileError):
                profile_tool.released_wheel(source, other, out)

    def test_glibc_floor_follows_the_lowest_tag_of_a_wheel(self):
        url = "https://h.example.invalid/a-1-cp314-cp314-manylinux2014_x86_64.manylinux_2_17_x86_64"
        self.assertEqual(profile_tool.tagged_glibc(url + ".whl"), "2.17")
        self.assertEqual(
            profile_tool.tagged_glibc(url + ".manylinux_2_28_x86_64.whl"), "2.17"
        )
        self.assertEqual(
            profile_tool.tagged_glibc(
                "https://h/a-1-py3-none-manylinux_2_28_x86_64.whl"
            ),
            "2.28",
        )

    def test_shared_versions_leave_out_rocm_builds(self):
        shared = profile_tool.shared_versions()
        self.assertTrue(shared)
        self.assertNotIn("torch", shared)


if __name__ == "__main__":
    unittest.main()
