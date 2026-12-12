#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Giovanni Campagnoli
"""Minimal Streamable HTTP MCP server for the end-to-end test.

usage: mock_http_mcp_server.py PORT
POST /mcp answers with application/json, POST /sse answers with text/event-stream.
"""
import json
import sys
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SESSION = str(uuid.uuid4())


def result_for(method, params):
    if method == "initialize":
        return {"protocolVersion": params.get("protocolVersion", "2025-06-18"),
                "capabilities": {"tools": {}}, "serverInfo": {"name": "http-mock", "version": "1"}}
    if method == "tools/list":
        return {"tools": [{"name": "shout", "description": "Upper-case the text",
                           "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}}}]}
    if method == "tools/call":
        text = (params.get("arguments") or {}).get("text", "")
        return {"content": [{"type": "text", "text": text.upper()}]}
    if method == "ping":
        return {}
    return None


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))))
        if body.get("method") != "initialize" and self.headers.get("Mcp-Session-Id") != SESSION:
            self.send_response(400)
            self.end_headers()
            return
        if "id" not in body:
            self.send_response(202)
            self.end_headers()
            return
        res = result_for(body["method"], body.get("params") or {})
        msg = {"jsonrpc": "2.0", "id": body["id"]}
        if res is None:
            msg["error"] = {"code": -32601, "message": "method not found"}
        else:
            msg["result"] = res
        if self.path.startswith("/sse"):
            note = {"jsonrpc": "2.0", "method": "notifications/message", "params": {"level": "info", "data": "hi"}}
            payload = f"event: message\ndata: {json.dumps(note)}\n\nevent: message\ndata: {json.dumps(msg)}\n\n"
            ctype = "text/event-stream"
        else:
            payload = json.dumps(msg)
            ctype = "application/json"
        data = payload.encode()
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Mcp-Session-Id", SESSION)
        self.end_headers()
        self.wfile.write(data)

    def do_DELETE(self):
        self.send_response(200)
        self.end_headers()


ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler).serve_forever()
