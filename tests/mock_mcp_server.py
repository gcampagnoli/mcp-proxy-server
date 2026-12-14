#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Giovanni Campagnoli
"""Tiny stdio MCP server used by the end-to-end test.

Tools: echo, add, grow (adds a tool and sends tools/list_changed), crash,
write, cat, slow (sleeps, then names the process and the node it runs on).
Resource: mock://hello. Prompt: greet.
"""
import json
import sys

NAME = sys.argv[1] if len(sys.argv) > 1 else "mock"
extra_tools = []


def send(msg):
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()


def tools():
    base = [
        {"name": "echo", "description": "Echo the text back",
         "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}, "required": ["text"]}},
        {"name": "add", "description": "Add two numbers",
         "inputSchema": {"type": "object", "properties": {"a": {"type": "number"}, "b": {"type": "number"}}}},
        {"name": "grow", "description": "Add a new tool at runtime", "inputSchema": {"type": "object"}},
        {"name": "crash", "description": "Exit the process", "inputSchema": {"type": "object"}},
        {"name": "write", "description": "Write hex data to a file",
         "inputSchema": {"type": "object", "properties": {"path": {"type": "string"}, "hex": {"type": "string"}}}},
        {"name": "cat", "description": "Return the contents of a file (hex)",
         "inputSchema": {"type": "object", "properties": {"path": {"type": "string"}}}},
        {"name": "slow", "description": "Sleep, then return name:pid:node",
         "inputSchema": {"type": "object", "properties": {"ms": {"type": "integer"}}}},
    ]
    return base + [{"name": t, "description": "dynamic tool", "inputSchema": {"type": "object"}} for t in extra_tools]


def text(t):
    return {"content": [{"type": "text", "text": t}]}


def handle(msg):
    method = msg.get("method")
    mid = msg.get("id")
    params = msg.get("params") or {}
    if mid is None:
        return
    if method == "initialize":
        result = {"protocolVersion": params.get("protocolVersion", "2025-06-18"),
                  "capabilities": {"tools": {"listChanged": True}, "resources": {}, "prompts": {}},
                  "serverInfo": {"name": NAME, "version": "1.0"},
                  "instructions": f"{NAME} is a mock server."}
    elif method == "tools/list":
        result = {"tools": tools()}
    elif method == "tools/call":
        name = params.get("name")
        args = params.get("arguments") or {}
        if name == "echo":
            result = text(f"{NAME}:{args.get('text', '')}")
        elif name == "add":
            result = text(str(args.get("a", 0) + args.get("b", 0)))
        elif name == "grow":
            extra_tools.append(f"extra_{len(extra_tools) + 1}")
            result = text(extra_tools[-1])
            send({"jsonrpc": "2.0", "id": mid, "result": result})
            send({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})
            return
        elif name == "write":
            import os
            os.makedirs(os.path.dirname(args["path"]), exist_ok=True)
            with open(args["path"], "wb") as f:
                f.write(bytes.fromhex(args["hex"]))
            result = text("written")
        elif name == "cat":
            try:
                with open(args["path"], "rb") as f:
                    result = text(f.read().hex())
            except OSError as e:
                result = {"content": [{"type": "text", "text": f"error: {e}"}], "isError": True}
        elif name == "slow":
            import os
            import time
            time.sleep(args.get("ms", 100) / 1000)
            result = text(f"{NAME}:{os.getpid()}:{os.environ.get('MOCK_NODE', 'server')}")
        elif name == "crash":
            sys.exit(3)
        elif name in extra_tools:
            result = text(f"{name} called")
        else:
            send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": f"unknown tool {name}"}})
            return
    elif method == "resources/list":
        result = {"resources": [{"uri": "mock://hello", "name": "hello", "mimeType": "text/plain"}]}
    elif method == "resources/templates/list":
        result = {"resourceTemplates": []}
    elif method == "resources/read":
        result = {"contents": [{"uri": params.get("uri"), "mimeType": "text/plain", "text": f"hello from {NAME}"}]}
    elif method == "prompts/list":
        result = {"prompts": [{"name": "greet", "description": "Greeting",
                               "arguments": [{"name": "who", "required": True}]}]}
    elif method == "prompts/get":
        who = (params.get("arguments") or {}).get("who", "?")
        result = {"messages": [{"role": "user", "content": {"type": "text", "text": f"Hello {who}"}}]}
    elif method == "ping":
        result = {}
    else:
        send({"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": "method not found"}})
        return
    send({"jsonrpc": "2.0", "id": mid, "result": result})


for line in sys.stdin:
    line = line.strip()
    if line:
        handle(json.loads(line))
