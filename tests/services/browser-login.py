"""Synthetic OAuth exchanges. Private URLs travel only over the fixture pipe."""
import base64
import hashlib
import http.client
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from urllib.parse import parse_qsl, urlencode, urlsplit


def encode(data):
    return base64.urlsafe_b64encode(data).decode().rstrip("=")


claim = {"https://api.openai.com/auth": {"chatgpt_account_id": "test-account"}}
jwt = "header." + encode(json.dumps(claim).encode()) + ".sig"
paths = {"openai": "/api/accounts/oauth/token", "anthropic": "/v1/oauth/token", "openai-codex": "/oauth/token", "openrouter": "/api/v1/auth/keys"}


class Exchange(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == paths[provider]
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        body = dict(parse_qsl(raw.decode())) if provider in ("openai-codex", "openai") else json.loads(raw)
        if body.get("grant_type") == "refresh_token":
            assert body["client_id"] == "issued+&" and body["refresh_token"] == "rotation"
            self.send_response(200)
            self.end_headers()
            self.wfile.write(json.dumps(dict(access_token="fresh", refresh_token="next", expires_in=3600,
                                             scope="chatgpt.tokens.use.direct")).encode())
            return
        assert body["code"] == "grant+&="
        verifier = body["code_verifier"]
        assert len(verifier) == 43 and encode(hashlib.sha256(verifier.encode()).digest()) == params["code_challenge"]
        assert not (root / "auth.json.lock").exists()
        if provider == "openrouter":
            assert body["code_challenge_method"] == "S256"
            tokens = {"key": "fixture-key"}
        else:
            assert body["redirect_uri"] == redirect and body["client_id"] == ("issued+&" if provider == "openai" else params["client_id"])
            assert body["grant_type"] == "authorization_code"
            if provider == "anthropic":
                assert body["state"] == verifier == params["state"]
            tokens = dict(access_token=jwt if provider == "openai-codex" else "fixture-key",
                          refresh_token="rotation", expires_in=3600)
            if provider == "openai":
                assert body["resource"] == params["resource"] == "https://api.openai.com/v1"
                tokens.update(scope="openid chatgpt.tokens.use.direct", id_token="" if mode == "badid" else "id")
        calls.append(1)
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps({} if mode == "badtoken" else tokens).encode())


def callback(path, query):
    client = http.client.HTTPConnection("127.0.0.1", urlsplit(redirect).port, timeout=4)
    client.request("GET", path + "?" + urlencode(query))
    response = client.getresponse()
    assert b"fixture-key" not in response.read()
    client.close()
    return response.status


with tempfile.TemporaryDirectory() as tmp, http.server.HTTPServer(("127.0.0.1", 0), Exchange) as server:
    root = Path(tmp)
    auth = root / "auth.json"
    auth.write_text('{"other":{"type":"api_key","key":"untouched"}}')
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = dict(os.environ, HOME=tmp, NO_PROXY="*", no_proxy="*")
    origin = "http://127.0.0.1:" + str(server.server_port)
    cases = [(name, "ok") for name in paths] + [
        ("openai", "badid"), ("openai", "paste-ok"), ("anthropic", "paste-copy-ok"), ("openrouter", "paste-ok"), ("openai-codex", "paste-invalid"),
        ("anthropic", "denied"), ("openrouter", "badtoken"), ("openai-codex", "cancel")]
    challenges = set()
    for provider, mode in cases:
        calls = []
        before = auth.read_bytes()
        cmd = [Path(sys.argv[1]).resolve(), root, provider, origin, "browser-" + mode]
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              env=env, cwd=root, text=True) as proc:
            try:
                url = urlsplit(proc.stdout.readline().strip())
                assert url.scheme == "https"
                params = dict(parse_qsl(url.query))
                assert params["code_challenge_method"] == "S256"
                assert params["code_challenge"] not in challenges
                challenges.add(params["code_challenge"])
                redirect = params.get("redirect_uri") or params["callback_url"]
                path = urlsplit(redirect).path
                query = dict(error="access_denied") if mode == "denied" else dict(code="grant+&=")
                if provider != "openrouter":
                    query["state"] = params["state"]
                if provider == "openai":
                    assert params["ext_agent_host_id"] == "urn:uuid:abcdef01-0123-4567-89ab-0123456789ab"
                    assert params["nonce"] != params["state"] and params["client_id"] == "dynamic_agent_client"
                    query["client_id"] = "issued+&"
                if "paste" in mode:
                    if "copy" in mode:
                        assert redirect == "https://platform.claude.com/oauth/code/callback"
                        value = "grant+&=#" + params["state"]
                    else:
                        if mode == "paste-invalid":
                            query["state"] = "wrong"
                        value = redirect + "?" + urlencode(query)
                    proc.stdin.write(value + "\n")
                    proc.stdin.flush()
                elif mode != "cancel":
                    assert callback("/unrelated", query) == 404
                    if provider != "openrouter":
                        assert callback(path, dict(query, state="wrong")) == 400
                    assert not calls
                    assert callback(path, query) == (200 if mode == "ok" else 400)
                assert proc.wait(timeout=5) == 0, (provider, mode, proc.stderr.read())
            finally:
                if proc.poll() is None:
                    proc.kill()
        assert len(calls) == int(mode.endswith("ok") or mode in ("badtoken", "badid"))
        if not mode.endswith("ok"):
            assert auth.read_bytes() == before
            continue
        saved = json.loads(auth.read_text())
        assert saved["other"]["key"] == "untouched"
        entry = saved[provider]
        assert entry["access"] == (jwt if provider == "openai-codex" else "fixture-key")
        if provider == "openrouter":
            assert entry["refresh"] == "" and entry["expires"] == 9007199254740991
        else:
            assert entry["refresh"] == "rotation"
        if provider == "openai":
            assert entry["clientId"] == "issued+&" and "chatgpt.tokens.use.direct" in entry["scopes"]
            entry["expires"] = 0
            auth.write_text(json.dumps(saved))
            subprocess.run([cmd[0], root, provider, origin + paths[provider], "fresh"],
                           env=env, cwd=root, timeout=5, check=True)
            assert json.loads(auth.read_text())[provider]["refresh"] == "next"
    server.shutdown()
