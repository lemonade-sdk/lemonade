"""Offline tests for picking and pinning the vLLM bundle of each ROCm channel."""

import contextlib
import hashlib
import http.client
import importlib.util
import io
import json
import os
import subprocess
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


class Response:
    """What urlopen gives back: a body for a GET, headers for a HEAD."""

    status = 200

    def __init__(self, outcome):
        self.headers = outcome if isinstance(outcome, dict) else {}
        self.body = outcome if isinstance(outcome, bytes) else b""

    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False

    def read(self):
        return self.body


class RequestTests(unittest.TestCase):
    URL = "https://example.invalid/x"

    def request(self, ask, *outcomes, **options):
        """(what `ask` returns or the Unreachable it raises, the method of each
        try). An outcome is an exception to raise or what a Response is made of."""

        def urlopen(query, timeout):
            outcome = outcomes[min(len(methods), len(outcomes) - 1)]
            methods.append(query.get_method())
            self.assertEqual((query.full_url, timeout), (self.URL, 60))
            if isinstance(outcome, Exception):
                raise outcome
            return Response(outcome)

        methods = []
        with patch.object(module.urllib.request, "urlopen", urlopen), patch.object(
            module.time, "sleep"
        ) as sleep:
            try:
                result = ask(self.URL, **options)
            except module.Unreachable as error:
                result = error
        # Five seconds between tries, none after the last.
        self.assertEqual(
            [wait.args for wait in sleep.call_args_list], [(5,)] * (len(methods) - 1)
        )
        return result, methods

    def http_error(self, code):
        return urllib.error.HTTPError(self.URL, code, "", {}, None)

    def test_head_gives_status_and_content_length(self):
        self.assertEqual(
            self.request(module.head, {"Content-Length": "10142587646"}),
            ((200, "10142587646"), ["HEAD"]),
        )
        with patch.object(Response, "status", 204):
            self.assertEqual(self.request(module.head, {}), ((204, None), ["HEAD"]))

    def test_read_gives_the_body_even_when_it_is_not_utf8(self):
        self.assertEqual(self.request(module.read, b"ok"), ("ok", ["GET"]))
        self.assertEqual(
            self.request(module.read, b"\xff\xfe"), ("\ufffd\ufffd", ["GET"])
        )

    def test_403_on_every_try_is_missing(self):
        denied = self.http_error(403)
        self.assertEqual(self.request(module.head, denied), (None, ["HEAD"] * 3))
        self.assertEqual(self.request(module.read, denied), (None, ["GET"] * 3))
        self.assertEqual(self.request(module.read, denied, b"ok"), ("ok", ["GET"] * 2))
        self.assertEqual(
            self.request(module.head, self.http_error(404)), (None, ["HEAD"])
        )

    def test_any_other_failure_is_unreachable_not_missing(self):
        denied = self.http_error(403)
        for failure in (
            TimeoutError(),
            ConnectionResetError(),
            urllib.error.URLError("no route"),
            http.client.IncompleteRead(b""),
            self.http_error(500),
            self.http_error(429),
            self.http_error(401),
        ):
            for ask in (module.head, module.read):
                for outcomes in (
                    (failure,),
                    (denied, failure),
                    (failure, denied, denied),
                ):
                    result, methods = self.request(ask, *outcomes)
                    self.assertIsInstance(result, module.Unreachable, failure)
                    self.assertEqual(str(result), f"{self.URL}: {failure!r}")
                    self.assertEqual(len(methods), 3)
            self.assertEqual(self.request(module.fetch, failure), (None, ["GET"] * 3))

    def test_one_try_when_one_is_asked_for(self):
        self.assertEqual(
            self.request(module.read, self.http_error(403), tries=1), (None, ["GET"])
        )
        result, methods = self.request(module.read, TimeoutError(), tries=1)
        self.assertIsInstance(result, module.Unreachable)
        self.assertEqual(methods, ["GET"])


class CheckTests(unittest.TestCase):
    WRONG = "sha256:" + "c" * 64

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "versions.json"
        self.stable = stem(rocm="102", date="20261204")
        self.nightly = stem(version="0.34.1.dev0", date="20261212", rocm="104")
        self.stable_urls = [
            f"{STABLE}{self.stable}.tar.gz.sha256",
            f"{STABLE}{self.stable}.tar.gz",
        ]
        self.nightly_urls = [
            f"{NIGHTLY}{self.nightly}.tar.gz.sha256",
            f"{NIGHTLY}{self.nightly}.tar.gz",
        ]
        # What AMD's hosts answer: a GET with a body, a HEAD with (status,
        # Content-Length), and nothing at all for a URL in `unreachable`.
        self.files = Host(STABLE, [self.stable], qualified=False).files
        self.files.update(Host(NIGHTLY, [self.nightly]).files)
        self.tarballs = {
            self.stable_urls[1]: (200, "10142587646"),
            self.nightly_urls[1]: (200, "10323695764"),
        }
        self.unreachable = set()
        self.data = self.versions()
        patcher = patch.object(module, "VERSIONS_PATH", str(self.path))
        patcher.start()
        self.addCleanup(patcher.stop)

    def versions(self, **changes):
        """backend_versions.json content; `changes` maps a channel to its
        (pin, checksum) when those are not the hosted ones."""
        data = {"checksums": {"vllm": {}}, "vllm": {"comment": "c"}}
        for channel, hosted in (("stable", self.stable), ("nightly", self.nightly)):
            pin, checksum = changes.get(channel, (hosted, f"sha256:{digest(hosted)}"))
            data["vllm"][f"rocm-{channel}"] = pin
            data["checksums"]["vllm"][f"rocm-{channel}"] = {
                pin: {f"{pin}.tar.gz": checksum}
            }
        return data

    def ok(self, channel):
        pin = self.data["vllm"][f"rocm-{channel}"]
        return f"vllm.rocm-{channel}: {pin} is on AMD's host with its checksum\n"

    def unchecked(self, channel, url):
        pin = self.data["vllm"][f"rocm-{channel}"]
        return (
            f"::error::vllm.rocm-{channel} pin '{pin}' could not be checked,"
            f" AMD's host did not answer: {url}: TimeoutError()\n"
        )

    def check(self, data=None, base=None, git=None):
        """(exit status, stdout, stderr, requests) of a check of `data`. `base`
        is the content at --base-ref, or `git` the (exit status, stdout, stderr)
        of the `git show` for it. A request is its URL, with the number of tries
        after it when that is not the usual three."""

        def ask(answers, url, tries=3):
            requests.append(url if tries == 3 else f"{url} tries={tries}")
            if url in self.unreachable:
                raise module.Unreachable(f"{url}: TimeoutError()")
            return answers.get(url)

        def run(command, **options):
            self.assertEqual(command, ["git", "show", f"BASE:{self.path}"])
            self.assertEqual(options, {"capture_output": True})
            return subprocess.CompletedProcess(command, *git)

        requests = []
        if base is not None:
            git = (0, json.dumps(base).encode(), b"")
        self.path.write_text(json.dumps(data or self.data), encoding="utf-8")
        out, err = io.StringIO(), io.StringIO()
        with patch.object(module.subprocess, "run", run), contextlib.redirect_stdout(
            out
        ), contextlib.redirect_stderr(err):
            status = module.check(
                "BASE" if git else None,
                lambda url, tries=3: ask(self.files, url, tries),
                lambda url: ask(self.tarballs, url),
            )
        return status, out.getvalue(), err.getvalue(), requests

    def check_over_http(self, answer):
        """(exit status, stderr, requests) of a check whose requests go through
        urllib. `answer(method, url)` is an exception to raise or what a
        Response is made of."""

        def urlopen(query, timeout):
            requests.append(f"{query.get_method()} {query.full_url}")
            outcome = answer(query.get_method(), query.full_url)
            if isinstance(outcome, Exception):
                raise outcome
            return Response(outcome)

        requests = []
        self.path.write_text(json.dumps(self.data), encoding="utf-8")
        err = io.StringIO()
        with patch.object(module.urllib.request, "urlopen", urlopen), patch.object(
            module.time, "sleep"
        ), contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            status = module.check()
        return status, err.getvalue(), requests

    def hosted(self, method, url):
        if method == "HEAD":
            return {"Content-Length": self.tarballs[url][1]}
        return self.files[url].encode()

    def test_passes_when_each_pin_is_hosted_with_its_checksum(self):
        status, out, err, requests = self.check()
        self.assertEqual((status, err), (0, ""))
        self.assertEqual(out, self.ok("stable") + self.ok("nightly"))
        self.assertEqual(requests, self.stable_urls + self.nightly_urls)

    def test_made_up_pin_fails(self):
        made_up = stem(version="0.34.1.dev0", date="20261213", rocm="104")
        sidecar = f"{NIGHTLY}{made_up}.tar.gz.sha256"
        tarball = f"{NIGHTLY}{made_up}.tar.gz"
        status, out, err, requests = self.check(
            self.versions(nightly=(made_up, self.WRONG))
        )
        self.assertEqual((status, out), (1, self.ok("stable")))
        self.assertEqual(
            err,
            f"::error::vllm.rocm-nightly pin '{made_up}': AMD does not publish"
            f" {sidecar}\n"
            f"::error::vllm.rocm-nightly pin '{made_up}': AMD does not publish"
            f" {tarball}\n",
        )
        self.assertEqual(
            requests[2:],
            [sidecar, f"{STABLE}{made_up}.tar.gz.sha256 tries=1", tarball],
        )

    def test_bundle_of_the_other_channel_fails_with_a_hint(self):
        sidecar = f"{STABLE}{self.nightly}.tar.gz.sha256"
        tarball = f"{STABLE}{self.nightly}.tar.gz"
        data = self.versions(stable=(self.nightly, f"sha256:{digest(self.nightly)}"))
        status, _, err, requests = self.check(data)
        self.assertEqual(status, 1)
        self.assertEqual(
            err,
            f"::error::vllm.rocm-stable pin '{self.nightly}': AMD does not publish"
            f" {sidecar} (this bundle is on the nightly channel)\n"
            f"::error::vllm.rocm-stable pin '{self.nightly}': AMD does not publish"
            f" {tarball}\n",
        )
        self.assertEqual(
            requests[:3], [sidecar, f"{self.nightly_urls[0]} tries=1", tarball]
        )

    def test_hint_never_changes_the_verdict(self):
        sidecar = f"{STABLE}{self.nightly}.tar.gz.sha256"
        tarball = f"{STABLE}{self.nightly}.tar.gz"
        data = self.versions(stable=(self.nightly, f"sha256:{digest(self.nightly)}"))
        self.unreachable = {self.nightly_urls[0]}
        status, _, err, requests = self.check(data, base=self.versions())
        self.assertEqual(status, 1)
        self.assertEqual(
            err,
            f"::error::vllm.rocm-stable pin '{self.nightly}': AMD does not publish"
            f" {sidecar}\n"
            f"::error::vllm.rocm-stable pin '{self.nightly}': AMD does not publish"
            f" {tarball}\n",
        )
        self.assertEqual(
            requests, [sidecar, f"{self.nightly_urls[0]} tries=1", tarball]
        )

    def test_pinned_checksum_must_be_the_sidecar_one(self):
        for pinned in (
            self.WRONG,
            digest(self.stable),
            "sha256:" + digest(self.stable).upper(),
        ):
            status, _, err, requests = self.check(
                self.versions(stable=(self.stable, pinned))
            )
            self.assertEqual(status, 1, pinned)
            self.assertEqual(
                err,
                f"::error::vllm.rocm-stable pin '{self.stable}': pinned checksum"
                f" '{pinned}' is not the sha256:{digest(self.stable)} that"
                f" {self.stable_urls[0]} gives\n",
            )
            self.assertEqual(requests, self.stable_urls + self.nightly_urls)

        unpinned = self.versions()
        unpinned["checksums"]["vllm"]["rocm-stable"] = {}
        status, _, err, _ = self.check(unpinned)
        self.assertEqual(status, 1)
        self.assertIn("pinned checksum ''", err)

    def test_sidecar_must_be_a_usable_sha256_file(self):
        sidecar = self.stable_urls[0]
        for body in (f"{digest(self.stable)}  other.tar.gz\n", "\ufffd\ufffd", ""):
            self.files[sidecar] = body
            status, _, err, requests = self.check()
            self.assertEqual(status, 1, body)
            self.assertEqual(
                err,
                f"::error::vllm.rocm-stable pin '{self.stable}': {sidecar} is not a"
                " usable .sha256 file\n",
            )
            self.assertEqual(requests, self.stable_urls + self.nightly_urls)

    def test_tarball_must_answer_head_with_200_and_a_size(self):
        tarball = self.nightly_urls[1]
        name = f"::error::vllm.rocm-nightly pin '{self.nightly}'"
        del self.tarballs[tarball]
        status, _, err, _ = self.check()
        self.assertEqual(
            (status, err), (1, f"{name}: AMD does not publish {tarball}\n")
        )
        for answer in ((200, None), (200, "0"), (200, "10 GB"), (206, "5"), (204, "0")):
            self.tarballs[tarball] = answer
            status, _, err, _ = self.check()
            self.assertEqual(status, 1, answer)
            self.assertEqual(
                err,
                f"{name}: {tarball} answered HTTP {answer[0]} with Content-Length"
                f" {answer[1]}, expected 200 and a size\n",
            )

    def test_pin_that_is_not_a_dated_bundle_fails_without_a_request(self):
        unranked = stem(version="0.32.1a1.dev2")
        for name in ("vllm-portable-rocm-device-all-py314-latest", unranked):
            data = self.versions(stable=(name, ""))
            del data["vllm"]["rocm-nightly"]
            status, _, err, requests = self.check(data)
            self.assertEqual((status, requests), (1, []), name)
            self.assertEqual(
                err,
                f"::error::vllm.rocm-stable pin '{name}' is not a dated bundle name\n"
                "::error::vllm.rocm-nightly pin '' is not a dated bundle name\n",
            )

        for not_a_name in (5, None, [self.stable]):
            data = self.versions()
            data["vllm"]["rocm-stable"] = not_a_name
            status, _, err, requests = self.check(data)
            self.assertEqual((status, requests), (1, self.nightly_urls), not_a_name)
            self.assertEqual(
                err, "::error::vllm.rocm-stable pin '' is not a dated bundle name\n"
            )

        data = self.versions()
        data["vllm"] = [self.stable, self.nightly]
        status, _, err, requests = self.check(data)
        self.assertEqual((status, requests), (1, []))
        self.assertEqual(err.count("pin '' is not a dated bundle name"), 2)

        data = self.versions()
        data["checksums"] = []
        status, _, err, _ = self.check(data)
        self.assertEqual((status, err.count("pinned checksum ''")), (1, 2))

    def test_base_ref_checks_only_the_channels_that_changed(self):
        older = stem(version="0.34.1.dev0", date="20261201", rocm="104")
        for base in (
            self.versions(nightly=(older, f"sha256:{digest(older)}")),
            self.versions(nightly=(older, f"sha256:{digest(self.nightly)}")),
            self.versions(nightly=(self.nightly, self.WRONG)),
        ):
            status, out, err, requests = self.check(base=base)
            self.assertEqual((status, out, err), (0, self.ok("nightly"), ""))
            self.assertEqual(requests, self.nightly_urls)

        everything = self.stable_urls + self.nightly_urls
        self.assertEqual(self.check(base={})[3], everything)
        self.assertEqual(self.check(git=(0, b"null", b""))[3], everything)

    def test_base_ref_with_unchanged_pins_asks_nothing(self):
        base = self.versions()
        base["vllm"]["comment"] = "reworded"
        base["llamacpp"] = {"vulkan": "b1"}
        broken = self.versions(stable=(self.stable, self.WRONG))
        for data in (self.data, broken):
            base["checksums"] = data["checksums"]
            status, out, err, requests = self.check(data, base=base)
            self.assertEqual((status, err, requests), (0, "", []))
            self.assertEqual(out, "No vLLM pin differs from BASE; nothing to check\n")

    def test_base_ref_that_cannot_be_read_fails_in_one_line(self):
        for stderr, reason in (
            (
                b"fatal: invalid object name 'BASE'.\n",
                "fatal: invalid object name 'BASE'.",
            ),
            (
                b"warning: \xff\nfatal: no such path\n",
                "warning: \ufffd fatal: no such path",
            ),
        ):
            status, out, err, requests = self.check(git=(128, b"", stderr))
            self.assertEqual((status, out, requests), (1, "", []))
            self.assertEqual(
                err, f"::error::Could not read {self.path} at BASE: {reason}\n"
            )

        for content in (b"{not json", b"\xff", b""):
            status, out, err, requests = self.check(git=(0, content, b""))
            self.assertEqual((status, out, requests), (1, "", []), content)
            self.assertTrue(
                err.startswith(f"::error::{self.path} at BASE is not valid JSON: "), err
            )
            self.assertEqual(err.count("\n"), 1, err)

    def test_versions_file_that_cannot_be_read_fails_in_one_line(self):
        # None: the file is not there at all.
        for content in (None, b"", b"\xff", b"{not json"):
            if content is not None:
                self.path.write_bytes(content)
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                status = module.check(None, self.fail, self.fail)
            self.assertEqual((status, out.getvalue()), (1, ""), content)
            self.assertTrue(
                err.getvalue().startswith(f"::error::Could not read {self.path}: "),
                err.getvalue(),
            )
            self.assertEqual(err.getvalue().count("\n"), 1, err.getvalue())

    def test_unreachable_host_is_reported_as_such(self):
        sidecar, tarball = self.nightly_urls
        for silent, asked in ((sidecar, [sidecar]), (tarball, [sidecar, tarball])):
            self.unreachable = {silent}
            status, out, err, requests = self.check()
            self.assertEqual((status, out), (2, self.ok("stable")), silent)
            self.assertEqual(err, self.unchecked("nightly", silent))
            self.assertEqual(requests, self.stable_urls + asked)

        self.unreachable = {self.stable_urls[0]}
        status, out, err, _ = self.check()
        self.assertEqual((status, out), (2, self.ok("nightly")))
        self.assertEqual(err, self.unchecked("stable", self.stable_urls[0]))

    def test_wrong_pin_outranks_unreachable_host(self):
        for silent, wrong in (("stable", "nightly"), ("nightly", "stable")):
            pin = self.data["vllm"][f"rocm-{wrong}"]
            url = getattr(self, f"{silent}_urls")[0]
            self.unreachable = {url}
            status, out, err, _ = self.check(
                self.versions(**{wrong: (pin, self.WRONG)})
            )
            self.assertEqual((status, out), (1, ""), silent)
            self.assertEqual(err.count("::error::"), 2)
            self.assertIn(self.unchecked(silent, url), err)
            self.assertIn(f"vllm.rocm-{wrong} pin '{pin}': pinned checksum", err)

    def test_problem_found_before_the_host_went_silent_is_reported(self):
        sidecar, tarball = self.stable_urls
        self.unreachable = {tarball}
        name = f"::error::vllm.rocm-stable pin '{self.stable}'"
        unchecked = self.unchecked("stable", tarball)

        status, _, err, _ = self.check(self.versions(stable=(self.stable, self.WRONG)))
        self.assertEqual(status, 1)
        self.assertTrue(err.startswith(f"{name}: pinned checksum"), err)
        self.assertTrue(err.endswith(f"gives\n{unchecked}"), err)

        self.files[sidecar] = "x"
        status, _, err, _ = self.check()
        self.assertEqual(status, 1)
        self.assertEqual(
            err, f"{name}: {sidecar} is not a usable .sha256 file\n{unchecked}"
        )

        del self.files[sidecar]
        status, _, err, _ = self.check()
        self.assertEqual(status, 1)
        self.assertEqual(err, f"{name}: AMD does not publish {sidecar}\n{unchecked}")

    def test_host_that_does_not_answer_is_not_a_missing_pin(self):
        status, err, requests = self.check_over_http(lambda *_: TimeoutError())
        self.assertEqual(status, 2)
        self.assertEqual(
            err,
            self.unchecked("stable", self.stable_urls[0])
            + self.unchecked("nightly", self.nightly_urls[0]),
        )
        self.assertEqual(
            requests,
            [f"GET {self.stable_urls[0]}"] * 3 + [f"GET {self.nightly_urls[0]}"] * 3,
        )

    def test_pin_that_gets_403_is_missing_and_costs_one_more_request(self):
        denied = urllib.error.HTTPError("", 403, "", {}, None)
        status, err, requests = self.check_over_http(lambda *_: denied)
        self.assertEqual(status, 1)
        self.assertEqual(err.count("AMD does not publish"), 4)
        self.assertNotIn("could not be checked", err)
        self.assertNotIn("channel)", err)
        self.assertEqual(
            requests,
            [f"GET {self.stable_urls[0]}"] * 3
            + [f"GET {NIGHTLY}{self.stable}.tar.gz.sha256"]
            + [f"HEAD {self.stable_urls[1]}"] * 3
            + [f"GET {self.nightly_urls[0]}"] * 3
            + [f"GET {STABLE}{self.nightly}.tar.gz.sha256"]
            + [f"HEAD {self.nightly_urls[1]}"] * 3,
        )

    def test_what_the_host_sends_is_checked_not_retried(self):
        status, err, requests = self.check_over_http(self.hosted)
        self.assertEqual((status, err), (0, ""))
        self.assertEqual(
            requests,
            [
                f"GET {self.stable_urls[0]}",
                f"HEAD {self.stable_urls[1]}",
                f"GET {self.nightly_urls[0]}",
                f"HEAD {self.nightly_urls[1]}",
            ],
        )

        sidecar = self.stable_urls[0]
        status, err, requests = self.check_over_http(
            lambda method, url: (
                b"\xff\xfe" if url == sidecar else self.hosted(method, url)
            )
        )
        self.assertEqual((status, len(requests)), (1, 4))
        self.assertEqual(
            err,
            f"::error::vllm.rocm-stable pin '{self.stable}': {sidecar} is not a"
            " usable .sha256 file\n",
        )

    def test_command_line(self):
        for argv, called in (
            (["check"], ()),
            (["check", "--base-ref", "HEAD^1"], ("HEAD^1",)),
        ):
            with patch.object(module.sys, "argv", ["x"] + argv), patch.object(
                module, "check", return_value=2
            ) as check, self.assertRaises(SystemExit) as raised:
                module.main()
            check.assert_called_once_with(*called)
            self.assertEqual(raised.exception.code, 2)
        for argv in (
            ["check", "--base-ref"],
            ["check", "--base-ref", ""],
            ["check", "--base", "HEAD^1"],
            ["check", "HEAD^1"],
            ["check", "--base-ref", "HEAD^1", "x"],
        ):
            with patch.object(module.sys, "argv", ["x"] + argv), patch.object(
                module, "check"
            ) as check, self.assertRaises(SystemExit) as raised:
                module.main()
            check.assert_not_called()
            self.assertNotIn(raised.exception.code, (0, None))


if __name__ == "__main__":
    unittest.main()
