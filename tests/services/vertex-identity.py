"""Isolated ADC fixtures; all network endpoints are explicit IPv4 loopback."""
import base64
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit


SCOPE = "https://www.googleapis.com/auth/cloud-platform"
META = "/computeMetadata/v1/instance/service-accounts/default/token"
IAM = "/v1/projects/-/serviceAccounts/test@fixture.invalid:generateAccessToken"
MODEL = "/proxy/v1/publishers/google/models/gemini-2.5-flash:streamGenerateContent"
SUBJECT = "fixture-subject+a&b"
SENSITIVE = (SUBJECT, "fixture-sts", "fixture-iam", "fixture-compute", "fixture-diagnostic", "fixture-header")
calls = []
mode = ""


class Peer(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def respond(self):
        path = urlsplit(self.path).path
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        calls.append((path, self.headers, body, self.path, self.command))
        status = 200
        if path == "/source":
            if mode == "cancel":
                marker.touch()
                time.sleep(3)
            obj = {"id": SUBJECT}
        elif path == "/sts":
            obj = {"access_token": "fixture-sts", "expires_in": 0 if mode == "expired" else 3600}
            if mode == "fail":
                status, obj = 401, {"error": "fixture-diagnostic"}
            elif mode == "bad-token":
                obj["access_token"] = "fixture-sts\r\nX-Bad: injected"
        elif path == IAM:
            obj = {"accessToken": "fixture-iam", "expireTime":
                   "2001-01-01T00:00:00Z" if mode == "expired-iam" else "2099-01-01T00:00:00.001Z"}
        elif path == META:
            if mode == "slow":
                time.sleep(5)
            obj = {"access_token": "fixture-compute", "expires_in": 0 if mode == "expired" else 3600}
            if mode == "fail":
                status, obj = 403, {"error": "fixture-diagnostic"}
        elif path == MODEL:
            obj = {"candidates": [{"content": {"parts": [{"text": "ok"}]}, "finishReason": "STOP"}]}
        else:
            status, obj = 404, {}
        self.send_response(status)
        if path == META and mode != "no-flavor":
            self.send_header("Metadata-Flavor", "Google" if mode != "wrong-flavor" else "Other")
        self.send_header("Content-Type", "text/event-stream" if path == MODEL else "application/json")
        self.end_headers()
        payload = json.dumps(obj).encode()
        try:
            self.wfile.write(b"data: " + payload + b"\n\n" if path == MODEL else payload)
        except (ConnectionResetError, BrokenPipeError):
            pass

    do_POST = do_GET = respond


def execute(*args):
    result = subprocess.run(args, env=env, capture_output=True, timeout=8)
    assert not any(s.encode() in result.stdout + result.stderr for s in SENSITIVE)
    assert result.returncode == 0, (result.returncode, mode, [c[0] for c in calls])
    return result.stdout


def probe(expected):
    calls.clear()
    before = adc.read_bytes() if adc.exists() else None
    rows = execute(sys.argv[2], root, "google-vertex")
    assert bool(rows) == expected and not calls
    assert (adc.read_bytes() if adc.exists() else None) == before


def run(paths, token=None, scenario=""):
    global mode
    mode = scenario
    calls.clear()
    execute(sys.argv[1], root, "google-vertex", base + "/sts", "ok" if token else "error", config)
    expected = paths + ([MODEL] if token else [])
    assert [c[0] for c in calls] == expected, [c[0] for c in calls]
    for path, headers, body, url, method in calls:
        assert method == ("GET" if path in (META, "/source") else "POST")
        if path != MODEL:
            assert not headers.get("X-Model") and not headers.get("x-goog-api-key")
        if path != META:
            assert not headers.get("Metadata-Flavor")
        if path != "/source":
            assert not headers.get("X-Source")
        if path == META:
            assert headers["Metadata-Flavor"] == "Google" and "Authorization" not in headers
            assert parse_qs(urlsplit(url).query) == {"scopes": [SCOPE]}
        elif path == MODEL:
            assert headers["X-Model"] == "client" and "x-goog-api-key" not in headers
            assert headers["Authorization"] == "Bearer " + token
            assert json.loads(body)["contents"][0]["parts"][0]["text"] == "test"


with tempfile.TemporaryDirectory() as tmp, ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
    root = Path(tmp)
    base = "http://127.0.0.1:" + str(server.server_port)
    marker = root / "cancel"
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {k: v for k, v in os.environ.items() if k.upper() in ("PATH", "SYSTEMROOT", "TEMP", "TMP", "LD_LIBRARY_PATH")}
    env.update(HOME=tmp, APPDATA=tmp, USERPROFILE=tmp, NO_PROXY="*", no_proxy="*",
               GOOGLE_CLOUD_PROJECT="demo", GOOGLE_CLOUD_LOCATION="global", GCE_METADATA_HOST=base)
    config = json.dumps({"providers": {"google-vertex": {"baseUrl": base + "/proxy",
                                                        "headers": {"X-Model": "client"}}}})
    adc = root / "adc.json"
    default = root / ("" if os.name == "nt" else ".config") / "gcloud/application_default_credentials.json"
    default.parent.mkdir(parents=True)
    subject = root / "subject.txt"
    subject.write_text(SUBJECT + "\n")
    external = {"type": "external_account",
                "audience": "//iam.googleapis.com/projects/101/locations/global/workloadIdentityPools/pool/providers/p",
                "subject_token_type": "urn:ietf:params:oauth:token-type:jwt",
                "token_url": "https://sts.googleapis.com/v1/token", "credential_source": {"file": str(subject)}}

    # Pi resolve checks only a local path. A direct stream may nevertheless use Compute.
    probe(False)
    run([META], "fixture-compute")
    for err in ("no-flavor", "wrong-flavor", "expired", "fail", "slow"):
        run([META], scenario=err)
    env["METADATA_SERVER_DETECTION"] = "none"
    run([])
    del env["METADATA_SERVER_DETECTION"]
    env["GCE_METADATA_IP"] = "127.0.0.1:1@invalid"
    run([])
    del env["GCE_METADATA_IP"]
    default.write_text(json.dumps(external))
    probe(True)
    run(["/sts"], "fixture-sts")
    form = parse_qs(calls[0][2].decode())
    assert form == {"audience": [external["audience"]], "subject_token_type": [external["subject_token_type"]],
                    "subject_token": [SUBJECT], "grant_type": ["urn:ietf:params:oauth:grant-type:token-exchange"],
                    "requested_token_type": ["urn:ietf:params:oauth:token-type:access_token"], "scope": [SCOPE]}
    assert not calls[0][1].get("Authorization")
    subject.write_text(json.dumps({"id": "rotated-fixture"}))
    default.write_text(json.dumps(dict(external, credential_source={"file": str(subject), "format": {
        "type": "json", "subject_token_field_name": "id"}})))
    run(["/sts"], "fixture-sts")
    assert parse_qs(calls[0][2].decode())["subject_token"] == ["rotated-fixture"]
    subject.write_text(SUBJECT)
    default.write_text(json.dumps(external))
    env["GOOGLE_APPLICATION_CREDENTIALS"] = str(adc)
    probe(False)
    run([])  # explicit file missing, no fallback even with valid default
    adc.write_text("{")
    run([])
    default.write_text("{")
    del env["GOOGLE_APPLICATION_CREDENTIALS"]
    run([])
    env["GOOGLE_APPLICATION_CREDENTIALS"] = str(adc)
    adc.write_text(json.dumps(external))
    for err in ("expired", "fail", "bad-token"):
        run(["/sts"], scenario=err)
    env.update(GOOGLE_CLOUD_PROJECT="bad/project", GOOGLE_CLOUD_LOCATION="bad/location")
    run([])
    env["PANGU_TEST_VERTEX_OPTIONS"] = json.dumps({"project": "override", "location": "us-central1"})
    run(["/sts"], "fixture-sts")
    del env["PANGU_TEST_VERTEX_OPTIONS"]
    env.update(GOOGLE_CLOUD_PROJECT="demo", GOOGLE_CLOUD_LOCATION="global")
    auth = root / "auth.json"
    auth.write_text(json.dumps({"google-vertex": {"type": "api_key", "env": {
        "GOOGLE_APPLICATION_CREDENTIALS": str(adc), "GOOGLE_CLOUD_PROJECT": "local", "GOOGLE_CLOUD_LOCATION": "eu"}}}))
    env.update(GOOGLE_APPLICATION_CREDENTIALS=str(default), GOOGLE_CLOUD_PROJECT="bad/project")
    run(["/sts"], "fixture-sts")

    remote = dict(external, credential_source={"url": base + "/source", "headers": {"X-Source": "fixture-header"},
                                               "format": {"type": "json", "subject_token_field_name": "id"}},
                  service_account_impersonation_url="https://iamcredentials.googleapis.com" + IAM,
                  service_account_impersonation={"token_lifetime_seconds": 900})
    adc.write_text(json.dumps(remote))
    probe(True)
    run(["/source", "/sts", IAM], "fixture-iam")
    assert calls[0][1]["X-Source"] == "fixture-header" and not calls[0][1].get("Authorization")
    assert parse_qs(calls[1][2].decode())["subject_token"] == [SUBJECT]
    assert calls[2][1]["Authorization"] == "Bearer fixture-sts"
    assert json.loads(calls[2][2]) == {"scope": [SCOPE], "lifetime": "900s"}
    run(["/source", "/sts", IAM], scenario="expired-iam")
    workforce = dict(external, audience="//iam.googleapis.com/locations/global/workforcePools/pool/providers/p",
                     workforce_pool_user_project="101")
    adc.write_text(json.dumps(workforce))
    run(["/sts"], "fixture-sts")
    assert json.loads(parse_qs(calls[0][2].decode())["options"][0]) == {"userProject": "101"}
    adc.write_text(json.dumps(dict(workforce, client_id="client", client_secret="secret")))
    run(["/sts"], "fixture-sts")
    assert calls[0][1]["Authorization"] == "Basic " + base64.b64encode(b"client:secret").decode()
    assert "options" not in parse_qs(calls[0][2].decode())
    for invalid in ({"credential_source": {"file": str(subject), "url": base + "/source"}},
                    {"credential_source": {"file": str(subject), "format": {"type": "json"}}},
                    {"credential_source": {"url": "http://127.0.0.1:1@invalid/path"}},
                    {"credential_source": {"url": base + "/source", "headers": {"Bad": "a\r\nb"}}},
                    {"credential_source": {"executable": {"command": "not-run"}}},
                    {"credential_source": {"environment_id": "aws1", "url": base + "/source"}},
                    {"universe_domain": "invalid"},
                    {"token_url": base + "/other"},
                    {"service_account_impersonation_url": base + IAM},
                    {"service_account_impersonation": {"token_lifetime_seconds": 0}}):
        adc.write_text(json.dumps(dict(remote, **invalid)))
        run([])
    calls.clear()
    mode = "cancel"
    execute(sys.argv[3], base + "/sts", marker, json.dumps(remote))
    assert [c[0] for c in calls] == ["/source"]
    server.shutdown()
