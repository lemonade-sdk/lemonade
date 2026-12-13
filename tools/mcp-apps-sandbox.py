#!/usr/bin/env python3
"""Optional, local origin for the MCP Apps sandbox (no inference or MCP proxy)."""

import argparse
import ipaddress
import hashlib
import hmac
import re
import secrets
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

PORT = 13306
HTML = Path(__file__).with_name("mcp-apps-sandbox.html").read_bytes()


def host_origin(value):
    url = urlsplit(value)
    if (
        url.scheme not in ("http", "https")
        or not url.hostname
        or url.username
        or url.password
        or url.path
        or url.query
        or url.fragment
    ):
        raise ValueError("An exact origin without a path is required.")
    host = url.hostname
    try:
        ipaddress.ip_address(host)
    except ValueError:
        if not host.isascii() or not all(c.isalnum() or c in ".-" for c in host):
            raise ValueError("Invalid origin hostname.") from None
    if url.scheme == "http" and host not in ("localhost", "127.0.0.1", "::1"):
        raise ValueError("Non-local browser origins must use HTTPS.")
    # Force port validation, even when urlsplit accepted a malformed authority.
    _ = url.port
    normalized = f"{url.scheme}://{url.netloc}"
    if normalized != value or any(c in value for c in " \t\r\n;*'\""):
        raise ValueError("Invalid origin.")
    return normalized


class SandboxHandler(BaseHTTPRequestHandler):
    """Serve exactly the trusted proxy, with a fixed deny-by-default CSP."""

    def do_GET(self):
        if self.headers.get("Host") != f"127.0.0.1:{self.server.server_port}":
            self.send_error(421)
            return
        url = urlsplit(self.path)
        query = parse_qs(url.query, keep_blank_values=True)
        origins = query.get("host", [])
        nonces = query.get("nonce", [])
        if (
            url.path != "/sandbox.html"
            or set(query) != {"host", "nonce"}
            or len(origins) != 1
            or len(nonces) != 1
            or not re.fullmatch(r"[0-9a-f]{64}", nonces[0])
        ):
            self.send_error(404)
            return
        # Select the actual startup-validated value, not the query string,
        # before using it in a response header or the pairing proof.
        origin = next(
            (
                allowed
                for allowed in self.server.allowed_origins
                if allowed == origins[0]
            ),
            None,
        )
        if origin is None:
            self.send_error(403)
            return
        proof = hmac.new(
            self.server.pairing_key, f"{origin}\n{nonces[0]}".encode(), hashlib.sha256
        ).hexdigest()
        body = HTML.replace(b"__PAIRING_PROOF__", proof.encode("ascii"))
        # srcdoc inherits these response-header restrictions. Inner frames also
        # receive an opaque origin: the app cannot access or modify this proxy.
        csp = (
            "default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; "
            "style-src 'unsafe-inline'; img-src data: blob:; font-src data: blob:; "
            "media-src data: blob:; worker-src blob:; connect-src 'none'; "
            "object-src 'none'; frame-src 'none'; base-uri 'none'; form-action 'none'; "
            f"frame-ancestors {origin}"
        )
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Security-Policy", csp)
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Referrer-Policy", "no-referrer")
        self.send_header("X-DNS-Prefetch-Control", "off")
        self.send_header(
            "Permissions-Policy",
            "camera=(), microphone=(), geolocation=(), clipboard-read=(), clipboard-write=(), payment=(), usb=(), display-capture=(), serial=(), hid=(), bluetooth=()",
        )
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, _format, *args):
        # Never log URL parameters or untrusted app traffic.
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--host-origin",
        action="append",
        required=True,
        help="Exact trusted GUI origin (repeatable).",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=PORT,
        help="Listen port (0 selects a free port for testing).",
    )
    args = parser.parse_args()
    try:
        origins = {host_origin(value) for value in args.host_origin}
    except ValueError as error:
        parser.error(str(error))
    with ThreadingHTTPServer(("127.0.0.1", args.port), SandboxHandler) as server:
        if f"http://127.0.0.1:{server.server_port}" in origins:
            parser.error("The host and sandbox origins must differ.")
        server.allowed_origins = origins
        server.pairing_key = secrets.token_bytes(32)
        print(
            f"MCP Apps sandbox on http://127.0.0.1:{server.server_port}; trusted origins: {json.dumps(sorted(origins))}",
            flush=True,
        )
        print(
            f"Sandbox pairing key (keep private): {server.pairing_key.hex()}",
            flush=True,
        )
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
