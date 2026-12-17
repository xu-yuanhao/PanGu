"""CLI OAuth integration with synthetic loopback credentials."""
import base64
import hashlib
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlencode, urlsplit


def browse(link):
    u = urlsplit(link)
    q = parse_qs(u.query)
    assert q["client_id"] == [os.environ.get("EXPECTED_CLIENT", "demo")]
    assert q["scope"] == ["read"] and "client_secret" not in q
    assert "fixture-secret" not in link
    assert q["code_challenge_method"] == ["S256"]
    redirect = urlsplit(q["redirect_uri"][0])
    assert redirect.hostname == "127.0.0.1" and redirect.path == os.environ.get("EXPECTED_PATH", "/exact/return")
    if os.getenv("EXPECTED_PORT"):
        assert redirect.port == int(os.environ["EXPECTED_PORT"])
    Path("challenge").write_text(q["code_challenge"][0])
    if os.getenv("WAIT_ONLY"):
        return
    query = "?" + urlencode(dict(code="synthetic+code", state=q["state"][0],
                                 iss="http://" + u.netloc))
    for path, headers, expected in [
            (redirect.path + "/extra", {}, 400),
            (redirect.path, {"Host": "elsewhere.invalid"}, 400),
            (redirect.path, {}, 200)]:
        con = http.client.HTTPConnection(redirect.hostname, redirect.port, timeout=3)
        con.request("GET", path + query, headers=headers)
        assert con.getresponse().status == expected
        con.close()


class Server(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def respond(self, status, obj=None, challenge=None):
        data = json.dumps(obj).encode() if obj else b""
        self.send_response(status)
        if challenge:
            self.send_header("WWW-Authenticate", challenge)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        assert not self.headers.get("Authorization")
        if self.path == "/.well-known/oauth-protected-resource/mcp":
            self.respond(200, dict(resource=base+"/mcp", authorization_servers=[base]))
        elif self.path == "/.well-known/oauth-authorization-server":
            methods = {"basic": ["client_secret_basic"], "post": ["client_secret_post"]}
            self.respond(200, dict(token_endpoint_auth_methods_supported=methods.get(mode, ["none"]),
                client_id_metadata_document_supported=mode == "cimd", issuer=base, authorization_endpoint=base+"/authorize",
                token_endpoint=base+"/token", registration_endpoint=base+"/register",
                response_types_supported=["code"], code_challenge_methods_supported=["S256"]))
        else:
            self.respond(404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/register":
            assert mode in ("public", "named")
            assert json.loads(body)["application_type"] == "native"
            assert json.loads(body)["client_name"] == ("Atlas" if mode == "named" else "PanGu")
            self.respond(201, {"client_id": "demo"})
            return
        if self.path == "/token":
            q = parse_qs(body.decode())
            if mode == "basic":
                auth = self.headers["Authorization"]
                assert auth.startswith("Basic ") and base64.b64decode(auth[6:]) == b"demo:fixture-secret"
                assert "client_secret" not in q
            else:
                assert not self.headers.get("Authorization")
                assert q["client_id"] == [env.get("EXPECTED_CLIENT", "demo")]
                assert q.get("client_secret") == (["fixture-secret"] if mode == "post" else None)
            if q["grant_type"] == ["authorization_code"]:
                digest = hashlib.sha256(q["code_verifier"][0].encode()).digest()
                assert base64.urlsafe_b64encode(digest).decode().rstrip("=") == challenge.read_text()
                assert q["code"] == ["synthetic+code"]
            else:
                assert q["refresh_token"] == ["rotate1"]
            grants.append(q["grant_type"][0])
            i = len(grants)
            self.respond(200, dict(access_token=f"secret{i}", refresh_token=f"rotate{i}",
                                   token_type="Bearer"))
            return
        assert self.path == "/mcp"
        token = self.headers.get("Authorization")
        if not token:
            self.respond(401, challenge='Bearer scope="read"')
            return
        msg = json.loads(body)
        if msg["method"] == "notifications/initialized":
            self.respond(202)
            return
        if msg["method"] == "initialize":
            result = dict(protocolVersion="2025-11-25", capabilities={"tools": {}},
                          serverInfo={"name": "local", "version": "1"})
        else:
            assert msg["method"] == "tools/list"
            if token == "Bearer secret1":
                self.respond(401, challenge='Bearer error="invalid_token"')
                return
            assert token == "Bearer secret2"
            result = {"tools": [{"name": "echo", "inputSchema": {"type": "object"}}]}
        self.respond(200, {"jsonrpc": "2.0", "id": msg["id"], "result": result})


if sys.argv[1] == "browser":
    browse(sys.argv[2])
    sys.exit(0)

with tempfile.TemporaryDirectory() as td, ThreadingHTTPServer(("127.0.0.1", 0), Server) as server:
    root = Path(td)
    base = f"http://127.0.0.1:{server.server_port}"
    threading.Thread(target=server.serve_forever, daemon=True).start()
    mode = "public"
    grants = []
    challenge = root / "challenge"
    browser = root / "browser"
    browser.write_text('#!/bin/sh\nexec "$PY" "$TEST" browser "$1"\n')
    browser.chmod(0o700)
    env = dict(os.environ, BROWSER=str(browser), PY=sys.executable,
               TEST=str(Path(__file__).resolve()), NO_PROXY="*", no_proxy="*")
    cfg = root / "mcp.json"
    cli = str(Path(sys.argv[1]).resolve())
    entry = {"url": base+"/mcp", "enabled": False}

    def args(name, directory="agent"):
        cfg.write_text(json.dumps({"mcpServers": {"remote": entry}}))
        return [cli, "create", str(root/name), "--agent-dir", str(root/directory),
                "--mcp-config", str(cfg), "--demo", "hi"]

    def run(name, success=True, directory="agent"):
        p = subprocess.run(args(name, directory), env=env, cwd=root, capture_output=True, timeout=8)
        assert (p.returncode == 0) == success, (name, p.returncode, p.stderr)
        assert not any(x in p.stdout+p.stderr for x in
                       (b"fixture-secret", b"secret1", b"secret2", b"rotate", b"code_challenge", b"synthetic+code"))

    env.update(TEST_MCP_SECRET="fixture-secret")
    env.pop("PANGU_MCP_CIMD_BASE_URL", None)
    env.pop("NO_SUCH_MCP_SECRET", None)
    run("disabled")
    private = dict(clientId="demo", clientSecret="${TEST_MCP_SECRET}")
    for i, opt in enumerate([private, dict(clientName="Atlas"), dict(clientRegistration="cimd")]):
        entry["oauth"] = opt
        run("disabled-extra"+str(i))
    entry["oauth"] = dict(clientId="demo", scope="read")
    run("disabled-oauth")
    for i, bad in enumerate([{"callbackPort": 0}, {"callbackUrl": "http://example.com/x"},
                              {"callbackUrl": "http://localhost/x?q"}, {"clientSecret": "x"},
                              dict(clientName="   "), dict(clientName=1),
                              dict(clientRegistration="cimd", clientName="Atlas"),
                              dict(clientRegistration="cimd", clientId="demo"),
                              dict(clientRegistration="cimd", callbackUrl="http://localhost/other"),
                              dict(clientId="demo", clientSecret="!cmd"),
                              dict(clientId="demo", clientSecret="$NO_SUCH_MCP_SECRET"),
                              {"callbackUrl": "http://localhost:1212/x", "callbackPort": 1213}]):
        entry["oauth"] = bad
        run("invalid"+str(i), False)
    entry["enabled"] = True
    entry["oauth"] = dict(scope="read", callbackUrl="http://127.0.0.1/exact/return")
    run("login")
    assert grants == ["authorization_code", "refresh_token"]
    record, = (root/"agent"/"mcp-oauth").glob("*.json")
    assert record.stat().st_mode & 0o777 == 0o600
    assert json.loads(record.read_text())["refresh_token"] == "rotate2"
    challenge.unlink()
    run("reuse")
    assert not challenge.exists() and len(grants) == 2
    record.chmod(0o644)
    run("insecure", False)
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    entry["oauth"]["callbackPort"] = port
    entry["oauth"]["clientId"] = "demo"
    with subprocess.Popen(args("cancel", "other"), cwd=root, env=dict(env, WAIT_ONLY="1", EXPECTED_PORT=str(port)),
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            for _ in range(150):
                if challenge.exists() or child.poll() is not None:
                    break
                time.sleep(.02)
            assert challenge.exists()
            child.send_signal(signal.SIGINT)
            child.communicate(timeout=3)
            assert child.returncode != 0 and not list((root/"other").rglob("*.json"))
        finally:
            if child.poll() is None:
                child.kill()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", port))
    challenge.unlink()
    entry["oauth"] = dict(clientRegistration="cimd", scope="read")
    run("missing-base", False)
    env["PANGU_MCP_CIMD_BASE_URL"] = "http://localhost/oauth"
    run("insecure-base", False)
    env["PANGU_MCP_CIMD_BASE_URL"] = "https://client.example/oauth/"
    env.pop("WAIT_ONLY", None)
    for mode in ("named", "basic", "post", "cimd"):
        grants.clear()
        entry["oauth"] = dict(scope="read", callbackUrl="http://127.0.0.1/exact/return")
        if mode == "named":
            entry["oauth"].update(clientName="Atlas", clientRegistration="dcr")
        elif mode == "cimd":
            entry["oauth"] = dict(scope="read", clientRegistration="cimd")
            digest = hashlib.sha256(entry["url"].encode()).digest()[:9]
            key = base64.urlsafe_b64encode(digest).decode()
            env.update(EXPECTED_CLIENT=f"https://client.example/oauth/{key}/client.json",
                       EXPECTED_PATH=f"/callback/{key}")
        else:
            entry["oauth"].update(private)
        run(mode+"-login", directory=mode)
        assert grants == ["authorization_code", "refresh_token"]
        record, = (root/mode/"mcp-oauth").glob("*.json")
        assert "fixture-secret" not in record.read_text()
        assert json.loads(record.read_text())["client_id"] == env.get("EXPECTED_CLIENT", "demo")
        challenge.unlink()
        run(mode+"-reuse", directory=mode)
        assert not challenge.exists() and len(grants) == 2
    server.shutdown()
