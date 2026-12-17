"""PanGu Bedrock shared profile integration. Only synthetic data and loopback."""
from bedrock_fixture import frame
import hashlib
import hmac
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from urllib.parse import quote

MODEL = "anthropic.claude-sonnet-4-6"
events = b"".join([
    frame("messageStart", dict(role="assistant")),
    frame("contentBlockDelta", dict(contentBlockIndex=0, delta=dict(text="ok"))),
    frame("contentBlockStop", dict(contentBlockIndex=0)),
    frame("messageStop", dict(stopReason="end_turn")),
    frame("metadata", dict(usage=dict(inputTokens=2, outputTokens=1))),
])


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        calls.append((self.path, self.headers, data))
        self.send_response(200)
        self.send_header("Content-Type", "application/vnd.amazon.eventstream")
        self.send_header("Content-Length", str(len(events)))
        self.end_headers()
        self.wfile.write(events)


def verify(call, identity, region, token=None, route="proxy", model=MODEL):
    path, headers, data = call
    assert path == f"/{route}/model/{quote(model, safe='')}/converse-stream"
    assert b"AWS_" not in data and b"fixture-" not in data
    auth = headers["Authorization"]
    if identity == "bearer":
        assert auth == "Bearer fixture-bearer"
        return
    date = headers["X-Amz-Date"]
    scope = date[:8] + "/" + region + "/bedrock/aws4_request"
    assert auth.startswith("AWS4-HMAC-SHA256 Credential=" + identity + "/" + scope + ",")
    assert headers.get("X-Amz-Security-Token") == token
    names = auth.split("SignedHeaders=")[1].split(",")[0]
    canonical = "".join(k + ":" + headers[k].strip() + "\n" for k in names.split(";"))
    key = ("AWS4fixture-" + identity).encode()
    for part in scope.split("/"):
        key = hmac.digest(key, part.encode(), "sha256")
    # libcurl 8.5 signs the escaped wire path directly. 8.22 escapes it
    # again for the canonical URI. The actual wire path is fixed above.
    for uri in dict.fromkeys((quote(path, safe="/"), path)):
        request = "\n".join(["POST", uri, "", canonical, names, hashlib.sha256(data).hexdigest()])
        message = "\n".join(["AWS4-HMAC-SHA256", date, scope, hashlib.sha256(request.encode()).hexdigest()])
        if auth.endswith("Signature=" + hmac.digest(key, message.encode(), "sha256").hex()):
            return
    raise AssertionError("invalid SigV4 signature")


def invoke(args, extra):
    before = {p: p.read_bytes() for p in (auth, config, creds) if p.exists()}
    result = subprocess.run(args, env={**env, **extra}, capture_output=True, timeout=8)
    assert b"fixture-" not in result.stdout + result.stderr
    assert result.returncode == 0, (result.returncode, result.stderr[:80] if
                                   result.stderr.startswith(b"profile check at ") else b"")
    assert all(p.read_bytes() == content for p, content in before.items())
    return result.stdout


def available(expected, **extra):
    calls.clear()
    data = invoke([sys.argv[2], tmp, "amazon-bedrock"], extra)
    assert not calls and not Path(tmp, "auth.json.lock").exists()
    rows = data.decode().splitlines()
    assert bool(rows) == bool(expected)
    assert all(line.split("\t")[-1] == expected for line in rows)


def catalog(local, route, model):
    cfg = dict(baseUrl=base + route, env=local)
    if model != MODEL:
        cfg.update(api="bedrock-converse-stream", models=[dict(id=model, name="test")])
    return json.dumps({"providers": {"amazon-bedrock": cfg}})


def run(expected=None, *, local=None, options=None, mode="ok", model=MODEL, **extra):
    calls.clear()
    args = [sys.argv[1], tmp, mode, catalog(local or {}, "proxy", model),
            json.dumps(options or {}), model]
    if mode == "parallel":
        args.append(catalog(dict(AWS_PROFILE="green"), "second", model))
    invoke(args, extra)
    if mode == "parallel":
        assert len(calls) == 2
        first, second = sorted(calls, key=lambda call: call[0])
        verify(first, "blue", "eu-central-1", "fixture-session")
        verify(second, "green", "ap-south-1", route="second")
    elif expected:
        assert len(calls) == 1
        verify(calls[0], *expected, model=model)
    else:
        assert not calls


with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
    calls = []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d/" % server.server_port
    env = {k: v for k, v in os.environ.items() if k.upper() in ("PATH", "SYSTEMROOT", "TEMP", "TMP")}
    env.update(HOME=tmp, USERPROFILE=tmp, APPDATA=tmp)
    ambient = dict(AWS_ACCESS_KEY_ID="ambient", AWS_SECRET_ACCESS_KEY="fixture-ambient",
                   AWS_SESSION_TOKEN="fixture-ambient-token")
    blue = ("blue", "eu-central-1", "fixture-session")
    green = ("green", "ap-south-1")
    auth = Path(tmp, "auth.json")
    config = Path(tmp, ".aws", "config")
    creds = config.with_name("credentials")
    creds.parent.mkdir()
    available(None)
    config.write_text("""[default]
region=us-east-2
[profile blue]
region = eu-central-1 ; config wins
aws_access_key_id=discarded
aws_secret_access_key=discarded
[profile green]
region=ap-south-1
aws_access_key_id=green
aws_secret_access_key=fixture-green
[profile web]
role_arn=arn:aws:iam::123456789012:role/testing
role_session_name=session
web_identity_token_file=unread-assertion
[profile broken]
aws_access_key_id=unfinished
""")
    creds.write_bytes(b"[default]\r\naws_access_key_id = basic\r\naws_secret_access_key = fixture-basic\r\n"
                      b"[blue]\r\naws_access_key_id=blue\r\naws_secret_access_key=fixture-blue\r\n"
                      b"aws_session_token=fixture-session\r\nregion=us-west-1\r\n")
    available("ambient")
    run(("basic", "us-east-2"))
    run(mode="local", **ambient)
    run(blue, AWS_PROFILE="blue")
    run(("ambient", "eu-central-1", "fixture-ambient-token"), AWS_PROFILE="blue", **ambient)
    run(blue, local=dict(AWS_PROFILE="blue"), AWS_PROFILE="green", **ambient)
    run(green, local=dict(AWS_PROFILE="blue"), options=dict(profile="green"), **ambient)
    run(("green", "us-west-1"), options=dict(profile="green"), AWS_DEFAULT_REGION="us-west-1")
    run(("green", "ca-central-1"), options=dict(profile="green", region="ca-central-1"),
        AWS_REGION="us-west-1")
    run(("green", "us-gov-west-1"), options=dict(profile="green", region="eu-west-1"),
        model="arn:aws-us-gov:bedrock:us-gov-west-1:123:application-inference-profile/demo")
    run(mode="parallel", local=dict(AWS_PROFILE="blue"), **ambient)
    run(mode="cancel", options=dict(profile="blue"))
    for profile in ("missing", "broken"):
        run(mode="error", options=dict(profile=profile), **ambient)
    run(("bearer", None), options=dict(profile="missing"), AWS_BEARER_TOKEN_BEDROCK="fixture-bearer")
    auth.write_text(json.dumps({"amazon-bedrock": dict(type="api_key", env={"AWS_PROFILE": "green"})}))
    available("stored", **ambient)
    run(green, **ambient)
    run(blue, local=dict(AWS_PROFILE="blue"), **ambient)
    new_config = config.rename(Path(tmp, "custom config"))
    new_creds = creds.rename(Path(tmp, "custom credentials"))
    available(None, **ambient)
    run(mode="error", **ambient)
    custom = dict(AWS_CONFIG_FILE=str(new_config), AWS_SHARED_CREDENTIALS_FILE=str(new_creds))
    run(blue, options=dict(profile="blue"), **custom)
    run(blue, local=dict(AWS_PROFILE="blue", **custom))
    auth.write_text(json.dumps({"amazon-bedrock": dict(type="api_key", env=dict(AWS_PROFILE="blue", **custom))}))
    available("stored")
    run(blue)
    new_creds.write_bytes(b"[blue]\naws_access_key_id=a\x00b\naws_secret_access_key=invalid\n")
    available(None, **ambient)
    run(mode="error", **ambient)
    server.shutdown()
