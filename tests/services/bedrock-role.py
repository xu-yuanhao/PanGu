"""Loopback-only container and Web Identity exchanges; no inherited AWS config."""
from datetime import datetime, timedelta, timezone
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
import time
from urllib.parse import parse_qs

from bedrock_fixture import frame


def signed(headers, path, raw, index):
    auth = headers["Authorization"]
    date = headers["X-Amz-Date"]
    scope = date[:8] + "/eu-west-1/bedrock/aws4_request"
    assert auth.startswith(f"AWS4-HMAC-SHA256 Credential=sensitive-id-{index}/{scope},")
    assert headers["X-Amz-Security-Token"] == f"sensitive-session-{index}"
    names = auth.split("SignedHeaders=")[1].split(",")[0]
    canonical = "".join(k + ":" + headers[k].strip() + "\n" for k in names.split(";"))
    request = "\n".join(["POST", path, "", canonical, names, hashlib.sha256(raw).hexdigest()])
    text = "\n".join(["AWS4-HMAC-SHA256", date, scope, hashlib.sha256(request.encode()).hexdigest()])
    key = f"AWS4sensitive-secret-{index}".encode()
    for segment in scope.split("/"):
        key = hmac.digest(key, segment.encode(), "sha256")
    assert auth.endswith("Signature=" + hmac.digest(key, text.encode(), "sha256").hex())


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, *_):
        if not isinstance(sys.exc_info()[1], (BrokenPipeError, ConnectionResetError)):
            self.failed = True   # Don't print raw requests or assertions with sensitive inputs.


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, data, status=200, headers=None):
        self.send_response(status)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def exchange(self, web):
        server = self.server
        server.exchange_count += 1
        index = server.exchange_count
        case = server.case
        assert not self.headers.get("X-Model") and not self.headers.get("X-Amz-Security-Token")
        if web:
            assert self.path == "/sts" and not self.headers.get("Authorization")
            assert self.headers.get_content_type() == "application/x-www-form-urlencoded"
            fields = parse_qs(self.rfile.read(int(self.headers["Content-Length"])).decode())
            assert fields.pop("RoleSessionName")[0].startswith(("case-session", "pangu-session-"))
            assert fields == dict(Action=["AssumeRoleWithWebIdentity"], Version=["2011-06-15"],
                                  RoleArn=[arn], WebIdentityToken=["sensitive-assertion+&/%="])
        else:
            assert self.path == "/container?path=1"
            assert self.headers.get("Authorization") == ("sensitive-file" if case == "file" else "sensitive-inline")
        if case in ("cancel", "timeout"):
            time.sleep(1.2)
            return
        if case == "redirect":
            return self.reply(b"", 307, {"Location": base + "/denied"})
        if case == "denied":
            return self.reply(b"sensitive-exchange-error", 403)
        if case == "large":
            return self.reply(b"x" * 65537)
        seconds = -5 if case == "expired" else 2 if case == "refresh" and index == 1 else 1200
        expires = datetime.now(timezone.utc) + timedelta(seconds=seconds)
        exp = expires.isoformat().replace("+00:00", "Z") if web else expires.isoformat()
        if case == "invalid-date":
            exp = "2099-02-30T00:00:00Z"
        values = dict(AccessKeyId=f"sensitive-id-{index}", SecretAccessKey=f"sensitive-secret-{index}",
                      Expiration=exp)
        if case != "missing-token":
            values["SessionToken" if web else "Token"] = f"sensitive-session-{index}"
        if case == "inject":
            values["Token"] += "\r\nX-Unwanted: yes"
        if not web:
            return self.reply(json.dumps(values).encode())
        content = "".join(f"<{key}>{value}</{key}>" for key, value in values.items())
        data = ('<AssumeRoleWithWebIdentityResponse xmlns="https://sts.amazonaws.com/doc/2011-06-15/">'
                '<AssumeRoleWithWebIdentityResult><Credentials>' + content +
                '</Credentials></AssumeRoleWithWebIdentityResult></AssumeRoleWithWebIdentityResponse>')
        if case == "duplicate":
            data = data.replace("</Credentials>", "<SessionToken>extra</SessionToken></Credentials>")
        if case == "nested":
            data = data.replace("<AccessKeyId>", "<AccessKeyId><bad/>")
        if case == "entity":
            data = data.replace("sensitive-id-", "sensitive-&#105;d-")
        if case == "dtd":
            data = '<!DOCTYPE root [<!ENTITY demo "sensitive-value">]>' + data
        if case == "malformed":
            data = data[:-15]
        self.reply(data.encode())

    def do_GET(self):
        self.exchange(False)

    def do_POST(self):
        if self.path == "/sts":
            return self.exchange(True)
        self.server.model_count += 1
        assert self.path == "/model/anthropic.claude-sonnet-4-6/converse-stream"
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        assert b"sensitive" not in raw
        assert self.headers["X-Model"] == "yes" and len(self.headers.get_all("Authorization")) == 1
        if self.server.case == "bearer":
            assert self.headers.get("Authorization") == "Bearer sensitive-bearer"
        else:
            signed(self.headers, self.path, raw, self.server.exchange_count)
        if self.server.case == "redact":
            return self.reply(b'{"message":"sensitive-secret-1 and sensitive-assertion+&/%="}', 400,
                              {"x-amzn-requestid": "sensitive-session-1", "x-amzn-errortype": "sensitive-id-1"})
        self.reply(frame("messageStart", dict(role="assistant")) +
                   frame("contentBlockDelta", dict(contentBlockIndex=0, delta=dict(text="hello"))) +
                   frame("contentBlockStop", dict(contentBlockIndex=0)) +
                   frame("messageStop", dict(stopReason="end_turn")))


with tempfile.TemporaryDirectory() as tmp, Server(("127.0.0.1", 0), Handler) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}"
    env = {k: v for k, v in os.environ.items() if k.upper() in ("PATH", "SYSTEMROOT", "TEMP", "TMP")}
    env.update(HOME=tmp, USERPROFILE=tmp, APPDATA=tmp, NO_PROXY="*")
    web_file, token_file = Path(tmp, "web"), Path(tmp, "token")
    web_file.write_bytes(b"sensitive-assertion+&/%=")
    token_file.write_bytes(b"sensitive-file\n")
    arn = "arn:aws:iam::123456789012:role/testing"
    container = dict(AWS_CONTAINER_CREDENTIALS_FULL_URI=base + "/container?path=1",
                     AWS_CONTAINER_AUTHORIZATION_TOKEN="sensitive-inline")
    web = dict(AWS_ENDPOINT_URL_STS=base + "/sts", AWS_WEB_IDENTITY_TOKEN_FILE=str(web_file),
               AWS_ROLE_ARN=arn, AWS_ROLE_SESSION_NAME="case-session")
    checks = 0

    def check(case, config, mode="fail", calls=(1, 0), process=None):
        global checks
        server.case = case
        server.exchange_count = server.model_count = 0
        server.failed = False
        settings = dict(providers={"amazon-bedrock": dict(baseUrl=base, env=config)})
        proc = subprocess.run([sys.argv[1], mode], input=json.dumps(settings).encode(),
                              env=dict(env, **(process or {})), capture_output=True, timeout=7)
        assert b"sensitive" not in proc.stdout + proc.stderr
        assert not server.failed, (case, "invalid request")
        assert not proc.returncode, (case, proc.returncode, proc.stderr[:100])
        assert (server.exchange_count, server.model_count) == calls, (case, "wrong call count")
        checks += 1

    sts = len(sys.argv) < 3 or sys.argv[2] == "1"
    for cfg in ((container, web) if sts else (container,)):
        check("probe", cfg, "probe", (0, 0))
        check("refresh", cfg, "refresh", (2, 2))
        for name in ("expired", "invalid-date", "missing-token", "redirect", "denied"):
            check(name, cfg)
        check("cancel", cfg, "cancel")
        check("timeout", cfg, "timeout")
    check("file", dict(container, AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE=str(token_file)), "ok", (1, 1))
    if sts:
        check("web-first", dict(container, **web), "ok", (1, 1))
        check("default-session", {}, "ok", (1, 1), {k: v for k, v in web.items() if k != "AWS_ROLE_SESSION_NAME"})
        check("redact", web, "redact", (1, 1))
        check("malformed", web)
        check("dtd", web)
        check("duplicate", web)
        check("nested", web)
        check("entity", web, "ok", (1, 1))
    else:
        check("no-sts", dict(container, **web), "missing", (0, 0))
        check("no-sts", dict(container, **web), calls=(0, 0))
    check("ambient", {}, "ok", (1, 1), container)
    check("redact", container, "redact", (1, 1))
    check("static", dict(container, AWS_ACCESS_KEY_ID="sensitive-id-0", AWS_SECRET_ACCESS_KEY="sensitive-secret-0",
                         AWS_SESSION_TOKEN="sensitive-session-0"), "ok", (0, 1))
    check("bearer", dict(web, AWS_BEARER_TOKEN_BEDROCK="sensitive-bearer"), "ok", (0, 1))
    check("bad-web", dict({**container, **web}, AWS_WEB_IDENTITY_TOKEN_FILE=str(Path(tmp, "missing"))), calls=(0, 0))
    check("unsafe-sts", dict(web, AWS_ENDPOINT_URL_STS=base.replace("://", "://user@")), calls=(0, 0))
    check("unsafe-container", dict(container, AWS_CONTAINER_CREDENTIALS_FULL_URI=base.replace("://", "://user@")),
          calls=(0, 0))
    check("remote-http", dict(container, AWS_CONTAINER_CREDENTIALS_FULL_URI="http://example.invalid/"), "missing", (0, 0))
    check("invalid-relative", dict(container, AWS_CONTAINER_CREDENTIALS_RELATIVE_URI="//wrong"), calls=(0, 0))
    check("invalid-token", dict(container, AWS_CONTAINER_AUTHORIZATION_TOKEN="sensitive\r\nbad"), calls=(0, 0))
    check("partial-key", dict(container, AWS_ACCESS_KEY_ID="sensitive-bad"), "missing", (0, 0))
    check("partial-key", dict(container, AWS_ACCESS_KEY_ID="sensitive-bad"), calls=(0, 0))
    check("nul-field", dict(container, AWS_CONTAINER_AUTHORIZATION_TOKEN="sensitive\x00tail"), calls=(0, 0))
    check("nul-override", dict(web, AWS_ENDPOINT_URL_STS=base + "\x00bad"), "missing", (0, 0))
    check("inject", container)
    check("large", container)
    check("proxied-http", dict(container, HTTP_PROXY=base, NO_PROXY="example.invalid"), calls=(0, 0))

    config_file = Path(tmp, "aws-config")
    config_file.write_text(
        "[profile sandbox]\nregion = eu-west-1\nrole_arn = "+arn+
        "\nweb_identity_token_file = "+str(web_file)+"\nrole_session_name = case-session\n")
    profile = dict(AWS_PROFILE="sandbox", AWS_CONFIG_FILE=str(config_file),
                   AWS_ENDPOINT_URL_STS=base + "/sts")
    static_env = dict(AWS_ACCESS_KEY_ID="sensitive-id-0",
                      AWS_SECRET_ACCESS_KEY="sensitive-secret-0",
                      AWS_SESSION_TOKEN="sensitive-session-0")
    if sts:
        check("named-profile-probe", profile, "probe", (0, 0))
        check("named-profile-exchange", profile, "ok", (1, 1), static_env)
    else:
        check("named-profile-no-sts", profile, "missing", (0, 0))
        check("named-profile-no-sts", profile, calls=(0, 0), process=container)
    check("missing-profile-no-ambient-fallback", dict(profile, AWS_PROFILE="missing"),
          calls=(0, 0), process=dict(static_env, **container))
    server.shutdown()
    print(f"{checks} offline Bedrock role cases passed")
