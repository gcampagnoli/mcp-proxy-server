#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Giovanni Campagnoli
"""End-to-end test: mcp-proxy-server + mcp-proxy-client + mock stdio MCP servers.

usage: e2e_test.py --server PATH/mcp-proxy-server --client PATH/mcp-proxy-client
"""
import argparse
import json
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_mcp_server.py")
TOKEN = "e2e-secret"
HTTP_MOCK = os.path.join(HERE, "mock_http_mcp_server.py")
EXTRA_SERVERS = {}  # HTTP upstreams, present in every configuration


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def mock_spec(name):
    return {"command": sys.executable, "args": ["-u", MOCK, name]}


def write_config(path, port, servers):
    cfg = {"listen": {"host": "127.0.0.1", "port": port}, "auth_token": TOKEN,
           "mcpServers": {**servers, **EXTRA_SERVERS}}
    with open(path, "w") as f:
        json.dump(cfg, f, indent=2)


class McpClient:
    """Drives mcp-proxy-client over stdio like an MCP host would."""

    def __init__(self, argv, stderr):
        self.proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=stderr)
        self.responses = {}
        self.notifications = queue.Queue()
        self.cv = threading.Condition()
        self.next_id = 1
        threading.Thread(target=self._reader, daemon=True).start()

    def _reader(self):
        for line in self.proc.stdout:
            msg = json.loads(line)
            if "id" in msg and "method" not in msg:
                with self.cv:
                    self.responses[msg["id"]] = msg
                    self.cv.notify_all()
            else:
                self.notifications.put(msg)

    def send(self, msg):
        self.proc.stdin.write((json.dumps(msg) + "\n").encode())
        self.proc.stdin.flush()

    def request(self, method, params=None, timeout=30):
        mid = self.next_id
        self.next_id += 1
        self.send({"jsonrpc": "2.0", "id": mid, "method": method, "params": params or {}})
        with self.cv:
            if not self.cv.wait_for(lambda: mid in self.responses, timeout):
                raise AssertionError(f"no response to {method}")
            return self.responses.pop(mid)

    def result(self, method, params=None, timeout=30):
        r = self.request(method, params, timeout)
        assert "result" in r, f"{method} failed: {r}"
        return r["result"]

    def call(self, tool, args=None, timeout=30):
        return self.result("tools/call", {"name": tool, "arguments": args or {}}, timeout)

    def tool_names(self):
        return {t["name"] for t in self.result("tools/list")["tools"]}

    def wait_notification(self, method, timeout=15):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                n = self.notifications.get(timeout=max(0.05, deadline - time.time()))
            except queue.Empty:
                break
            if n.get("method") == method:
                return n
        raise AssertionError(f"no {method} notification within {timeout}s")

    def drain(self):
        while not self.notifications.empty():
            self.notifications.get_nowait()

    def wait_tools(self, predicate, timeout=20):
        deadline = time.time() + timeout
        names = set()
        while time.time() < deadline:
            names = self.tool_names()
            if predicate(names):
                return names
            time.sleep(0.3)
        raise AssertionError(f"tool list never matched; last: {sorted(names)}")


def text_of(result):
    return result["content"][0]["text"]


def http_get(url, token=None):
    req = urllib.request.Request(url)
    if token:
        req.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(req, timeout=5) as r:
        return json.loads(r.read())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--client", required=True)
    a = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="mcp-proxy-e2e-")
    cfg_path = os.path.join(tmp, "config.json")
    port = free_port()
    base = f"http://127.0.0.1:{port}"
    http_port = free_port()
    http_mock = subprocess.Popen([sys.executable, "-u", HTTP_MOCK, str(http_port)])
    EXTRA_SERVERS["web"] = {"url": f"http://127.0.0.1:{http_port}/mcp"}
    EXTRA_SERVERS["websse"] = {"url": f"http://127.0.0.1:{http_port}/sse", "headers": {"X-Test": "1"}}
    write_config(cfg_path, port, {"alpha": mock_spec("alpha")})

    server_log = open(os.path.join(tmp, "server.log"), "w")
    client_log = open(os.path.join(tmp, "client.log"), "w")
    server = subprocess.Popen([a.server, "--config", cfg_path, "--log-level", "debug"], stderr=server_log,
                              stdout=server_log)
    client = None
    ok = False
    try:
        for _ in range(100):
            try:
                cat = http_get(base + "/v1/catalog", TOKEN)
                if all(s["status"] == "ready" for s in cat["servers"]):
                    break
            except (urllib.error.URLError, ConnectionError):
                pass
            time.sleep(0.1)
        else:
            raise AssertionError("server did not become ready")

        # auth is enforced
        try:
            http_get(base + "/v1/catalog")
            raise AssertionError("request without token accepted")
        except urllib.error.HTTPError as e:
            assert e.code == 401, e.code
        print("ok  auth")

        client = McpClient([a.client, "--server", base, "--token", TOKEN, "--log-level", "debug"], client_log)
        init = client.result("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                            "clientInfo": {"name": "e2e", "version": "0"}})
        assert init["capabilities"]["tools"]["listChanged"] is True
        assert "alpha is a mock server" in init["instructions"]
        client.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        print("ok  initialize")

        names = client.tool_names()
        assert {"proxy__reload", "proxy__status", "alpha__echo", "alpha__add", "alpha__grow"} <= names, names
        print("ok  tools/list with prefix:", sorted(names))

        assert text_of(client.call("alpha__echo", {"text": "hi"})) == "alpha:hi"
        assert text_of(client.call("alpha__add", {"a": 2, "b": 3})) == "5"
        print("ok  tools/call forwarded")

        assert text_of(client.call("web__shout", {"text": "abc"})) == "ABC"
        assert text_of(client.call("websse__shout", {"text": "sse"})) == "SSE"
        print("ok  streamable HTTP upstreams (json + sse)")

        r = client.request("tools/call", {"name": "nope__x", "arguments": {}})
        assert "error" in r and r["error"]["code"] == -32602, r
        print("ok  unknown tool rejected")

        res = client.result("resources/list")["resources"]
        assert res[0]["uri"] == "mcp-proxy://alpha/mock://hello", res
        read = client.result("resources/read", {"uri": res[0]["uri"]})
        assert read["contents"][0]["text"] == "hello from alpha"
        assert read["contents"][0]["uri"] == "mcp-proxy://alpha/mock://hello"
        print("ok  resources")

        prompts = client.result("prompts/list")["prompts"]
        assert prompts[0]["name"] == "alpha__greet"
        got = client.result("prompts/get", {"name": "alpha__greet", "arguments": {"who": "Bob"}})
        assert got["messages"][0]["content"]["text"] == "Hello Bob"
        print("ok  prompts")

        # remote list_changed -> local list_changed
        client.drain()
        assert text_of(client.call("alpha__grow")) == "extra_1"
        client.wait_notification("notifications/tools/list_changed")
        assert "alpha__extra_1" in client.tool_names()
        print("ok  remote tools/list_changed propagated")

        # configuration file edited -> new server appears
        client.drain()
        time.sleep(1.1)  # make sure the mtime changes
        write_config(cfg_path, port, {"alpha": mock_spec("alpha"), "beta": mock_spec("beta")})
        client.wait_notification("notifications/tools/list_changed", timeout=20)
        client.wait_tools(lambda n: "beta__echo" in n)
        assert text_of(client.call("beta__echo", {"text": "x"})) == "beta:x"
        print("ok  config hot-reload adds beta")

        # explicit reload tool (restart one server)
        out = text_of(client.call("proxy__reload", {"server": "beta", "restart": True}, timeout=60))
        assert "beta: ready" in out, out
        assert text_of(client.call("beta__echo", {"text": "y"})) == "beta:y"
        assert "alpha__extra_1" in client.tool_names()  # alpha was not restarted
        print("ok  proxy__reload")

        status = text_of(client.call("proxy__status"))
        assert "alpha: ready" in status and "beta: ready" in status, status
        print("ok  proxy__status")

        # remote crash -> tools vanish, then the server reconnects it
        client.drain()
        client.request("tools/call", {"name": "alpha__crash", "arguments": {}})
        client.wait_tools(lambda n: "alpha__echo" not in n, timeout=10)
        client.wait_tools(lambda n: "alpha__echo" in n, timeout=20)
        assert text_of(client.call("alpha__echo", {"text": "back"})) == "alpha:back"
        print("ok  crashed upstream reconnected")

        # server removed from config
        client.drain()
        time.sleep(1.1)
        write_config(cfg_path, port, {"alpha": mock_spec("alpha")})
        client.wait_tools(lambda n: "beta__echo" not in n)
        print("ok  config hot-reload removes beta")

        ok = True
        print("ALL TESTS PASSED")
    finally:
        if client:
            client.proc.stdin.close()
            try:
                client.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                client.proc.kill()
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
        http_mock.kill()
        server_log.close()
        client_log.close()
        if not ok:
            for name in ("server.log", "client.log"):
                print(f"----- {name}")
                with open(os.path.join(tmp, name)) as f:
                    print(f.read()[-6000:])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
