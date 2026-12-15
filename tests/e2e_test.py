#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Giovanni Campagnoli
"""End-to-end test: mcp-proxy-server + mcp-proxy-client + mock MCP servers.

usage: e2e_test.py --server PATH/mcp-proxy-server --client PATH/mcp-proxy-client [--scripts-dir DIR]

The server runs from a configuration directory laid out like the installed one
(main file, mcp-available.d, mcp-enabled.d, key pair). With --scripts-dir the
shell scripts (mcp-proxy-services, mcp-proxy-keygen, mcp-proxy-gen-tls) are
used and checked too; otherwise services are enabled by copying files.
"""
import argparse
import hashlib
import hmac
import json
import os
import queue
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_mcp_server.py")
HTTP_MOCK = os.path.join(HERE, "mock_http_mcp_server.py")
SSL_CTX = None  # set when the server speaks https


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def mock_spec(name):
    return {"command": sys.executable, "args": ["-u", MOCK, name]}


def write_json(path, data):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(data, f, indent=2)
    os.replace(tmp, path)


def http_get(url, token=None):
    req = urllib.request.Request(url)
    if token:
        req.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(req, timeout=5, context=SSL_CTX) as r:
        return json.loads(r.read())


def http_post(url, token, body, timeout=60):
    req = urllib.request.Request(url, data=json.dumps(body).encode(), method="POST")
    req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(req, timeout=timeout, context=SSL_CTX) as r:
        return json.loads(r.read())


def http_post_status(url, token, body):
    try:
        http_post(url, token, body)
        return 200
    except urllib.error.HTTPError as e:
        return e.code


def parallel_calls(base, token, server, tool, args, n):
    """n simultaneous /v1/call requests; returns (texts, seconds)."""
    import concurrent.futures

    def one(_):
        r = http_post(base + "/v1/call", token, {"server": server, "method": "tools/call",
                                                 "params": {"name": tool, "arguments": args}})
        assert "result" in r, r
        return r["result"]["content"][0]["text"]

    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(n) as ex:
        texts = list(ex.map(one, range(n)))
    return texts, time.time() - t0


def wait_for(predicate, timeout, what):
    deadline = time.time() + timeout
    while True:
        v = predicate()
        if v:
            return v
        assert time.time() < deadline, "timed out waiting for " + what
        time.sleep(0.2)


def http_status(url, token=None):
    try:
        http_get(url, token)
        return 200
    except urllib.error.HTTPError as e:
        return e.code


def expected_key(secret_pem, client, expires=0):
    secret = hashlib.sha256(b"mcp-proxy-server client key v1\n" + secret_pem).digest()
    payload = f"mcpk1.{client}.{expires}"
    return payload + "." + hmac.new(secret, payload.encode(), hashlib.sha256).hexdigest()


def run(argv, timeout=60, **kw):
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, **kw)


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


def main():
    global SSL_CTX
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", required=True)
    ap.add_argument("--client", required=True)
    ap.add_argument("--scripts-dir")
    ap.add_argument("--no-tls", action="store_true", help="the binaries were built without TLS")
    a = ap.parse_args()
    scripts = a.scripts_dir
    sh = shutil.which("sh") if scripts else None
    if scripts and not sh:
        raise SystemExit("--scripts-dir needs sh")

    tmp = tempfile.mkdtemp(prefix="mcp-proxy-e2e-")
    confdir = os.path.join(tmp, "etc")
    available = os.path.join(confdir, "mcp-available.d")
    enabled = os.path.join(confdir, "mcp-enabled.d")
    os.makedirs(available)
    os.makedirs(enabled)
    cfg_path = os.path.join(confdir, "mcp-proxy-server.json")
    crt = os.path.join(confdir, "server.crt")
    key_file = os.path.join(confdir, "server.key")

    # Key pair: the installation script, else openssl, else a plain secret (no TLS).
    tls = True
    if scripts:
        r = run([sh, os.path.join(scripts, "mcp-proxy-gen-tls"), "-d", confdir])
        assert r.returncode == 0, r.stderr
        r = run([sh, os.path.join(scripts, "mcp-proxy-gen-tls"), "-d", confdir])
        assert r.returncode != 0, "gen-tls overwrote existing keys without -f"
        with open(key_file, "rb") as f:
            key_before = f.read()
        r = run([sh, os.path.join(scripts, "mcp-proxy-gen-tls"), "-d", confdir, "-k",
                 "-n", "proxy.example.test", "-n", "10.1.2.3"])
        assert r.returncode == 0, r.stderr
        with open(key_file, "rb") as f:
            assert f.read() == key_before, "gen-tls -k changed server.key"
        if shutil.which("openssl"):
            r = run(["openssl", "x509", "-in", crt, "-noout", "-subject", "-ext", "subjectAltName"])
            assert "proxy.example.test" in r.stdout and "DNS:proxy.example.test" in r.stdout, r.stdout
            assert "IP Address:10.1.2.3" in r.stdout and "IP Address:127.0.0.1" in r.stdout, r.stdout
        print("ok  mcp-proxy-gen-tls -k: new certificate, same secret key")
    elif shutil.which("openssl") and not a.no_tls:
        r = run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                 "-days", "2", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
                 "-keyout", key_file, "-out", crt])
        assert r.returncode == 0, r.stderr
    if a.no_tls:
        tls = False
    if not os.path.exists(key_file):
        tls = False
        with open(key_file, "wb") as f:
            f.write(os.urandom(64))
    print("ok  key pair", "(tls)" if tls else "(plain http)")

    port = free_port()
    main_cfg = {"listen": {"host": "127.0.0.1", "port": port},
                "secret_key_file": "server.key",
                "max_workers": 24,
                "benchmark_ms": 200,
                "workers": {"allowed_clients": ["e2e"]},
                "services_dir": "mcp-enabled.d",
                "revoked_clients": [],
                "upload_dir": "uploads",
                "max_upload_mb": 1,
                "lock_wait_ms": 500,
                "lock_stale_sec": 60}
    if tls:
        main_cfg["public_key_file"] = "server.crt"
        SSL_CTX = ssl.create_default_context(cafile=crt)
    write_json(cfg_path, main_cfg)
    base = f"{'https' if tls else 'http'}://127.0.0.1:{port}"
    # MinGW builds of cpp-httplib cannot match IP addresses in certificates:
    # on Windows the client connects by name.
    client_base = base.replace("127.0.0.1", "localhost") if os.name == "nt" else base

    http_port = free_port()
    http_mock = subprocess.Popen([sys.executable, "-u", HTTP_MOCK, str(http_port)])
    write_json(os.path.join(available, "alpha.json"), {"mcpServers": {"alpha": mock_spec("alpha")}})
    write_json(os.path.join(available, "beta.json"), {"mcpServers": {"beta": mock_spec("beta")}})
    write_json(os.path.join(available, "web.json"), {"mcpServers": {
        "web": {"url": f"http://127.0.0.1:{http_port}/mcp"},
        "websse": {"url": f"http://127.0.0.1:{http_port}/sse", "headers": {"X-Test": "1"}}}})
    with open(os.path.join(available, "broken.json"), "w") as f:
        f.write("{ not json")

    def services(*args):
        r = run([sh, os.path.join(scripts, "mcp-proxy-services"), "-C", confdir, *args])
        assert r.returncode == 0, f"mcp-proxy-services {args}: {r.stdout} {r.stderr}"
        return r.stdout

    def enable(name):
        if scripts:
            services("enable", name)
            assert os.path.islink(os.path.join(enabled, name + ".json"))
        else:
            shutil.copy(os.path.join(available, name + ".json"), enabled)

    def disable(name):
        if scripts:
            services("disable", name)
        else:
            os.remove(os.path.join(enabled, name + ".json"))

    enable("alpha")
    enable("web")
    if scripts:
        out = services("list")
        assert "alpha" in out and "enabled" in out and "beta" in out and "disabled" in out, out
        r = run([sh, os.path.join(scripts, "mcp-proxy-services"), "-C", confdir, "enable", "nothere"])
        assert r.returncode != 0
        r = run([sh, os.path.join(scripts, "mcp-proxy-services"), "-C", confdir, "enable", "../x"])
        assert r.returncode != 0
        print("ok  mcp-proxy-services enable/list/errors")

    # Client keys.
    r = run([a.server, "--config", cfg_path, "--gen-client-key", "e2e"])
    assert r.returncode == 0, r.stderr
    key = r.stdout.strip()
    with open(key_file, "rb") as f:
        secret_pem = f.read()
    assert key == expected_key(secret_pem, "e2e"), (key, expected_key(secret_pem, "e2e"))
    bad_key = run([a.server, "--config", cfg_path, "--gen-client-key", "bad"]).stdout.strip()
    assert run([a.server, "--config", cfg_path, "--gen-client-key", "no/slash"]).returncode != 0
    if scripts:
        env = dict(os.environ, PATH=os.path.dirname(os.path.abspath(a.server)) + os.pathsep + os.environ["PATH"])
        r = run([sh, os.path.join(scripts, "mcp-proxy-keygen"), "-c", cfg_path, "-q", "e2e"], env=env)
        assert r.returncode == 0 and r.stdout.strip() == key, (r.stdout, r.stderr)
    print("ok  client keys (HMAC matches an independent implementation)")

    r = run([a.server, "--config", cfg_path, "--check-config"])
    assert r.returncode == 0 and "alpha" in r.stdout and "websse" in r.stdout and "max_workers 24" in r.stdout, r.stdout
    print("ok  --check-config")

    server_log = open(os.path.join(tmp, "server.log"), "w")
    client_log = open(os.path.join(tmp, "client.log"), "w")
    # Own process group: on Windows, Ctrl+Break can then be sent to the server alone.
    newgrp = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    server = subprocess.Popen([a.server, "--config", cfg_path, "--log-level", "debug"], stderr=server_log,
                              stdout=server_log, creationflags=newgrp)
    client = None
    ok = False
    try:
        for _ in range(100):
            try:
                cat = http_get(base + "/v1/catalog", key)
                names = {s["name"] for s in cat["servers"]}
                if names == {"alpha", "web", "websse"} and all(s["status"] == "ready" for s in cat["servers"]):
                    break
            except (urllib.error.URLError, ConnectionError, ssl.SSLError):
                pass
            time.sleep(0.1)
        else:
            raise AssertionError("server did not become ready")

        assert http_status(base + "/v1/catalog") == 401
        assert http_status(base + "/v1/catalog", key[:-1] + ("0" if key[-1] != "0" else "1")) == 401
        assert http_status(base + "/v1/catalog", "mcpk1.e2e.0") == 401
        assert http_status(base + "/v1/health") == 200
        print("ok  auth: missing/forged keys rejected")

        argv = [a.client, "--server", client_base, "--token", key, "--log-level", "debug"]
        if tls:
            argv += ["--ca-cert", crt]
        client = McpClient(argv, client_log)
        init = client.result("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                            "clientInfo": {"name": "e2e", "version": "0"}})
        assert init["capabilities"]["tools"]["listChanged"] is True
        assert "alpha is a mock server" in init["instructions"]
        client.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        print("ok  initialize")

        names = client.tool_names()
        assert {"proxy__reload", "proxy__status", "alpha__echo", "alpha__grow", "web__shout",
                "websse__shout"} <= names, names
        print("ok  tools/list with prefix:", sorted(names))

        assert text_of(client.call("alpha__echo", {"text": "hi"})) == "alpha:hi"
        assert text_of(client.call("alpha__add", {"a": 2, "b": 3})) == "5"
        assert text_of(client.call("web__shout", {"text": "abc"})) == "ABC"
        assert text_of(client.call("websse__shout", {"text": "sse"})) == "SSE"
        print("ok  tools/call forwarded (stdio, http json, http sse)")

        r = client.request("tools/call", {"name": "nope__x", "arguments": {}})
        assert "error" in r and r["error"]["code"] == -32602, r
        print("ok  unknown tool rejected")

        res = client.result("resources/list")["resources"]
        assert res[0]["uri"] == "mcp-proxy://alpha/mock://hello", res
        read = client.result("resources/read", {"uri": res[0]["uri"]})
        assert read["contents"][0]["text"] == "hello from alpha"
        prompts = client.result("prompts/list")["prompts"]
        assert prompts[0]["name"] == "alpha__greet"
        got = client.result("prompts/get", {"name": "alpha__greet", "arguments": {"who": "Bob"}})
        assert got["messages"][0]["content"]["text"] == "Hello Bob"
        print("ok  resources and prompts")

        # proxy__upload: the file lands in the shared folder <upload_dir>/ and remote tools can read it
        uploads = os.path.join(confdir, "uploads")
        payload = bytes(range(256)) * 40
        local = os.path.join(tmp, "board.bin")
        with open(local, "wb") as f:
            f.write(payload)
        up = client.call("proxy__upload", {"local_path": local})
        assert not up.get("isError"), up
        info = up["structuredContent"]
        assert os.path.normcase(os.path.realpath(info["path"])) == os.path.normcase(
            os.path.realpath(os.path.join(uploads, "board.bin"))), info
        assert not os.path.exists(os.path.join(uploads, "board.bin.lock")), "lock left behind"
        assert info["size"] == len(payload) and info["sha256"] == hashlib.sha256(payload).hexdigest(), info
        assert text_of(client.call("alpha__cat", {"path": info["path"]})) == payload.hex()
        up = client.call("proxy__upload", {"local_path": local, "remote_path": "boards/rev2/main.bin"})
        assert not up.get("isError") and up["structuredContent"]["path"].replace("\\", "/").endswith(
            "uploads/boards/rev2/main.bin"), up
        up = client.call("proxy__upload", {"local_path": local})
        assert up.get("isError") and "already exists" in text_of(up), up
        assert not client.call("proxy__upload", {"local_path": local, "overwrite": True}).get("isError")
        for bad in ("../evil.bin", "/etc/passwd", "a/../../b", "C:/x", "a\\b", ".mcp-proxy-root", "x.lock"):
            up = client.call("proxy__upload", {"local_path": local, "remote_path": bad})
            assert up.get("isError") and "invalid 'path'" in text_of(up), (bad, up)
        assert not os.path.exists(os.path.join(confdir, "evil.bin"))
        big = os.path.join(tmp, "big.bin")
        with open(big, "wb") as f:
            f.write(b"x" * (1024 * 1024 + 1))
        up = client.call("proxy__upload", {"local_path": big})
        assert up.get("isError") and "max_upload_mb" in text_of(up), up
        up = client.call("proxy__upload", {"local_path": os.path.join(tmp, "missing.bin")})
        assert up.get("isError") and "not a file" in text_of(up), up
        print("ok  proxy__upload (subdirs, overwrite, unsafe paths, size limit)")

        # proxy__download: a remote tool writes into the shared folder, the client fetches it
        client_dir = client.call("proxy__upload", {"local_path": local, "overwrite": True})["structuredContent"]["root"]
        assert os.path.normcase(os.path.realpath(client_dir)) == os.path.normcase(os.path.realpath(uploads))
        result_bytes = os.urandom(5000)
        remote_out = os.path.join(client_dir, "out", "result.ses")
        assert text_of(client.call("alpha__write", {"path": remote_out, "hex": result_bytes.hex()})) == "written"
        dl_dir = os.path.join(tmp, "downloads")
        os.makedirs(dl_dir)
        down = client.call("proxy__download", {"remote_path": "out/result.ses", "local_path": dl_dir})
        assert not down.get("isError"), down
        with open(os.path.join(dl_dir, "result.ses"), "rb") as f:
            assert f.read() == result_bytes
        assert down["structuredContent"]["sha256"] == hashlib.sha256(result_bytes).hexdigest()
        down = client.call("proxy__download", {"remote_path": "out/result.ses", "local_path": dl_dir})
        assert down.get("isError") and "already exists" in text_of(down), down
        named = os.path.join(dl_dir, "sub", "copy.ses")
        down = client.call("proxy__download", {"remote_path": remote_out, "local_path": named})  # absolute path
        assert not down.get("isError"), down
        with open(named, "rb") as f:
            assert f.read() == result_bytes
        for bad, why in (("../e2e2/x", "invalid 'path'"), (cfg_path, "can be used"),
                         ("out/missing.ses", "no such file")):
            down = client.call("proxy__download", {"remote_path": bad, "local_path": os.path.join(dl_dir, "bad")})
            assert down.get("isError") and why in text_of(down), (bad, down)
        if os.name != "nt":
            os.symlink(cfg_path, os.path.join(client_dir, "escape.json"))
            down = client.call("proxy__download", {"remote_path": "escape.json", "local_path": os.path.join(dl_dir, "e")})
            assert down.get("isError") and "can be used" in text_of(down), down
        assert not os.path.exists(os.path.join(dl_dir, "bad"))
        print("ok  proxy__download (relative/absolute, overwrite, outside paths, symlink escape)")

        # proxy__files: lists the shared folder, a subdirectory, non-recursively; never outside it
        ls = client.call("proxy__files", {})
        assert not ls.get("isError"), ls
        listing = ls["structuredContent"]
        assert os.path.normcase(os.path.realpath(listing["root"])) == os.path.normcase(os.path.realpath(client_dir))
        by_path = {e["path"]: e for e in listing["entries"]}
        for want in ("board.bin", "boards/rev2/main.bin", "out/result.ses"):
            assert by_path[want]["type"] == "file", (want, by_path)
        assert by_path["out/result.ses"]["size"] == len(result_bytes)
        assert by_path["boards"]["type"] == "directory" and by_path["board.bin"]["modified"].endswith("Z")
        assert "escape.json" not in by_path, by_path  # link leading outside is left out
        assert not any(".upload-" in p or p.endswith(".lock") or ".mcp-proxy" in p for p in by_path), by_path
        assert "out/result.ses" in text_of(ls)
        sub = client.call("proxy__files", {"remote_path": "boards", "recursive": False})["structuredContent"]
        assert [e["path"] for e in sub["entries"]] == ["boards/rev2"], sub
        for bad in ("..", confdir):
            ls = client.call("proxy__files", {"remote_path": bad})
            assert ls.get("isError"), (bad, ls)
        ls = client.call("proxy__files", {"remote_path": "nothing"})
        assert ls.get("isError") and "no such directory" in text_of(ls), ls
        print("ok  proxy__files (recursive, subdirectory, outside paths refused)")

        # .lock: while a file is open the proxy holds <file>.lock; others wait, then get "locked"
        lock = os.path.join(uploads, "board.bin.lock")
        with open(lock, "w") as f:
            f.write('{"owner": "someone else"}')
        up = client.call("proxy__upload", {"local_path": local, "overwrite": True})
        assert up.get("isError") and "locked" in text_of(up), up
        down = client.call("proxy__download", {"remote_path": "board.bin", "local_path": os.path.join(dl_dir, "l.bin")})
        assert down.get("isError") and "locked" in text_of(down), down
        ls = client.call("proxy__files", {})["structuredContent"]
        assert {e["path"]: e for e in ls["entries"]}["board.bin"].get("locked") is True, ls
        assert "[locked]" in text_of(client.call("proxy__files", {}))
        old = time.time() - 120  # older than lock_stale_sec: left over by a crash
        os.utime(lock, (old, old))
        up = client.call("proxy__upload", {"local_path": local, "overwrite": True})
        assert not up.get("isError"), up
        assert not os.path.exists(lock), "stale lock not removed"
        print("ok  .lock: open files are locked, others wait and give up, stale locks removed")

        client.drain()
        assert text_of(client.call("alpha__grow")) == "extra_1"
        client.wait_notification("notifications/tools/list_changed")
        assert "alpha__extra_1" in client.tool_names()
        print("ok  remote tools/list_changed propagated")

        client.drain()
        enable("beta")
        client.wait_notification("notifications/tools/list_changed", timeout=20)
        client.wait_tools(lambda n: "beta__echo" in n)
        assert text_of(client.call("beta__echo", {"text": "x"})) == "beta:x"
        print("ok  enabling a service starts it")

        enable("broken")
        time.sleep(3)
        assert text_of(client.call("beta__echo", {"text": "still"})) == "beta:still"
        disable("broken")
        print("ok  a broken service file does not affect the others")

        out = text_of(client.call("proxy__reload", {"server": "beta", "restart": True}, timeout=60))
        assert "beta: ready" in out, out
        assert "alpha__extra_1" in client.tool_names()  # alpha was not restarted
        status = text_of(client.call("proxy__status"))
        assert "alpha: ready" in status and "beta: ready" in status, status
        print("ok  proxy__reload / proxy__status")

        # mcp-proxy-server --reload-services / mcp-proxy-services reload: restarts every service
        client.drain()
        r = run([a.server, "--config", cfg_path, "--reload-services"], timeout=150)
        assert r.returncode == 0 and "alpha: ready" in r.stdout and "beta: ready" in r.stdout, (r.stdout, r.stderr)
        client.wait_tools(lambda n: "alpha__echo" in n and "alpha__extra_1" not in n, timeout=20)  # alpha restarted
        r = run([a.server, "--config", cfg_path, "--reload-services", "--service", "beta", "--no-restart"], timeout=150)
        assert r.returncode == 0 and "beta: ready" in r.stdout and "alpha" not in r.stdout, (r.stdout, r.stderr)
        r = run([a.server, "--config", cfg_path, "--reload-services", "--service", "nothere"], timeout=60)
        assert r.returncode != 0 and "unknown server" in r.stderr, (r.stdout, r.stderr)
        if scripts:
            env = dict(os.environ, PATH=os.path.dirname(os.path.abspath(a.server)) + os.pathsep + os.environ["PATH"])
            r = run([sh, os.path.join(scripts, "mcp-proxy-services"), "-C", confdir, "reload"], env=env, timeout=150)
            assert r.returncode == 0 and "alpha: ready" in r.stdout and "beta: ready" in r.stdout, (r.stdout, r.stderr)
            r = run([sh, os.path.join(scripts, "mcp-proxy-services"), "-C", confdir, "reload", "-n", "beta"], env=env,
                    timeout=150)
            assert r.returncode == 0 and "beta: ready" in r.stdout, (r.stdout, r.stderr)
        assert text_of(client.call("alpha__echo", {"text": "again"})) == "alpha:again"
        print("ok  --reload-services" + (" / mcp-proxy-services reload" if scripts else ""))

        client.drain()
        client.request("tools/call", {"name": "alpha__crash", "arguments": {}})
        client.wait_tools(lambda n: "alpha__echo" not in n, timeout=10)
        client.wait_tools(lambda n: "alpha__echo" in n, timeout=20)
        assert text_of(client.call("alpha__echo", {"text": "back"})) == "alpha:back"
        print("ok  crashed upstream reconnected")

        disable("beta")
        client.wait_tools(lambda n: "beta__echo" not in n)
        print("ok  disabling a service stops it")

        # Process pool: 2 processes taking 1 call each; more calls wait in line.
        write_json(os.path.join(available, "gamma.json"), {"mcpServers": {"gamma": dict(
            mock_spec("gamma"), pool={"instances": 2, "concurrency": 1, "workers": True, "worker_instances": 2})}})
        enable("gamma")
        client.wait_tools(lambda n: "gamma__slow" in n, timeout=30)

        def gamma_pool():
            for s in http_get(base + "/v1/catalog", key)["servers"]:
                if s["name"] == "gamma":
                    return s["pool"]
            return None

        wait_for(lambda: (gamma_pool() or {}).get("ready") == 2, 30, "two gamma processes")
        texts, dt = parallel_calls(base, key, "gamma", "slow", {"ms": 600}, 4)
        pids = {t.split(":")[1] for t in texts}
        assert len(pids) == 2 and all(t.endswith(":server") for t in texts), texts
        assert dt >= 1.1, f"4 calls of 0.6 s on 2 single-call processes took {dt:.2f} s"
        print(f"ok  pool: 2 processes x 1 call, 4 calls in {dt:.2f} s")

        # request_timeout_ms of a service replaces the global timeout for its calls;
        # the client reads it from the catalog and a caller's timeout_ms still wins.
        write_json(os.path.join(available, "eps.json"), {"mcpServers": {"eps": dict(
            mock_spec("eps"), request_timeout_ms=1000)}})
        enable("eps")
        client.wait_tools(lambda n: "eps__slow" in n, timeout=30)
        cat = {s["name"]: s for s in http_get(base + "/v1/catalog", key)["servers"]}
        assert cat["eps"]["requestTimeoutMs"] == 1000, cat["eps"]
        assert cat["alpha"]["requestTimeoutMs"] == 120000, cat["alpha"]
        slow = {"server": "eps", "method": "tools/call", "params": {"name": "slow", "arguments": {"ms": 1800}}}
        r = http_post(base + "/v1/call", key, slow)
        assert r.get("error", {}).get("code") == -32001, r
        r = http_post(base + "/v1/call", key, dict(slow, timeout_ms=5000))
        assert "result" in r, r
        r = client.call("eps__slow", {"ms": 1800})
        assert r.get("isError"), r
        r = client.call("eps__slow", {"ms": 100})
        assert not r.get("isError"), r
        disable("eps")
        client.wait_tools(lambda n: "eps__slow" not in n)
        print("ok  request_timeout_ms of a service")

        nodes = http_get(base + "/v1/nodes", key)
        b = nodes["server"]["benchmark"]
        assert b["cpus"] >= 1 and b["ramTotalMB"] > 0 and b["cpuSingleMBps"] > 0 and b["memGBps"] > 0, b
        assert nodes["server"]["score"] == 100 and nodes["workers"] == [], nodes
        assert nodes["servicesForWorkers"] == ["gamma"], nodes
        print(f"ok  server benchmark: {b['cpus']} CPUs, {b['ramAvailableMB']}/{b['ramTotalMB']} MB, "
              f"{b['cpuSingleMBps']} MB/s single, {b['cpuMultiMBps']} MB/s all, {b['memGBps']} GB/s")

        # Worker nodes: only clients listed in workers.allowed_clients may join.
        assert http_post_status(base + "/v1/workers/register", bad_key, {"name": "x"}) == 403
        assert http_post_status(base + "/v1/workers/poll", key, {"id": "0123456789abcdef"}) == 404
        worker_log = open(os.path.join(tmp, "worker.log"), "w")
        w1files = os.path.join(tmp, "w1files")  # the worker's replica of the shared folder
        wargv = [a.client, "--server", client_base, "--token", key, "--worker", "--name", "w1", "--bench-ms", "200",
                 "--files-dir", w1files, "--log-level", "debug"]
        if tls:
            wargv += ["--ca-cert", crt]
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        worker = subprocess.Popen(wargv, stdin=subprocess.DEVNULL, stdout=worker_log, stderr=worker_log,
                                  env=dict(os.environ, MOCK_NODE="worker"), creationflags=flags)
        try:
            def w1_gamma():
                ws = http_get(base + "/v1/nodes", key)["workers"]
                if len(ws) == 1 and ws[0]["services"].get("gamma", {}).get("capacity") == 2:
                    return ws[0]
                return None

            w1 = wait_for(w1_gamma, 40, "worker w1 running gamma")
            assert w1["name"] == "w1" and w1["client"] == "e2e", w1
            assert w1["benchmark"]["cpus"] >= 1 and w1["benchmark"]["cpuSingleMBps"] > 0, w1
            assert isinstance(w1["score"], int) and w1["score"] > 0, w1
            # Warm-up: the worker opens its connections (new ones are slow on Windows).
            parallel_calls(base, key, "gamma", "slow", {"ms": 50}, 8)
            texts, dt = parallel_calls(base, key, "gamma", "slow", {"ms": 800}, 8)
            where = {t.split(":")[2] for t in texts}
            assert where == {"server", "worker"}, texts
            assert dt < 2.8, f"8 calls of 0.8 s on 4 slots took {dt:.2f} s (2 slots would take 3.2 s)"
            pool = gamma_pool()
            assert pool["slots"] == 4 and pool["busy"] == 0 and len(pool["workers"]) == 1, pool
            print(f"ok  worker node w1 joined (score {w1['score']}): 8 calls on 2+2 processes in {dt:.2f} s")

            # A service with no process on the server: only workers run it.
            write_json(os.path.join(available, "delta.json"), {"mcpServers": {"delta": dict(
                mock_spec("delta"), pool={"instances": 0, "workers": True, "worker_instances": 1})}})
            enable("delta")
            client.wait_tools(lambda n: "delta__slow" in n, timeout=40)
            assert text_of(client.call("delta__slow", {"ms": 10})).endswith(":worker")
            out = text_of(client.call("proxy__nodes"))
            assert "worker w1" in out and "delta" in out and "score 100" in out, out
            print("ok  service run by worker nodes only; proxy__nodes")

            # On-demand replication: the worker fetches the files a call names (paths rewritten
            # to its replica) and sends back what the tool wrote before answering.
            board = os.path.join(uploads, "board.bin")
            assert not os.path.exists(os.path.join(w1files, "board.bin"))
            assert text_of(client.call("delta__cat", {"path": board})) == payload.hex()
            with open(os.path.join(w1files, "board.bin"), "rb") as f:
                assert f.read() == payload
            assert not os.path.exists(os.path.join(w1files, "boards")), "only the named file is replicated"
            new_payload = os.urandom(3000)
            local2 = os.path.join(tmp, "board2.bin")
            with open(local2, "wb") as f:
                f.write(new_payload)
            assert not client.call("proxy__upload", {"local_path": local2, "remote_path": "board.bin",
                                                     "overwrite": True}).get("isError")
            assert text_of(client.call("delta__cat", {"path": board})) == new_payload.hex()  # changed: fetched again
            out_bytes = os.urandom(4000)
            out_path = os.path.join(uploads, "work", "fromworker.ses")
            r = client.call("delta__write", {"path": out_path, "hex": out_bytes.hex()})
            assert text_of(r) == "written", r
            with open(out_path, "rb") as f:  # on the server as soon as the call returned
                assert f.read() == out_bytes
            assert os.path.exists(os.path.join(w1files, "work", "fromworker.ses"))
            assert not os.path.exists(out_path + ".lock")
            # A file deleted on the server: the worker drops its stale copy when a call names it.
            os.remove(out_path)
            r = client.call("delta__cat", {"path": out_path})
            assert r.get("isError") or "error" in json.dumps(r).lower(), r
            assert not os.path.exists(os.path.join(w1files, "work", "fromworker.ses"))
            print("ok  files replicated on demand to the worker and back (paths rewritten, .lock released)")
        finally:
            if worker.poll() is None:
                if os.name == "nt":
                    worker.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    worker.terminate()
            try:
                worker.wait(timeout=20)
            except subprocess.TimeoutExpired:
                worker.kill()
            worker_log.close()
        client.wait_tools(lambda n: "delta__slow" not in n, timeout=20)
        assert http_get(base + "/v1/nodes", key)["workers"] == []
        texts, _ = parallel_calls(base, key, "gamma", "slow", {"ms": 10}, 2)
        assert all(t.endswith(":server") for t in texts), texts
        print("ok  stopped worker unregistered: its services went away, the server's stay")
        disable("delta")
        disable("gamma")

        assert http_status(base + "/v1/catalog", bad_key) == 200
        main_cfg["revoked_clients"] = ["bad"]
        time.sleep(1.1)
        write_json(cfg_path, main_cfg)
        deadline = time.time() + 10
        while http_status(base + "/v1/catalog", bad_key) != 401:
            assert time.time() < deadline, "revocation not applied"
            time.sleep(0.3)
        assert http_status(base + "/v1/catalog", key) == 200
        print("ok  revoked client refused, others still accepted")

        # Closing in order: a signal to the server while a worker is connected and calls are in flight.
        # The worker is told and closes its services, the calls end with an error, the server leaves in
        # time, and the worker stays up waiting for it.
        enable("gamma")
        client.wait_tools(lambda n: "gamma__slow" in n, timeout=30)
        w2files = os.path.join(tmp, "w2files")
        w2argv = ["w2" if x == "w1" else (w2files if x == w1files else x) for x in wargv]
        worker2_log = open(os.path.join(tmp, "worker2.log"), "w")
        worker2 = subprocess.Popen(w2argv, stdin=subprocess.DEVNULL, stdout=worker2_log, stderr=worker2_log,
                                   env=dict(os.environ, MOCK_NODE="worker"), creationflags=newgrp)
        try:
            def w2_gamma():
                return any(w["name"] == "w2" and w["services"].get("gamma", {}).get("capacity") == 2
                           for w in http_get(base + "/v1/nodes", key)["workers"])

            wait_for(w2_gamma, 40, "worker w2 running gamma")
            import concurrent.futures

            def long_call(_):
                t = time.time()
                try:
                    r = http_post(base + "/v1/call", key, {"server": "gamma", "method": "tools/call",
                                                           "params": {"name": "slow", "arguments": {"ms": 60000}}},
                                  timeout=40)
                    return "answer", r, time.time() - t
                except Exception as e:  # the connection may be cut once the server has left
                    return "exception", repr(e), time.time() - t

            ex = concurrent.futures.ThreadPoolExecutor(4)
            futs = [ex.submit(long_call, i) for i in range(4)]
            time.sleep(1.5)  # the calls are running, on this machine and on the worker
            t0 = time.time()
            server.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGINT)
            rc = server.wait(timeout=25)
            took = time.time() - t0
            assert rc == 0, f"exit code {rc}"
            assert took < 9, f"the server took {took:.1f} s to close"
            for kind, r, dt in (f.result(timeout=25) for f in futs):
                assert dt < 15, (kind, r, dt)
                if kind == "answer":
                    assert "error" in r or r.get("result", {}).get("isError"), r
            assert worker2.poll() is None, "the worker must stay up, waiting for the server"
            wait_for(lambda: "closing the services in order" in open(worker2_log.name).read(), 10,
                     "the worker's notice")
            print(f"ok  signal: server closed in {took:.1f} s, workers told, calls in flight ended")
        finally:
            if worker2.poll() is None:
                if os.name == "nt":
                    worker2.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    worker2.terminate()
            try:
                worker2.wait(timeout=20)
            except subprocess.TimeoutExpired:
                worker2.kill()
            worker2_log.close()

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
            for name in ("server.log", "client.log", "worker.log", "worker2.log"):
                if not os.path.exists(os.path.join(tmp, name)):
                    continue
                print(f"----- {name}")
                with open(os.path.join(tmp, name)) as f:
                    print(f.read()[-6000:])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
