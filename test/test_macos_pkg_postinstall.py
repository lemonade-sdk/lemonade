"""Tests for src/cpp/postinst-full-mac, the macOS .pkg postinstall script.

A macOS .pkg cannot be installed on the Linux runners, so the script is driven
here against a fake launchd. The fake behaves like the real one in the way that
matters for the upgrade race: `bootout` only delivers SIGTERM, and the job label
stays registered until that process exits, so a load issued while the old daemon
is still draining fails with "Input/output error" (5).

The fake daemon is a real TCP listener, so the script's port wait runs against a
real socket. `stat`, `chown`, `chmod`, `xattr` and `killall` are stubbed because
they are macOS- or root-only; everything else in the script is unmodified.

Not covered here: a real upgrade on Apple Silicon, signing/notarization, and the
actual launchd behaviour on macOS. See the PR body for what to verify by hand.

Against the pre-fix script this harness reproduces the reported failure: the new
daemon is loaded before the old one exits, launchctl reports "Load failed: 5:
Input/output error", the script still exits 0, and no job is left registered.
"""

import json
import os
import plistlib
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "src" / "cpp" / "postinst-full-mac"
DAEMON_PLIST_IN = REPO_ROOT / "src" / "cpp" / "ai.lemonadeserver.server.plist.in"
AGENT_PLIST_IN = REPO_ROOT / "src" / "cpp" / "ai.lemonadeserver.tray.plist.in"

DAEMON_LABEL = "ai.lemonadeserver.server"
AGENT_LABEL = "ai.lemonadeserver.tray"


LAUNCHCTL_STUB = r"""#!PYTHON
import fcntl
import json
import os
import plistlib
import signal
import subprocess
import sys
import time

STATE = os.environ["STUB_STATE_DIR"]
JOBS = os.path.join(STATE, "jobs.json")


def log(event, **fields):
    with open(os.path.join(STATE, "events.jsonl"), "a") as fh:
        fh.write(json.dumps(dict(event=event, t=time.time(), **fields)) + "\n")


def read_jobs():
    try:
        with open(JOBS) as fh:
            return json.load(fh)
    except FileNotFoundError:
        return {}


def update_jobs(mutate):
    with open(JOBS, "a+") as fh:
        fcntl.flock(fh, fcntl.LOCK_EX)
        fh.seek(0)
        raw = fh.read()
        jobs = json.loads(raw) if raw.strip() else {}
        mutate(jobs)
        fh.seek(0)
        fh.truncate()
        fh.write(json.dumps(jobs))
        fh.flush()


def alive(pid):
    try:
        os.kill(int(pid), 0)
    except (OSError, ValueError):
        return False
    return True


def label_of(domain):
    return domain.rsplit("/", 1)[-1]


def label_of_plist(path):
    with open(path, "rb") as fh:
        return plistlib.load(fh)["Label"]


def reap(label, pid):
    # launchd drops the label once the process it started is gone.
    while alive(pid):
        time.sleep(0.05)

    def drop(jobs):
        if jobs.get(label, {}).get("pid") == pid:
            del jobs[label]

    update_jobs(drop)
    log("job_removed", label=label, pid=pid)


def terminate(label, pid):
    try:
        os.kill(int(pid), signal.SIGTERM)
    except OSError:
        pass
    subprocess.Popen(
        [sys.executable, os.path.abspath(__file__), "__reap", label, str(pid)],
        env=os.environ,
        start_new_session=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def start(plist_path, verb):
    label = label_of_plist(plist_path)
    if label in read_jobs():
        sys.stderr.write("%s failed: 5: Input/output error\n" % verb)
        return 5
    with open(plist_path, "rb") as fh:
        program = plistlib.load(fh)["ProgramArguments"]
    proc = subprocess.Popen(
        [sys.executable] + program,
        env=os.environ,
        start_new_session=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    update_jobs(lambda jobs: jobs.update({label: {"pid": proc.pid}}))
    log("bootstrap", label=label, pid=proc.pid)
    return 0


def main(argv):
    cmd = argv[1]
    if cmd == "__reap":
        reap(argv[2], int(argv[3]))
        return 0
    if cmd == "list":
        print("PID\tStatus\tLabel")
        for label, job in read_jobs().items():
            pid = job["pid"]
            print("%s\t0\t%s" % (pid if alive(pid) else "-", label))
        return 0
    if cmd == "print":
        return 0 if label_of(argv[2]) in read_jobs() else 113
    if cmd == "bootout":
        label = label_of(argv[2])
        jobs = read_jobs()
        if label not in jobs:
            sys.stderr.write('Could not find service "%s"\n' % label)
            return 3
        log("bootout", label=label, pid=jobs[label]["pid"])
        terminate(label, jobs[label]["pid"])
        return 0
    if cmd == "bootstrap":
        if os.environ.get("STUB_BOOTSTRAP_FAIL") == "1":
            sys.stderr.write("Bootstrap failed: 5: Input/output error\n")
            return 5
        return start(argv[3], "Bootstrap")
    if cmd == "load":
        if os.environ.get("STUB_BOOTSTRAP_FAIL") == "1":
            sys.stderr.write("Load failed: 5: Input/output error\n")
            return 5
        return start(argv[-1], "Load")
    if cmd == "unload":
        label = label_of_plist(argv[-1])
        jobs = read_jobs()
        if label not in jobs:
            return 3
        log("bootout", label=label, pid=jobs[label]["pid"])
        terminate(label, jobs[label]["pid"])
        return 0
    if cmd == "kickstart":
        return 0 if label_of(argv[-1]) in read_jobs() else 113
    if cmd == "asuser":
        log("asuser", argv=argv[3:])
        if os.environ.get("STUB_ASUSER_FAIL") == "1":
            return 1
        return subprocess.call(argv[3:])
    sys.stderr.write("launchctl stub: unsupported command %r\n" % (argv[1:]))
    return 64


sys.exit(main(sys.argv))
"""


DAEMON_STUB = r"""#!PYTHON
import json
import os
import signal
import socket
import sys
import threading
import time

STATE = os.environ["STUB_STATE_DIR"]
DRAIN = float(os.environ.get("STUB_DRAIN_SECONDS", "0"))
IGNORE_TERM = os.environ.get("STUB_IGNORE_SIGTERM") == "1"
PORT = int(os.environ["STUB_PORT"])


def log(event):
    with open(os.path.join(STATE, "events.jsonl"), "a") as fh:
        fh.write(json.dumps(dict(event=event, t=time.time(), pid=os.getpid())) + "\n")


if os.environ.get("STUB_EXIT_IMMEDIATELY") == "1":
    log("daemon_exit")
    sys.exit(1)

if os.environ.get("STUB_NO_BIND") == "1":
    log("daemon_loaded_no_bind")
else:
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", PORT))
    listener.listen(8)
    log("daemon_start")

draining = False


def finish():
    time.sleep(DRAIN)
    log("daemon_exit")
    os._exit(0)


def on_term(signum, frame):
    global draining
    if draining or IGNORE_TERM:
        return
    draining = True
    threading.Thread(target=finish, daemon=True).start()


signal.signal(signal.SIGTERM, on_term)

while True:
    time.sleep(0.2)
"""


OSASCRIPT_STUB = r"""#!PYTHON
import json
import os
import sys
import time

STATE = os.environ["STUB_STATE_DIR"]
with open(os.path.join(STATE, "events.jsonl"), "a") as fh:
    fh.write(json.dumps(dict(event="dialog", argv=sys.argv[1:], t=time.time())) + "\n")
delay = os.environ.get("STUB_DIALOG_SLEEP")
if delay:
    time.sleep(float(delay))
"""


KILLALL_STUB = r"""#!PYTHON
import json
import os
import signal
import sys

STATE = os.environ["STUB_STATE_DIR"]
NAMES = {"lemond": "ai.lemonadeserver.server", "lemonade-tray": "ai.lemonadeserver.tray"}

try:
    with open(os.path.join(STATE, "jobs.json")) as fh:
        jobs = json.load(fh)
except FileNotFoundError:
    jobs = {}

sig = signal.SIGKILL if "-9" in sys.argv else signal.SIGTERM
for arg in sys.argv[1:]:
    label = NAMES.get(arg)
    if label and label in jobs:
        try:
            os.kill(jobs[label]["pid"], sig)
        except OSError:
            pass
"""


def _free_port():
    """A free port: a developer machine may already run a real lemond on 13305."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def _port_is_listening(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.settimeout(0.2)
        return sock.connect_ex(("127.0.0.1", port)) == 0


class RunResult:
    def __init__(self, completed, elapsed):
        self.returncode = completed.returncode
        self.stdout = completed.stdout
        self.stderr = completed.stderr
        self.elapsed = elapsed


class PkgHarness:
    """An install root plus a stubbed launchd, and a way to run the postinstall."""

    def __init__(self, script=SCRIPT):
        self.script = Path(script)
        self.tmp = Path(tempfile.mkdtemp(prefix="lemonade-pkg-"))
        self.root = self.tmp / "root"
        self.bin = self.tmp / "bin"
        self.state = self.tmp / "state"
        self.port = _free_port()
        for path in (self.bin, self.state, self.root):
            path.mkdir(parents=True, exist_ok=True)
        self._write_stubs()
        self._write_payload()

    # -- setup ------------------------------------------------------------

    def _write(self, path, body):
        path.write_text(
            body.replace("#!PYTHON", "#!" + sys.executable), encoding="utf-8"
        )
        path.chmod(0o755)

    def _write_stubs(self):
        self._write(self.bin / "launchctl", LAUNCHCTL_STUB)
        self._write(self.bin / "killall", KILLALL_STUB)
        # no macOS here: the dialog is the user-facing recovery path, so it is stubbed and logged
        self._write(self.bin / "osascript", OSASCRIPT_STUB)
        for name in ("chown", "chmod", "xattr"):
            self._write(self.bin / name, "#!PYTHON\nimport sys\nsys.exit(0)\n")
        self._write(self.bin / "stat", "#!PYTHON\nprint(501)\n")

    def _plist(self, template, binary_name, destination):
        text = template.read_text(encoding="utf-8")
        target = str(self.root / "usr" / "local" / "bin" / binary_name)
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_text(
            text.replace("/usr/local/bin/" + binary_name, target), encoding="utf-8"
        )

    def _write_payload(self):
        daemon = self.root / "usr" / "local" / "bin" / "lemond"
        daemon.parent.mkdir(parents=True, exist_ok=True)
        self._write(daemon, DAEMON_STUB)
        self._write(self.root / "usr" / "local" / "bin" / "lemonade-tray", DAEMON_STUB)
        self._plist(
            DAEMON_PLIST_IN,
            "lemond",
            self.root / "Library" / "LaunchDaemons" / (DAEMON_LABEL + ".plist"),
        )
        self._plist(
            AGENT_PLIST_IN,
            "lemonade-tray",
            self.root / "Library" / "LaunchAgents" / (AGENT_LABEL + ".plist"),
        )
        resources = self.root / "usr" / "local" / "resources"
        resources.mkdir(parents=True, exist_ok=True)
        (resources / "server_models.json").write_text("{}\n", encoding="utf-8")

    # -- driving ----------------------------------------------------------

    def write_config(self, port, legacy=False):
        """The CLI's config.json: the postinstall reads the server port from it."""
        if legacy:
            config = self.root / "usr" / "local" / "etc" / "lemonade" / "config.json"
        else:
            config = (
                self.root
                / "Library"
                / "Application Support"
                / "lemonade"
                / ".config"
                / "config.json"
            )
        config.parent.mkdir(parents=True, exist_ok=True)
        config.write_text(json.dumps({"port": port}) + "\n", encoding="utf-8")

    def env(self, _port_env=True, **extra):
        env = dict(os.environ)
        env["PATH"] = "%s:/usr/bin:/bin" % self.bin
        env["STUB_STATE_DIR"] = str(self.state)
        env["STUB_PORT"] = str(self.port)
        env.pop("LEMONADE_PKG_DAEMON_PORT", None)
        if _port_env:
            env["LEMONADE_PKG_DAEMON_PORT"] = str(self.port)
        for key in (
            "STUB_DRAIN_SECONDS",
            "STUB_IGNORE_SIGTERM",
            "STUB_NO_BIND",
            "STUB_EXIT_IMMEDIATELY",
            "STUB_DIALOG_SLEEP",
            "STUB_ASUSER_FAIL",
            "STUB_BOOTSTRAP_FAIL",
        ):
            env.pop(key, None)
        env.update({key: str(value) for key, value in extra.items()})
        return env

    def launchctl(self, *args, **extra):
        return subprocess.run(
            [str(self.bin / "launchctl")] + list(args),
            env=self.env(**extra),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=60,
        )

    def start_daemon(self, **extra):
        """Register the daemon the way a previous install left it."""
        result = self.launchctl(
            "bootstrap",
            "system",
            str(self.root / "Library" / "LaunchDaemons" / (DAEMON_LABEL + ".plist")),
            **extra,
        )
        assert result.returncode == 0, result.stderr
        self.wait_listening()
        return self.job_pid()

    def run_postinstall(self, _port_env=True, **extra):
        started = time.time()
        completed = subprocess.run(
            ["/bin/bash", str(self.script), "/tmp/fake.pkg", str(self.root)],
            env=self.env(_port_env=_port_env, **extra),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=180,
        )
        return RunResult(completed, time.time() - started)

    def wait_listening(self, timeout=10.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if _port_is_listening(self.port):
                return True
            time.sleep(0.02)
        raise AssertionError("fake daemon never listened on %d" % self.port)

    def job_pid(self):
        result = self.launchctl("list")
        for line in result.stdout.splitlines()[1:]:
            fields = line.split("\t")
            if len(fields) == 3 and fields[2] == DAEMON_LABEL:
                return None if fields[0] == "-" else int(fields[0])
        return None

    def daemon_alive(self, pid):
        if pid is None:
            return False
        try:
            os.kill(pid, 0)
        except OSError:
            return False
        return True

    def events(self):
        path = self.state / "events.jsonl"
        if not path.exists():
            return []
        return [json.loads(line) for line in path.read_text().splitlines() if line]

    def dialogs(self):
        return [item["argv"] for item in self.events_named("dialog")]

    def wait_for_event(self, event, timeout=5.0, count=1):
        deadline = time.time() + timeout
        while time.time() < deadline:
            items = self.events_named(event)
            if len(items) >= count:
                return items
            time.sleep(0.02)
        raise AssertionError("timed out waiting for %d %s event(s)" % (count, event))

    def wait_for_dialogs(self, count=1, timeout=5.0):
        self.wait_for_event("dialog", timeout=timeout, count=count)
        return self.dialogs()

    def events_named(self, event, label=None):
        return [
            item
            for item in self.events()
            if item["event"] == event and (label is None or item.get("label") == label)
        ]

    def cleanup(self):
        subprocess.run(["pkill", "-9", "-f", str(self.tmp)], capture_output=True)
        shutil.rmtree(self.tmp, ignore_errors=True)


class PostinstallUpgradeTests(unittest.TestCase):
    def setUp(self):
        self.pkg = PkgHarness()
        self.addCleanup(self.pkg.cleanup)

    def test_fresh_install_loads_without_waiting(self):
        result = self.pkg.run_postinstall()

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.pkg.events_named("bootout"), [])
        self.assertEqual(len(self.pkg.events_named("bootstrap", DAEMON_LABEL)), 1)
        self.assertIsNotNone(self.pkg.job_pid())
        self.assertTrue(_port_is_listening(self.pkg.port))
        self.assertIn("SUCCESS", result.stdout)

    def test_upgrade_waits_for_the_old_daemon_to_exit(self):
        drain = 2.0
        old_pid = self.pkg.start_daemon(STUB_DRAIN_SECONDS=drain)

        result = self.pkg.run_postinstall(
            STUB_DRAIN_SECONDS=drain, LEMONADE_PKG_STOP_TIMEOUT=15
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Previous server stopped.", result.stdout)

        exits = [
            item
            for item in self.pkg.events_named("daemon_exit")
            if item["pid"] == old_pid
        ]
        self.assertEqual(len(exits), 1, "the old daemon never exited")
        loads = self.pkg.events_named("bootstrap", DAEMON_LABEL)
        self.assertEqual(len(loads), 2, "the new daemon was never loaded")
        new_pid = loads[-1]["pid"]

        self.assertNotEqual(old_pid, new_pid)
        self.assertGreater(
            loads[-1]["t"],
            exits[0]["t"],
            "the new LaunchDaemon was loaded while the old one was still running",
        )
        self.assertGreaterEqual(result.elapsed, drain - 0.2)
        self.assertIsNotNone(self.pkg.job_pid())
        self.assertTrue(_port_is_listening(self.pkg.port))

    def test_upgrade_reports_recovery_when_the_old_daemon_hangs(self):
        """A hung predecessor is a recoverable install: files in place, one command to start.

        Installer treats a non-zero postinstall exit as "installation failed" and skips the
        tray, which is wrong here: everything is installed and the next step is a manual
        `launchctl bootstrap`. So the exit is 0 and the dialog carries the instructions.
        """
        old_pid = self.pkg.start_daemon(STUB_IGNORE_SIGTERM="1")

        result = self.pkg.run_postinstall(
            STUB_IGNORE_SIGTERM="1", LEMONADE_PKG_STOP_TIMEOUT=2
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("still running after 2s", result.stderr)
        self.assertNotIn(
            "Loading Server Daemon",
            result.stdout,
            "the install went on to load the new daemon",
        )
        self.assertEqual(
            len(self.pkg.events_named("bootstrap", DAEMON_LABEL)),
            1,
            "the new daemon was loaded on top of a live one",
        )
        self.assertLess(result.elapsed, 30)
        self.assertTrue(self.pkg.daemon_alive(old_pid))

        # the setup steps run anyway, so the manual command below is enough
        daemon_plist = self.pkg.root / "Library" / "LaunchDaemons" / (DAEMON_LABEL + ".plist")
        self.assertTrue(daemon_plist.exists())
        self.assertTrue(
            (self.pkg.root / "usr" / "local" / "share" / "lemonade-server").exists()
        )
        self.assertTrue(
            (self.pkg.root / "Library" / "Application Support" / "Lemonade" / "server_models.json").exists()
        )

        dialogs = self.pkg.wait_for_dialogs()
        self.assertEqual(len(dialogs), 1, "no recovery dialog was shown")
        title, message, command = dialogs[0][-3], dialogs[0][-2], dialogs[0][-1]
        self.assertIn("installed", title)
        self.assertIn("sudo kill -9 %d" % old_pid, message)
        self.assertIn("sudo launchctl bootout system/" + DAEMON_LABEL, message)
        self.assertIn("launchctl bootstrap system", message)
        self.assertIn(str(daemon_plist), message)
        self.assertIn("nothing is broken", message.lower())
        self.assertNotIn("Quit Lemonade", message)
        self.assertIn("sudo kill -9 %d" % old_pid, command)

    def test_port_held_by_an_unmanaged_process_reports_recovery(self):
        holder = subprocess.Popen(
            [sys.executable, str(self.pkg.root / "usr" / "local" / "bin" / "lemond")],
            env=self.pkg.env(STUB_IGNORE_SIGTERM="1"),
            start_new_session=True,
        )
        self.addCleanup(lambda: (holder.kill(), holder.wait()))
        self.pkg.wait_listening()

        result = self.pkg.run_postinstall(
            STUB_IGNORE_SIGTERM="1", LEMONADE_PKG_STOP_TIMEOUT=2
        )

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("held by PID(s)", result.stderr)
        self.assertEqual(self.pkg.events_named("bootstrap", DAEMON_LABEL), [])
        self.assertEqual(len(self.pkg.wait_for_dialogs()), 1)

    def test_port_comes_from_config_json(self):
        """A server moved off the packaged port must not fail the start check."""
        self.pkg.write_config(self.pkg.port)

        result = self.pkg.run_postinstall(_port_env=False)

        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("port: %d" % self.pkg.port, result.stdout)
        self.assertIsNotNone(self.pkg.job_pid())
        self.assertTrue(_port_is_listening(self.pkg.port))

    def test_port_defaults_to_the_packaged_port_without_a_config(self):
        config = self.pkg.root / "usr" / "local" / "etc" / "lemonade" / "config.json"
        self.assertFalse(config.exists())

        result = self.pkg.run_postinstall(_port_env=False)

        # no config and no override: the packaged port is 13305, so the start check
        # cannot see this harness's fake daemon and reports the recovery path instead
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("13305", result.stderr + result.stdout)
        quiet = self.pkg.wait_for_dialogs()
        self.assertEqual(len(quiet), 1)
        self.assertIn("kickstart -k system/" + DAEMON_LABEL, quiet[0][-2])


    def test_port_comes_from_application_support_config(self):
        """The root server's real macOS config path is Application Support/lemonade/.config."""
        self.pkg.write_config(self.pkg.port)
        result = self.pkg.run_postinstall(_port_env=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("port: %d" % self.pkg.port, result.stdout)

    def test_port_falls_back_to_legacy_config_path(self):
        self.pkg.write_config(self.pkg.port, legacy=True)
        result = self.pkg.run_postinstall(_port_env=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("port: %d" % self.pkg.port, result.stdout)

    def test_loaded_but_dead_daemon_uses_kickstart(self):
        result = self.pkg.run_postinstall(
            STUB_EXIT_IMMEDIATELY="1", LEMONADE_PKG_START_TIMEOUT=2
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        dialogs = self.pkg.wait_for_dialogs()
        self.assertEqual(len(dialogs), 1)
        message, command = dialogs[0][-2], dialogs[0][-1]
        self.assertIn("sudo launchctl kickstart -k system/" + DAEMON_LABEL, message)
        self.assertIn("sudo launchctl kickstart -k system/" + DAEMON_LABEL, command)
        self.assertNotIn("launchctl bootstrap system", message)

    def test_bootstrap_failure_dialog_uses_bootstrap_when_unregistered(self):
        result = self.pkg.run_postinstall(STUB_BOOTSTRAP_FAIL="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        dialogs = self.pkg.wait_for_dialogs()
        self.assertEqual(len(dialogs), 1)
        message, command = dialogs[0][-2], dialogs[0][-1]
        self.assertIn("sudo launchctl bootstrap system", message)
        self.assertIn("sudo launchctl bootstrap system", command)
        self.assertNotIn("kickstart -k", message)

    def test_dialog_is_backgrounded(self):
        started = time.time()
        result = self.pkg.run_postinstall(
            STUB_BOOTSTRAP_FAIL="1", STUB_DIALOG_SLEEP="5"
        )
        elapsed = time.time() - started
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertLess(elapsed, 3.0, "postinstall waited for the dialog")
        self.pkg.wait_for_dialogs(timeout=2.0)

    def test_dialog_has_copy_button_and_passes_command(self):
        result = self.pkg.run_postinstall(STUB_BOOTSTRAP_FAIL="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        dialogs = self.pkg.wait_for_dialogs()
        argv = dialogs[0]
        joined = "\n".join(argv)
        self.assertIn("set the clipboard to", joined)
        self.assertIn('buttons {"Close", "Copy"}', joined)
        self.assertIn("launchctl bootstrap system", argv[-1])

    def test_asuser_routes_dialog_and_records_event(self):
        result = self.pkg.run_postinstall(STUB_BOOTSTRAP_FAIL="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.pkg.wait_for_dialogs()
        deadline = time.time() + 5
        asuser = []
        while time.time() < deadline:
            asuser = [
                e
                for e in self.pkg.events_named("asuser")
                if "osascript" in e["argv"][0]
            ]
            if asuser:
                break
            time.sleep(0.02)
        dialogs = self.pkg.events_named("dialog")
        self.assertTrue(asuser, "asuser did not route the dialog")
        self.assertLessEqual(asuser[0]["t"], dialogs[0]["t"])

    def test_show_dialog_falls_back_directly_when_asuser_fails(self):
        result = self.pkg.run_postinstall(
            STUB_BOOTSTRAP_FAIL="1", STUB_ASUSER_FAIL="1"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        dialogs = self.pkg.wait_for_dialogs()
        self.assertTrue(self.pkg.events_named("asuser"))
        self.assertEqual(len(dialogs), 1)

    def test_start_check_ignores_another_process_listener(self):
        holder = None
        proc = subprocess.Popen(
            ["/bin/bash", str(self.pkg.script), "/tmp/fake.pkg", str(self.pkg.root)],
            env=self.pkg.env(
                STUB_NO_BIND="1", LEMONADE_PKG_START_TIMEOUT="2"
            ),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            deadline = time.time() + 10
            while time.time() < deadline:
                if self.pkg.events_named("bootstrap", DAEMON_LABEL):
                    break
                time.sleep(0.02)
            else:
                self.fail("daemon was never bootstrapped")
            holder = subprocess.Popen(
                [sys.executable, str(self.pkg.root / "usr" / "local" / "bin" / "lemond")],
                env=self.pkg.env(),
                start_new_session=True,
            )
            self.pkg.wait_listening()
            stdout, stderr = proc.communicate(timeout=20)
        finally:
            if holder is not None:
                holder.kill(); holder.wait()
            if proc.poll() is None:
                proc.kill(); proc.wait()
        self.assertEqual(proc.returncode, 0, stderr)
        self.assertIn("not listening on port", stderr)
        self.assertNotIn("SUCCESS", stdout)
        self.assertTrue(self.pkg.wait_for_dialogs())


class PostinstallScriptShapeTests(unittest.TestCase):
    """The script is a shell file; these pin the mechanism, not the wording."""

    def setUp(self):
        self.text = SCRIPT.read_text(encoding="utf-8")
        self.load_at = self.text.index(
            'if launchctl bootstrap system "$DAEMON_PLIST" 2>/dev/null; then'
        )

    def test_waits_on_job_pid_and_port_before_loading(self):
        wait_at = self.text.index('wait_for_daemon_exit "$OLD_DAEMON_PID"')
        self.assertLess(wait_at, self.load_at)

        helper_at = self.text.index("wait_for_daemon_exit() {")
        helper = self.text[helper_at : self.text.index("wait_for_daemon_start() {")]
        for probe in ("job_is_loaded", "pid_is_alive", "port_is_free"):
            self.assertIn(probe, helper)

        # A wait that times out stops the *load*, not the install: the files must
        # land so a manual `launchctl bootstrap` is enough (review, itomek).
        stop_block = self.text[wait_at : self.text.index("# 2. ENSURE BINARIES")]
        self.assertIn("STOP_FAILED=1", stop_block)
        self.assertNotIn("exit 1", stop_block)

    def test_recovers_with_a_dialog_instead_of_a_failed_install(self):
        for path in ("$STOP_FAILED", "$DAEMON_LOADED"):
            self.assertIn(path, self.text)
        self.assertIn("show_dialog() {", self.text)
        self.assertIn("sudo launchctl bootstrap system", self.text)
        # Installer reads a non-zero exit as "the installation failed"; from the
        # daemon load onwards nothing may fail the install any more. (The
        # APP_SUPPORT_DIR guards above it abort a malformed package on purpose.)
        tail = self.text[self.text.index("DAEMON_LOADED=0"):]
        self.assertNotIn("exit 1", tail)
        self.assertEqual(tail.count("show_dialog \""), 2)

    def test_reads_the_server_port_from_config(self):
        self.assertIn('CONFIG_FILE="${CONFIG_DIR}/config.json"', self.text)
        self.assertIn("packaged_port", self.text)
        self.assertIn("plutil -extract port", self.text)
        # 13305 stays only as the fallback for a config that does not exist yet
        self.assertIn('DAEMON_PORT="${DAEMON_PORT:-13305}"', self.text)

    def test_has_no_fixed_delay_before_the_load(self):
        for line in self.text[: self.load_at].splitlines():
            stripped = line.strip()
            if stripped.startswith("sleep ") and stripped.split()[1][:1].isdigit():
                self.fail("fixed delay before the load: %r" % stripped)


if __name__ == "__main__":
    unittest.main()
