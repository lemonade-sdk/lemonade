"""Offline tests for picking and pinning the vLLM bundle of each ROCm channel."""

import contextlib
import hashlib
import http.client
import importlib.util
import io
import json
import os
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest.mock import patch

SCRIPT = Path(__file__).with_name("update_vllm_pin.py")
spec = importlib.util.spec_from_file_location("update_vllm_pin", SCRIPT)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)

REPO_VERSIONS = Path(__file__).parents[2] / module.VERSIONS_PATH
NIGHTLY = module.CHANNELS["nightly"]
STABLE = module.CHANNELS["stable"]
GPUS = module.QUALIFIED_GPUS["nightly"]


def stem(
    version="0.32.1.dev0", date="20261124", rocm="103", python="314", sha="5df63a720"
):
    return f"vllm-portable-rocm-device-all-{version}_g{sha}.d{date}.rocm{rocm}-py{python}-x64"


def digest(name):
    return hashlib.sha256(name.encode()).hexdigest()


class Host:
    """A fake CDN: an index page plus the sidecar files of each bundle."""

    def __init__(self, index_url, stems, qualified=True, extra_links=()):
        self.files = {}
        links = [f"{s}.tar.gz" for s in stems] + list(extra_links)
        self.files[index_url] = "".join(f'<a href="{l}">{l}</a><br/>\n' for l in links)
        for s in stems:
            self.files[f"{index_url}{s}.tar.gz.sha256"] = f"{digest(s)}  {s}.tar.gz\n"
            if qualified:
                for gpu in GPUS:
                    self.files[f"{index_url}{s}.qualification-{gpu}.json"] = json.dumps(
                        {"overall": "pass", "promoted": True}
                    )

    def fetch(self, url):
        return self.files.get(url)


def discover(channel, pin, host):
    with contextlib.redirect_stderr(io.StringIO()) as warnings:
        result = module.discover_channel(channel, pin, host.fetch)
    return result, warnings.getvalue()


class RankingTests(unittest.TestCase):
    def rank(self, **fields):
        return module.parse_bundle(stem(**fields)).rank

    def test_rocm_outranks_vllm_python_and_date(self):
        self.assertGreater(
            self.rank(rocm="104", version="0.32.1.dev0", python="313", date="20260101"),
            self.rank(rocm="103", version="0.40.0", python="314", date="20261231"),
        )

    def test_vllm_outranks_python_and_date(self):
        self.assertGreater(
            self.rank(version="0.34.1.dev0", python="313", date="20260101"),
            self.rank(version="0.32.1.dev1", python="314", date="20261231"),
        )

    def test_python_outranks_date(self):
        self.assertGreater(
            self.rank(python="315", date="20260101"),
            self.rank(python="314", date="20261231"),
        )

    def test_date_breaks_ties(self):
        self.assertGreater(self.rank(date="20261202"), self.rank(date="20261124"))

    def test_versions_compare_numerically(self):
        order = [
            "0.9.0",
            "0.32.1.dev0",
            "0.32.1.dev1",
            "0.32.1a1",
            "0.32.1b1",
            "0.32.1rc1",
            "0.32.1",
            "0.32.1.post1",
            "0.34.1.dev0",
            "0.100.0.dev0",
        ]
        keys = [module.version_key(v) for v in order]
        self.assertEqual(keys, sorted(keys))
        self.assertEqual(len(set(keys)), len(keys))
        self.assertEqual(module.version_key("0.32"), module.version_key("0.32.0"))

    def test_unparseable_names_are_not_bundles(self):
        for name in [
            "vllm-portable-rocm-device-all-py314-latest",
            "vllm-portable-rocm-device-all-0.32.0_rocm102-py314-x64",
            "vllm-portable-rocm-device-all-0.32.1a1.dev2_gabc.d20261124.rocm103-py314-x64",
            "vllm-portable-rocm-device-all-0.32.1.dev0_gabc.d2026112.rocm103-py314-x64",
            "vllm-portable-rocm-device-all-0.32.1.dev0_gabc.d20261124.rocm103-py314-x64;rm",
            "vllm-portable-rocm-device-all-0.32.1.dev0_gabc.d20261124.rocm1010-py314-x64",
            "vllm-portable-rocm-device-all-0.32.1.dev0_gabc.d20261124.rocm72-py314-x64",
            "vllm0.20.1-rocm7.12.0",
            "",
        ]:
            self.assertIsNone(module.parse_bundle(name), name)


class FetchTests(unittest.TestCase):
    def fetch(self, *outcomes):
        class Response:
            def __init__(self, outcome):
                self.outcome = outcome

            def __enter__(self):
                return self

            def __exit__(self, *_):
                return False

            def read(self):
                if isinstance(self.outcome, Exception):
                    raise self.outcome
                return self.outcome

        def urlopen(url, timeout):
            outcome = outcomes[min(len(calls), len(outcomes) - 1)]
            calls.append(url)
            if isinstance(outcome, urllib.error.HTTPError):
                raise outcome
            return Response(outcome)

        calls = []
        with patch.object(module.urllib.request, "urlopen", urlopen), patch.object(
            module.time, "sleep"
        ):
            return module.fetch("https://example.invalid/x"), len(calls)

    def http_error(self, code):
        return urllib.error.HTTPError("https://example.invalid/x", code, "", {}, None)

    def test_returns_the_body(self):
        self.assertEqual(self.fetch(b"hello"), ("hello", 1))

    def test_404_is_missing_without_a_retry(self):
        self.assertEqual(self.fetch(self.http_error(404)), (None, 1))

    def test_403_is_retried_before_it_counts_as_missing(self):
        self.assertEqual(self.fetch(self.http_error(403)), (None, 3))
        self.assertEqual(self.fetch(self.http_error(403), b"ok"), ("ok", 2))

    def test_broken_read_is_retried_then_counts_as_missing(self):
        for error in (
            http.client.IncompleteRead(b""),
            ConnectionResetError(),
            TimeoutError(),
            b"\xff\xfe",
        ):
            self.assertEqual(self.fetch(error), (None, 3), error)
            self.assertEqual(self.fetch(error, b"ok"), ("ok", 2), error)


class DiscoverTests(unittest.TestCase):
    def test_picks_highest_rank_not_newest_upload(self):
        pin = stem(date="20261124")
        best = stem(version="0.34.1.dev0", date="20261202", sha="62d4bc3c7")
        host = Host(
            NIGHTLY,
            [
                pin,
                stem(date="20261202"),
                best,
                stem(version="0.32.1.dev1", date="20261203", sha="25f4ec829"),
            ],
            extra_links=["vllm-portable-rocm-device-all-py314-latest.tar.gz"],
        )
        (found, sha256), warnings = discover("nightly", pin, host)
        self.assertEqual(found, best)
        self.assertEqual(sha256, digest(best))
        self.assertNotIn("latest", warnings)

    def test_never_moves_backwards(self):
        pin = stem(version="0.34.1.dev0", date="20261202")
        host = Host(NIGHTLY, [pin, stem(version="0.32.1.dev0", date="20261210")])
        (found, sha256), warnings = discover("nightly", pin, host)
        self.assertEqual((found, sha256), ("", ""))
        self.assertIn("ranks below the current pin", warnings)

    def test_lower_rocm_token_never_wins(self):
        pin = stem(rocm="102", date="20261204")
        host = Host(STABLE, [pin, stem(rocm="101", version="0.40.0", date="20270101")])
        (found, _), warnings = discover("stable", pin, host)
        self.assertEqual(found, "")
        self.assertIn("ranks below the current pin", warnings)

    def test_unchanged_pin_is_kept(self):
        pin = stem()
        self.assertEqual(discover("nightly", pin, Host(NIGHTLY, [pin]))[0], ("", ""))

    def test_nightly_needs_every_gpu_qualified(self):
        pin, good, bad = stem(), stem(date="20261201"), stem(date="20261202")
        host = Host(NIGHTLY, [pin, good, bad])
        for record in (
            '{"overall": "pass", "promoted": false}',
            '{"overall": "fail", "promoted": true}',
            '{"overall": "pass", "promoted": 1}',
            '{"overall": "pass"}',
            "[]",
            "null",
            "not json",
            None,
        ):
            for gpu in GPUS:
                url = f"{NIGHTLY}{bad}.qualification-{gpu}.json"
                passing = host.files[url]
                host.files[url] = record
                (found, _), warnings = discover("nightly", pin, host)
                self.assertEqual(found, good, (gpu, record))
                self.assertIn("not qualified", warnings)
                host.files[url] = passing
        self.assertEqual(GPUS, ("gfx1151", "gfx942", "gfx950"))
        self.assertEqual(discover("nightly", pin, host)[0], (bad, digest(bad)))

    def test_stable_does_not_need_qualification_files(self):
        pin, newer = stem(rocm="102", date="20261204"), stem(
            rocm="103", date="20270301"
        )
        host = Host(STABLE, [pin, newer], qualified=False)
        self.assertEqual(discover("stable", pin, host)[0], (newer, digest(newer)))

    def test_bundle_without_usable_sha256_is_skipped(self):
        pin, good, bad = stem(), stem(date="20261201"), stem(date="20261202")
        host = Host(NIGHTLY, [pin, good, bad])
        for sidecar in (
            None,
            "",
            "abc  x.tar.gz",
            f"{digest(bad)}  other.tar.gz",
            f"{'A' * 64}  {bad}.tar.gz",
            f"{digest(bad)}",
        ):
            host.files[f"{NIGHTLY}{bad}.tar.gz.sha256"] = sidecar
            (found, _), warnings = discover("nightly", pin, host)
            self.assertEqual(found, good, sidecar)
            self.assertIn("no usable .sha256", warnings)

    def test_rejected_bundle_gives_way_to_the_next_one(self):
        pin, good, bad = stem(), stem(date="20261201"), stem(version="0.34.1.dev0")
        host = Host(NIGHTLY, [pin, good, bad])
        self.assertEqual(discover("nightly", pin, host)[0], (bad, digest(bad)))
        with patch.object(module, "REJECTED_STEMS", frozenset({bad})):
            (found, _), warnings = discover("nightly", pin, host)
        self.assertEqual(found, good)
        self.assertIn("failed validation before", warnings)

    def test_index_without_any_bundle_fails(self):
        for links in ((), ("vllm-portable-rocm-device-all-latest.tar.gz",)):
            with self.assertRaises(SystemExit):
                discover("nightly", stem(), Host(NIGHTLY, [], extra_links=links))

    def test_unreachable_index_keeps_pin(self):
        pin = stem()
        empty = Host(NIGHTLY, [])
        del empty.files[NIGHTLY]
        result, warnings = discover("nightly", pin, empty)
        self.assertEqual(result, ("", ""))
        self.assertIn("could not read", warnings)

    def test_unparseable_current_pin_keeps_pin(self):
        host = Host(NIGHTLY, [stem()])
        result, warnings = discover("nightly", "vllm0.20.1-rocm7.12.0", host)
        self.assertEqual(result, ("", ""))
        self.assertIn("not a dated bundle name", warnings)

    def test_unknown_file_names_are_reported_not_pinned(self):
        pin = stem()
        host = Host(
            NIGHTLY, [pin], extra_links=["vllm-portable-rocm-device-all-9.9.9.tar.gz"]
        )
        result, warnings = discover("nightly", pin, host)
        self.assertEqual(result, ("", ""))
        self.assertIn("ignoring 'vllm-portable-rocm-device-all-9.9.9'", warnings)

    def test_channels_read_their_own_host(self):
        pin, newer = stem(), stem(date="20261210")
        host = Host(NIGHTLY, [pin, newer])
        self.assertEqual(discover("nightly", pin, host)[0][0], newer)
        self.assertEqual(discover("stable", pin, host)[0], ("", ""))


class WriteTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "versions.json"
        self.stable, self.nightly = stem(rocm="102", date="20261204"), stem()
        self.data = {
            "checksums": {
                "vllm": {
                    "rocm-stable": {
                        self.stable: {f"{self.stable}.tar.gz": "sha256:" + "a" * 64}
                    },
                    "rocm-nightly": {
                        self.nightly: {f"{self.nightly}.tar.gz": "sha256:" + "b" * 64}
                    },
                }
            },
            "vllm": {
                "comment": "c",
                "rocm-stable": self.stable,
                "rocm-nightly": self.nightly,
            },
        }
        self.path.write_bytes((json.dumps(self.data, indent=2) + "\n").encode("utf-8"))
        patcher = patch.object(module, "VERSIONS_PATH", str(self.path))
        patcher.start()
        self.addCleanup(patcher.stop)

    def write(self, *args):
        with contextlib.redirect_stdout(io.StringIO()):
            module.write(*args)
        return json.loads(self.path.read_text(encoding="utf-8"))

    def test_updates_one_channel_and_leaves_the_other(self):
        newer = stem(date="20261210")
        data = self.write("nightly", newer, "c" * 64)
        self.assertEqual(data["vllm"]["rocm-nightly"], newer)
        self.assertEqual(
            data["checksums"]["vllm"]["rocm-nightly"],
            {newer: {f"{newer}.tar.gz": "sha256:" + "c" * 64}},
        )
        self.assertEqual(data["vllm"]["rocm-stable"], self.stable)
        self.assertEqual(
            data["checksums"]["vllm"]["rocm-stable"],
            self.data["checksums"]["vllm"]["rocm-stable"],
        )
        self.assertEqual(data["vllm"]["comment"], "c")

    def test_rewriting_the_same_pin_changes_nothing(self):
        before = self.path.read_bytes()
        self.write("stable", self.stable, "a" * 64)
        self.assertEqual(self.path.read_bytes(), before)

    def test_rejects_bad_input(self):
        for args in [
            ("preview", stem(), "c" * 64),
            ("nightly", "vllm-portable-rocm-device-all-py314-latest", "c" * 64),
            ("nightly", stem(), "C" * 64),
            ("nightly", stem(), "c" * 63),
        ]:
            with self.assertRaises(SystemExit, msg=args):
                self.write(*args)
        self.assertEqual(json.loads(self.path.read_text(encoding="utf-8")), self.data)

    def test_refuses_to_create_a_missing_pin(self):
        del self.data["vllm"]["rocm-nightly"]
        self.path.write_text(json.dumps(self.data), encoding="utf-8")
        with self.assertRaises(SystemExit):
            self.write("nightly", stem(), "c" * 64)


class ValidatedTests(unittest.TestCase):
    def verdict(self, content):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "results.json"
            if content is not None:
                path.write_text(content, encoding="utf-8")
            return module.validated(str(path), "nightly", stem())

    def test_passes_only_when_every_model_ran_that_bundle_on_the_gpu(self):
        ok = {
            "model": "m",
            "pass": True,
            "gpu": "PASS",
            "label": "rocm-nightly",
            "pin": stem(),
        }
        self.assertTrue(self.verdict(json.dumps([ok])))
        self.assertTrue(self.verdict(json.dumps([ok, ok])))
        for bad in [
            None,
            "",
            "not json",
            "[]",
            "null",
            json.dumps(ok),
            json.dumps([ok, {**ok, "pass": False}]),
            json.dumps([{**ok, "gpu": "FAIL"}]),
            json.dumps([{**ok, "gpu": "N/A"}]),
            json.dumps([{k: v for k, v in ok.items() if k != "gpu"}]),
            json.dumps([{**ok, "pass": 1}]),
            json.dumps([{**ok, "label": "rocm-stable"}]),
            json.dumps([{**ok, "pin": stem(date="20261201")}]),
            json.dumps([{**ok, "pin": None}]),
            json.dumps([{k: v for k, v in ok.items() if k != "pin"}]),
            json.dumps([ok, "x"]),
        ]:
            self.assertFalse(self.verdict(bad), bad)


class CommittedPinTests(unittest.TestCase):
    """lemond refuses a vLLM bundle whose SHA-256 is not pinned under its channel."""

    def test_each_channel_pin_is_a_dated_bundle_with_its_checksum(self):
        data = json.loads(REPO_VERSIONS.read_text(encoding="utf-8"))
        self.assertEqual(
            {k for k in data["vllm"] if k != "comment"},
            {f"rocm-{channel}" for channel in module.CHANNELS},
        )
        for channel in module.CHANNELS:
            pin = data["vllm"][f"rocm-{channel}"]
            self.assertIsNotNone(module.parse_bundle(pin), pin)
            self.assertEqual(list(data["checksums"]["vllm"][f"rocm-{channel}"]), [pin])
            checksum = data["checksums"]["vllm"][f"rocm-{channel}"][pin][
                f"{pin}.tar.gz"
            ]
            self.assertRegex(checksum, r"^sha256:[0-9a-f]{64}$")
        self.assertEqual(
            set(data["checksums"]["vllm"]),
            {f"rocm-{channel}" for channel in module.CHANNELS},
        )


class DiscoverAllTests(unittest.TestCase):
    def test_reads_each_channel_pin_from_backend_versions(self):
        stable, nightly = stem(rocm="102", date="20261204"), stem()
        newer = stem(date="20261210")
        host = Host(NIGHTLY, [nightly, newer])
        host.files.update(Host(STABLE, [stable], qualified=False).files)
        with tempfile.TemporaryDirectory() as directory:
            path = os.path.join(directory, "versions.json")
            Path(path).write_text(
                json.dumps({"vllm": {"rocm-stable": stable, "rocm-nightly": nightly}}),
                encoding="utf-8",
            )
            with patch.object(
                module, "VERSIONS_PATH", path
            ), contextlib.redirect_stderr(io.StringIO()):
                result = module.discover(host.fetch)
        self.assertEqual(
            result, {"stable": ("", ""), "nightly": (newer, digest(newer))}
        )


if __name__ == "__main__":
    unittest.main()
