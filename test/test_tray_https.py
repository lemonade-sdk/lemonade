import os
import shutil
import subprocess
import sys
import tempfile
import time
import http.server
import ssl
import threading


class MockHTTPSHandler(http.server.BaseHTTPRequestHandler):
    def setup(self):
        self.server.connections += 1
        try:
            self.request.do_handshake()
        except OSError as e:
            self.server.tls_failures.append(f"{type(e).__name__}: {e}")
            raise
        super().setup()

    def handle(self):
        self.got_request = False
        try:
            super().handle()
        except OSError as e:
            if not self.got_request:
                self.server.tls_failures.append(f"{type(e).__name__}: {e}")
            return
        if not self.got_request:
            self.server.tls_failures.append("ClientClosedBeforeRequest")

    def do_GET(self):
        self.got_request = True
        if self.path == "/api/v1/health":
            self.server.health_checked = True
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(b'{"status":"ok"}')
        else:
            self.send_response(404)
            self.end_headers()

    def log_message(self, format, *args):
        pass  # Suppress output


class RecordingHTTPServer(http.server.ThreadingHTTPServer):
    """Records failed TLS handshakes so the test can see the client reject the cert.

    The handshake runs in the handler thread so a stalled client cannot block
    accepting. With TLS 1.3 the server finishes its handshake before the client
    verifies the certificate, so the rejection can surface while reading the
    request instead; a connection that ends without a request is recorded too.
    """

    daemon_threads = True

    def __init__(self, *args, **kwargs):
        self.tls_failures = []
        self.connections = 0
        super().__init__(*args, **kwargs)

    def handle_error(self, request, client_address):
        pass


def run_test():
    with tempfile.TemporaryDirectory() as tmpdir:
        key_path = os.path.join(tmpdir, "key.pem")
        cert_path = os.path.join(tmpdir, "cert.pem")

        # Generate self-signed certificate
        try:
            subprocess.run(
                [
                    "openssl",
                    "req",
                    "-new",
                    "-newkey",
                    "rsa:2048",
                    "-days",
                    "1",
                    "-nodes",
                    "-x509",
                    "-subj",
                    "/CN=localhost",
                    "-keyout",
                    key_path,
                    "-out",
                    cert_path,
                ],
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except Exception as e:
            print(f"Error generating self-signed cert: {e}", file=sys.stderr)
            sys.exit(1)

        # Start Mock HTTPS Server on ephemeral port
        server = RecordingHTTPServer(("127.0.0.1", 0), MockHTTPSHandler)
        server.health_checked = False
        port = server.server_port

        # Wrap socket with SSL
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        context.load_cert_chain(certfile=cert_path, keyfile=key_path)
        server.socket = context.wrap_socket(
            server.socket, server_side=True, do_handshake_on_connect=False
        )

        server_thread = threading.Thread(target=server.serve_forever)
        server_thread.daemon = True
        server_thread.start()

        # Accept either a build tree or an installed package.
        override = os.environ.get("LEMONADE_TRAY_BINARY")
        if override:
            binary_path = override
        else:
            binary_path = "./build/lemonade-tray"
            if not os.path.exists(binary_path):
                binary_path = shutil.which("lemonade-tray") or binary_path
        if not os.path.exists(binary_path):
            print(f"lemonade-tray binary not found at {binary_path}", file=sys.stderr)
            sys.exit(1)

        runtime_dir = os.path.join(tmpdir, "runtime")
        os.makedirs(runtime_dir, mode=0o700, exist_ok=True)

        def run_tray(skip_verify, wait):
            env = os.environ.copy()
            env.pop("LEMONADE_SKIP_VERIFY", None)
            if skip_verify:
                env["LEMONADE_SKIP_VERIFY"] = "1"
            env["XDG_RUNTIME_DIR"] = runtime_dir
            env["RUNTIME_DIRECTORY"] = runtime_dir
            server.health_checked = False
            server.tls_failures.clear()
            server.connections = 0

            proc = subprocess.Popen(
                [
                    binary_path,
                    "--host",
                    f"https://localhost:{port}",
                    "--port",
                    str(port),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=env,
            )

            reached = False
            start_time = time.time()
            while time.time() - start_time < wait:
                if server.health_checked:
                    reached = True
                    break
                if not skip_verify and server.tls_failures:
                    break
                if proc.poll() is not None:
                    break
                time.sleep(0.1)

            proc.terminate()
            out = err = ""
            try:
                out, err = proc.communicate(timeout=1)
            except subprocess.TimeoutExpired:
                proc.kill()
                try:
                    out, err = proc.communicate(timeout=1)
                except Exception:
                    pass
            return (
                reached,
                list(server.tls_failures) + [f"connections={server.connections}"],
                out,
                err,
            )

        # With verification disabled the TLS handshake must complete.
        success, _, stdout_data, stderr_data = run_tray(skip_verify=True, wait=5)

        # By default the untrusted self-signed certificate must be rejected. Require
        # evidence of the rejection (the client aborting the handshake with a
        # certificate alert) so a startup failure or timeout cannot pass.
        rejected = False
        if success:
            reached, failures, out2, err2 = run_tray(skip_verify=False, wait=30)
            alert = any(
                marker in f.upper()
                for f in failures
                for marker in (
                    "UNKNOWN_CA",
                    "CERTIFICATE",
                    "BAD_CERT",
                    "CONNECTIONRESETERROR",
                    "CONNECTIONABORTEDERROR",
                    "BROKENPIPEERROR",
                    "EOF OCCURRED",
                    "CLIENTCLOSEDBEFOREREQUEST",
                )
            )
            rejected = (not reached) and alert
            if not rejected:
                stdout_data = out2
                stderr_data = (
                    f"Certificate rejection not observed "
                    f"(health reached={reached}, handshake failures={failures})\n{err2}"
                )

        server.shutdown()
        server.server_close()

        if success and rejected:
            print(
                "[PASS] HTTPS Tray E2E Smoke Test passed (TLS works, untrusted cert rejected by default)."
            )
            sys.exit(0)
        else:
            print("[FAIL] HTTPS Tray E2E Smoke Test failed.", file=sys.stderr)
            print(f"Stdout: {stdout_data}", file=sys.stderr)
            print(f"Stderr: {stderr_data}", file=sys.stderr)
            sys.exit(1)


if __name__ == "__main__":
    run_test()
