"""Loopback MCP, authorization server and simulated browser. Never use real credentials."""
import base64
import hashlib
import json
import subprocess
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def respond(self, code, obj=None, challenge=None):
        body = b"" if obj is None else json.dumps(obj).encode()
        self.send_response(code)
        if challenge:
            self.send_header("WWW-Authenticate", challenge)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        assert "Authorization" not in self.headers
        u = urlsplit(self.path)
        if u.path == "/.well-known/oauth-protected-resource/mcp":
            resource = "/mc" if mode == "resource" else "/mcp"
            self.respond(200, dict(resource=base+resource, authorization_servers=[base+"/tenant"]))
        elif u.path == "/.well-known/oauth-authorization-server/tenant":
            methods = {"basic": ["client_secret_post", "client_secret_basic"], "post": ["client_secret_post"]}
            self.respond(200, dict(token_endpoint_auth_methods_supported=methods.get(mode, ["none"]),
                client_id_metadata_document_supported=mode == "document", issuer=base+("/other" if mode == "issuer" else "/tenant"),
                authorization_endpoint="file:///bad" if mode == "scheme" else base+"/authorize",
                token_endpoint=base+"/token", registration_endpoint=base+"/register",
                response_types_supported=["code"], code_challenge_methods_supported=["S256"]))
        elif u.path == "/authorize":
            q = parse_qs(u.query)
            assert q["client_id"] == [client_id] and q["resource"] == [base+"/mcp"]
            self.server.challenge = q["code_challenge"][0]
            self.respond(204)
        else:
            self.respond(404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/register":
            obj = json.loads(body)
            assert obj["application_type"] == "native" and obj["scope"] == "read"
            self.respond(201, {"client_id": "demo"})
        elif self.path == "/token":
            assert mode in success or mode in shared
            q = parse_qs(body.decode())
            assert q["resource"] == [base+"/mcp"]
            if mode == "basic":
                assert self.headers["Authorization"] == "Basic " + base64.b64encode(b"demo:fixture-secret").decode()
                assert "client_id" not in q and "client_secret" not in q
            else:
                assert "Authorization" not in self.headers and q["client_id"] == [client_id]
                assert q.get("client_secret") == (["fixture-secret"] if mode == "post" else None)
            if q["grant_type"] == ["refresh_token"]:
                assert q["refresh_token"] == ["rotate1"]
            else:
                digest = hashlib.sha256(q["code_verifier"][0].encode()).digest()
                assert base64.urlsafe_b64encode(digest).decode().rstrip("=") == self.server.challenge
                assert q["code"] == ["demo-code"]
            grants.append(q["grant_type"][0])
            i = len(grants) + int(mode in shared)
            self.respond(200, dict(access_token=f"demo{i}", refresh_token=f"rotate{i}", token_type="Bearer", expires_in=3600))
        else:
            assert self.path == "/mcp"
            msg = json.loads(body)
            token = self.headers.get("Authorization")
            if mode in shared:
                if token == "Bearer old":
                    assert mode == "shared"
                    rendezvous.wait(timeout=3)
                    self.respond(401, challenge='Bearer error="invalid_token"')
                    return
                assert token == "Bearer demo2"
            if not token:
                self.respond(401, challenge='Bearer scope="read"')
                return
            if msg["method"] == "notifications/initialized":
                self.respond(202)
                return
            if msg["method"] == "initialize":
                result = dict(protocolVersion="2025-11-25", capabilities={"tools": {}},
                              serverInfo={"name": "local", "version": "1"})
            elif msg["method"] == "tools/list":
                if token == "Bearer demo1":
                    self.respond(401, challenge='Bearer error="invalid_token"')
                    return
                result = {"tools": [{"name": "echo", "inputSchema": {"type": "object"}}]}
            else:
                assert msg["method"] == "tools/call"
                if token == "Bearer demo2":
                    self.respond(403, challenge='Bearer error="insufficient_scope", scope="write read"')
                    return
                assert token == "Bearer demo3"
                result = {"content": [{"type": "text", "text": "ok"}]}
            self.respond(200, {"jsonrpc": "2.0", "id": msg["id"], "result": result})

with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
    base = "http://127.0.0.1:" + str(server.server_port)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    success = ("ok", "basic", "post", "document")
    shared = ("shared", "expired")
    rendezvous = threading.Barrier(2)
    for mode in success + shared + ("state", "iss", "scheme", "issuer", "resource", "cancel"):
        grants = []
        client_id = "https://client.example/demo/client.json" if mode == "document" else "demo"
        subprocess.run([sys.argv[1], base+"/mcp", mode, base if mode in shared else base+"/other"], timeout=8, check=True)
        if mode in shared:
            assert grants == ["refresh_token"]
            continue
        assert grants == (["authorization_code", "refresh_token", "authorization_code"] if mode in success else [])
    server.shutdown()
