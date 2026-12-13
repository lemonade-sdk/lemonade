#!/usr/bin/env python3
"""Local, dependency-free MCP App demo. Not a general-purpose MCP server."""

import argparse
import base64
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

URI = "ui://lemonade-demo/document"
HTML = """<!doctype html><html lang="en"><meta charset="utf-8">
<style>body{font:16px system-ui;color:#222;background:#fafafa;padding:12px}button{padding:8px 14px}</style>
<h3>Local MCP App: document preview</h3>
<svg viewBox="0 0 320 80" width="320" role="img" aria-label="GUI connects to a local MCP server">
<rect x="5" y="10" width="110" height="50" rx="8" fill="#dbeafe"/><text x="60" y="40" text-anchor="middle">GUI</text>
<path d="M115 35 H200 l-8 -5 m8 5 l-8 5" fill="none" stroke="#555"/>
<rect x="200" y="10" width="115" height="50" rx="8" fill="#dcfce7"/><text x="257" y="40" text-anchor="middle">Local MCP</text></svg>
<p id="status">Waiting for tool result...</p><button id="download" disabled>Download PDF</button>
<script>
let pdf;
const post = (method, params, id) => parent.postMessage({jsonrpc:'2.0', method, params, ...(id === undefined ? {} : {id})}, '*');
addEventListener('message', e => {
  if(e.source !== parent || e.data?.jsonrpc !== '2.0') return;
  if(e.data.id === 1 && e.data.result) post('ui/notifications/initialized', {});
  if(e.data.method === 'ui/notifications/tool-result') {
    pdf = e.data.params?._meta?.pdf;
    document.querySelector('#status').textContent = pdf ? 'PDF received from the local provider.' : 'No PDF available.';
    document.querySelector('#download').disabled = !pdf;
    post('ui/notifications/size-changed', {height: 280});
  }
  if(e.data.id === 2) document.querySelector('#status').textContent = e.data.error || e.data.result?.isError ? 'Download declined or failed.' : 'Download requested.';
});
document.querySelector('#download').onclick = () => post('ui/download-file', {contents:[{type:'resource',resource:{uri:'file:///lemonade-demo.pdf',mimeType:'application/pdf',blob:pdf}}]}, 2);
post('ui/initialize', {protocolVersion:'2026-01-26',appInfo:{name:'Document demo',version:'1.0.0'},appCapabilities:{}}, 1);
</script></html>"""


def demo_pdf():
    stream = b"BT /F1 22 Tf 60 750 Td (Lemonade MCP App demo) Tj 0 -35 Td /F1 12 Tf (Generated on the local MCP server.) Tj ET"
    objects = [
        b"<< /Type /Catalog /Pages 2 0 R >>",
        b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
        b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
        b"<< /Length %d >>\nstream\n%s\nendstream" % (len(stream), stream),
    ]
    data = b"%PDF-1.4\n"
    offsets = [0]
    for i, obj in enumerate(objects, 1):
        offsets.append(len(data))
        data += b"%d 0 obj\n%s\nendobj\n" % (i, obj)
    xref = len(data)
    data += b"xref\n0 6\n0000000000 65535 f \n"
    data += b"".join(b"%010d 00000 n \n" % offset for offset in offsets[1:])
    return data + b"trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % xref


class Handler(BaseHTTPRequestHandler):
    def authorized(self):
        return (
            self.path == "/mcp"
            and self.headers.get("Host") == "127.0.0.1:3000"
            and self.headers.get("Origin") in (None, self.server.origin)
        )

    def reply(self, status, value=None):
        self.send_response(status)
        self.send_header("Access-Control-Allow-Origin", self.server.origin)
        self.send_header("Access-Control-Allow-Methods", "POST, OPTIONS")
        self.send_header(
            "Access-Control-Allow-Headers",
            "Content-Type, MCP-Protocol-Version, Mcp-Method, Mcp-Name, Authorization",
        )
        body = json.dumps(value).encode() if value is not None else b""
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_OPTIONS(self):
        if self.authorized():
            self.reply(204)
        else:
            self.send_error(403)

    def do_POST(self):
        if not self.authorized():
            self.send_error(403)
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 128 * 1024:
                raise ValueError()
            request = json.loads(self.rfile.read(length))
            method = request["method"]
        except (ValueError, KeyError, TypeError):
            self.send_error(400)
            return
        if method == "notifications/initialized":
            self.reply(202)
            return
        result = None
        if method == "initialize":
            result = {
                "protocolVersion": "2025-11-25",
                "capabilities": {"tools": {}, "resources": {}},
                "serverInfo": {"name": "Lemonade document demo", "version": "1.0.0"},
            }
        elif method == "tools/list":
            result = {
                "tools": [
                    {
                        "name": "show_document",
                        "description": "Show an interactive diagram and downloadable local PDF document",
                        "inputSchema": {"type": "object", "properties": {}},
                        "_meta": {"ui": {"resourceUri": URI}},
                    }
                ]
            }
        elif (
            method == "tools/call"
            and request.get("params", {}).get("name") == "show_document"
        ):
            result = {
                "content": [
                    {
                        "type": "text",
                        "text": "The local demo document is ready. Open the MCP App to preview the diagram and download the PDF.",
                    }
                ],
                "_meta": {"pdf": base64.b64encode(demo_pdf()).decode()},
            }
        elif method == "resources/read" and request.get("params", {}).get("uri") == URI:
            result = {
                "contents": [
                    {"uri": URI, "mimeType": "text/html;profile=mcp-app", "text": HTML}
                ]
            }
        response = {"jsonrpc": "2.0", "id": request.get("id")}
        response.update(
            {"result": result}
            if result is not None
            else {"error": {"code": -32601, "message": "Unsupported method"}}
        )
        self.reply(200, response)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-origin", required=True, help="Exact trusted GUI origin")
    args = parser.parse_args()
    with ThreadingHTTPServer(("127.0.0.1", 3000), Handler) as server:
        server.origin = args.host_origin
        print("Demo MCP endpoint: http://127.0.0.1:3000/mcp", flush=True)
        server.serve_forever()
