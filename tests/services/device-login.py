"""Local device endpoints, synthetic codes, no browser or external credentials."""
import base64
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import parse_qs

claim = {"https://api.openai.com/auth": {"chatgpt_account_id": "test-account"}}
jwt = "header." + base64.urlsafe_b64encode(json.dumps(claim).encode()).decode().rstrip("=") + ".sig"
starts = {"xai": "/oauth2/device/code", "openai-codex": "/api/accounts/deviceauth/usercode", "kimi-coding": "/api/oauth/device_authorization",
          "github-copilot": "/login/device/code", "meta": "/oidc/device/authorization/"}
polls = {"xai": "/oauth2/token", "openai-codex": "/api/accounts/deviceauth/token", "kimi-coding": "/api/oauth/token",
         "github-copilot": "/login/oauth/access_token", "meta": "/oidc/device/token/"}


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, result, code=200):
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(json.dumps(result).encode())

    def do_GET(self):
        if self.path == "/copilot_internal/v2/token":
            assert self.headers["Authorization"] == "Bearer identity"
            self.reply(dict(token="fixture-access", expires_at=int(time.time())+3600))
        else:
            assert self.path == "/copilot_internal/v2/token/models"
            assert self.headers["Authorization"] == "Bearer fixture-access"
            self.reply(dict(data=[
                dict(id="gemini-3.8-flash", model_picker_enabled=mode=="enterprise-ok", policy=dict(state="enabled")),
                dict(id="claude-fable-5", policy=dict(state="unconfigured")),
                dict(id="claude-fable-5.1", capabilities=dict(supports=dict(tool_calls=False)), policy=dict(state="unconfigured")),
                dict(id="claude-fable-5", policy=dict(state="unconfigured")),
                dict(id="unknown", policy=dict(state="unconfigured"))]))

    def do_POST(self):
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        is_json = self.headers["Content-Type"] == "application/json"
        body = json.loads(raw) if is_json else {k:v[0] for k,v in parse_qs(raw.decode()).items()}
        if self.path.endswith("/policy"):
            assert mode in ("policy-ok","policy-cancel") and self.path=="/copilot_internal/v2/token/models/claude-fable-5/policy"
            assert is_json and body=={"state":"enabled"}
            assert self.headers["Authorization"]=="Bearer fixture-access"
            assert self.headers["openai-intent"]==self.headers["x-interaction-type"]=="chat-policy"
            policies.append(self.path)
            if mode=="policy-cancel":
                (root/"interrupt").touch()
            self.reply({},429 if len(policies)==1 else 200)
            return
        if self.path == starts[provider]:
            assert body["client_id"] and is_json == (provider=="openai-codex")
            if provider=="github-copilot":
                assert body["scope"]=="read:user"
            if provider=="xai":
                assert body["scope"]=="openid profile email offline_access grok-cli:access api:access"
                assert body["referrer"]=="pangu"
            self.server.start=time.monotonic()
            uri="file:///invalid" if mode=="invalid" and provider!="xai" else "https://example.invalid/login"
            self.reply(dict(device_auth_id="device", device_code="device +&", user_code="TEST",
                            verification_uri=uri, verification_uri_complete="http://example.invalid" if provider=="xai" and mode=="invalid" else uri,
                            interval="0" if is_json else 1, expires_in=1 if mode=="expiry" else 60))
        elif self.path == polls[provider]:
            times.append(time.monotonic())
            if provider=="openai-codex":
                assert body==dict(device_auth_id="device",user_code="TEST")
                if mode=="denied":
                    self.reply(dict(error="access_denied"),400)
                elif len(times)==1:
                    self.reply({},403)
                else:
                    self.reply(dict(authorization_code="grant+/=",code_verifier="verifier"))
                return
            assert body["grant_type"]=="urn:ietf:params:oauth:grant-type:device_code"
            assert body["device_code"]=="device +&"
            if provider=="xai":
                self.reply(dict(access_token="fixture-access",refresh_token="rotation"))
            elif provider=="kimi-coding":
                if len(times)==1:
                    self.reply(dict(error="authorization_pending"),400)
                elif len(times)==2:
                    self.reply(dict(error="slow_down",interval=1),400)
                else:
                    self.reply(dict(access_token="fixture-access",refresh_token="rotation",expires_in=3600))
            else:
                self.reply(dict(access_token="identity"))
        elif self.path=="/oauth/token":
            assert body["grant_type"]=="authorization_code" and body["code"]=="grant+/="
            assert body["code_verifier"]=="verifier" and body["redirect_uri"]=="https://auth.openai.com/deviceauth/callback"
            if mode=="ok":
                assert not (root/"auth.json.lock").exists()
                saved=json.loads(auth.read_text())
                saved["parallel"]=dict(type="api_key",key="changed")
                auth.write_text(json.dumps(saved))
            if mode=="interrupt":
                (root/"auth.json.lock").mkdir()
                threading.Timer(.15,(root/"interrupt").touch).start()
            self.reply(dict(access_token=jwt if mode!="badclaim" else "invalid",refresh_token="rotation",expires_in=3600))
        else:
            assert self.path=="/muse-code/key" and self.headers["Authorization"]=="Bearer identity"
            assert self.headers["x-api-version"]=="1.0.0" and body=={}
            if mode=="interrupt":
                (root/"interrupt").touch()
                time.sleep(.1)
                return
            self.reply(dict(api_key="fixture-access"))


with tempfile.TemporaryDirectory() as tmp, http.server.HTTPServer(("127.0.0.1",0),Peer) as server:
    root=Path(tmp)
    auth=root/"auth.json"
    thread=threading.Thread(target=server.serve_forever,daemon=True)
    thread.start()
    origin="http://127.0.0.1:"+str(server.server_port)
    env=dict(os.environ,HOME=tmp,NO_PROXY="*",no_proxy="*")
    cases=[("xai","ok"),("xai","invalid"),("kimi-coding","ok"),("meta","ok"),("github-copilot","enterprise-ok"),("github-copilot","policy-ok"),("github-copilot","policy-cancel"),("github-copilot","ok"),("openai-codex","ok"),
           ("kimi-coding","invalid"),("kimi-coding","cancel"),("kimi-coding","expiry"),
           ("openai-codex","denied"),("openai-codex","badclaim"),("meta","interrupt"),("openai-codex","interrupt")]
    for provider,mode in cases:
        times=[]
        policies=[]
        before=auth.read_bytes() if auth.exists() else None
        result=subprocess.run([Path(sys.argv[1]).resolve(),root,provider,origin,"device-"+mode],timeout=10,env=env,cwd=root,capture_output=True)
        assert result.returncode==0,(provider,mode,result.stderr)
        if mode in ("interrupt","policy-cancel"):
            if mode=="policy-cancel":
                assert len(policies)==1
            (root/"interrupt").unlink()
            if provider=="openai-codex":
                (root/"auth.json.lock").rmdir()
        assert not (root/"auth.json.lock").exists()
        assert b"fixture-access" not in result.stderr+result.stdout
        if not mode.endswith("ok"):
            assert auth.read_bytes()==before
            if mode in ("invalid","cancel","expiry"):
                assert not times
            continue
        store=json.loads(auth.read_text())
        entry=store[provider]
        assert entry["type"]=="oauth" and entry["expires"]>time.time()*1000
        assert entry["refresh"]==("identity" if provider in ("meta","github-copilot") else "rotation")
        if provider=="openai-codex":
            assert entry["accountId"]=="test-account" and entry["access"]==jwt
            assert store["parallel"]["key"]=="changed" and len(times)==2
        else:
            assert entry["access"]=="fixture-access" and times[0]-server.start>=.95
        if provider=="github-copilot":
            assert entry.get("enterpriseUrl")==("ghe.example.org" if mode=="enterprise-ok" else None)
            assert "clientId" not in entry
            assert len(policies)==(2 if mode=="policy-ok" else 0)
            assert entry["availableModelIds"]==["gemini-3.8-flash"]+(["claude-fable-5"] if policies else [])
        if provider=="kimi-coding":
            assert len(times)==3
        assert all(b-a>=.95 for a,b in zip(times,times[1:]))
    server.shutdown()
    thread.join()
