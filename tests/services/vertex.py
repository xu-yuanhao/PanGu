"""Exercise Vertex through Core, the resource store and the OAuth plugin."""
import base64
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.parse import parse_qs

calls = []


class Peer(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        calls.append((self.path, self.headers, b""))
        self.send_response(200)
        self.send_header("Metadata-Flavor", "Google")
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(b'{"access_token":"cli-local-token","expires_in":3600}')

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        calls.append((self.path, self.headers, body))
        token = self.path == "/token"
        self.send_response(400 if token and reject else 200)
        self.send_header("Content-Type", "application/json" if token else "text/event-stream")
        self.end_headers()
        self.wfile.write(b'{"access_token":"local-token"}' if token else
                         b'data: {"candidates":[{"content":{"parts":[{"text":"ok"}]},"finishReason":"STOP"}]}\n\n')


def run(key="", success=True, path="/proxy/v1beta1", headers=False):
    calls.clear()
    env["GOOGLE_CLOUD_API_KEY"] = key
    cfg = {"providers": {"google-vertex": {"baseUrl": base + path}}}
    env.pop("PANGU_TEST_VERTEX_OPTIONS",None)
    if headers:
        cfg["providers"]["google-vertex"].update(headers={"X-Layer":"provider","x-omit":"skip"},
            modelOverrides={"gemini-2.5-flash":{"headers":{"X-Layer":"override"}}})
        env["PANGU_TEST_VERTEX_OPTIONS"]=json.dumps(dict(headers={
            "User-Agent":"custom-agent","X-Omit":None,"x-test":"test-value"}))
    subprocess.run([sys.argv[1], root, "google-vertex", base + "/token",
                    "ok" if success else "error", json.dumps(cfg)], check=True, env=env, timeout=8)
    if success:
        if headers:
            h=calls[-1][1]
            assert h.get_all("User-Agent")==["custom-agent"] and h.get_all("X-Layer")==["override"]
            assert h["X-Test"]=="test-value" and not h.get("x-omit")
            if len(calls)>1:
                assert not calls[0][1].get("X-Test")
        url, headers, body = calls[-1]
        assert url == ("/proxy/v1" if path == "/proxy" else path) + \
            "/publishers/google/models/gemini-2.5-flash:streamGenerateContent?alt=sse", url
        assert json.loads(body)["contents"][0]["parts"][0]["text"] == "test"
        if key in ("fixture","<a>b>"):
            assert len(calls) == 1 and headers["x-goog-api-key"] == key and "Authorization" not in headers
        else:
            assert len(calls) == 2 and calls[0][0] == "/token"
            assert headers["Authorization"] == "Bearer local-token" and "x-goog-api-key" not in headers
            return parse_qs(calls[0][2].decode())


reject = False
with tempfile.TemporaryDirectory() as tmp, HTTPServer(("127.0.0.1", 0), Peer) as server:
    root = Path(tmp)
    base = "http://127.0.0.1:" + str(server.server_port)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {k: v for k, v in os.environ.items() if k.upper() in
           ("PATH", "SYSTEMROOT", "TEMP", "TMP", "LD_LIBRARY_PATH")}
    env.update(USERPROFILE=tmp, METADATA_SERVER_DETECTION="none")
    adc = root / "adc.json"
    env.update(HOME=tmp, APPDATA=tmp, NO_PROXY="*", no_proxy="*", GOOGLE_APPLICATION_CREDENTIALS=str(adc))
    run("<a>b>", headers=True)
    run("fixture", path="/proxy")
    if len(sys.argv) == 4:
        calls.clear()
        (root / "models.json").write_text(json.dumps({"providers": {"google-vertex": {"baseUrl": base + "/proxy"}}}))
        subprocess.run([sys.argv[3], "create", root / "session", "--cwd", tmp, "--agent-dir", tmp,
                        "--no-tools", "--model", "google-vertex", "gemini-2.5-flash", "--prompt", "test"],
                       check=True, env=env, timeout=10)
        assert len(calls) == 1 and calls[0][1]["x-goog-api-key"] == "fixture"
        calls.clear()
        compute = dict(env, GOOGLE_CLOUD_PROJECT="demo", GOOGLE_CLOUD_LOCATION="us-central1",
                       GCE_METADATA_HOST=base, METADATA_SERVER_DETECTION="ping-only")
        del compute["GOOGLE_APPLICATION_CREDENTIALS"], compute["GOOGLE_CLOUD_API_KEY"]
        result = subprocess.run([sys.argv[3], "create", root / "ambient", "--cwd", tmp, "--agent-dir", tmp,
                                 "--no-tools", "--model", "google-vertex", "gemini-2.5-flash", "--prompt", "test"],
                                env=compute, timeout=10, capture_output=True)
        assert result.returncode == 0 and b"cli-local-token" not in result.stdout + result.stderr
        assert len(calls) == 2 and calls[0][0].startswith("/computeMetadata/v1/instance/service-accounts/default/token?")
        assert calls[0][1]["Metadata-Flavor"] == "Google" and "Authorization" not in calls[0][1]
        assert calls[-1][1]["Authorization"] == "Bearer cli-local-token" and "Metadata-Flavor" not in calls[-1][1]
    adc.write_text(json.dumps(dict(type="authorized_user", client_id="test", client_secret="a+b", refresh_token="r&v")))
    run(success=False)
    assert not calls
    env.update(GCLOUD_PROJECT="demo", GOOGLE_CLOUD_LOCATION="global")
    assert run("gcp-vertex-credentials", headers=True) == dict(grant_type=["refresh_token"], client_id=["test"],
                                                client_secret=["a+b"], refresh_token=["r&v"])
    reject = True
    run("<placeholder>", False)
    assert len(calls) == 1 and calls[0][0] == "/token"
    reject = False
    del env["GCLOUD_PROJECT"], env["GOOGLE_CLOUD_LOCATION"], env["GOOGLE_APPLICATION_CREDENTIALS"]
    (root / "auth.json").write_text(json.dumps({"google-vertex": {"type": "api_key", "env": dict(
        GOOGLE_CLOUD_PROJECT="demo", GOOGLE_CLOUD_LOCATION="eu", GOOGLE_APPLICATION_CREDENTIALS=str(adc))}}))
    run()
    if len(sys.argv) > 2 and sys.argv[2]:
        def openssl(*args, data=None):
            subprocess.run([sys.argv[2], *args], input=data, check=True, cwd=root, stderr=subprocess.DEVNULL)

        openssl("genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", "key.pem")
        openssl("pkey", "-in", "key.pem", "-pubout", "-out", "pub.pem")
        adc.write_text(json.dumps(dict(type="service_account", client_email="test@example.invalid",
                                       private_key=(root / "key.pem").read_text())))
        form = run()
        assert form["grant_type"] == ["urn:ietf:params:oauth:grant-type:jwt-bearer"]
        header, payload, signature = form["assertion"][0].split(".")
        claims = json.loads(base64.urlsafe_b64decode(payload + "==="))
        assert claims["iss"] == "test@example.invalid" and claims["exp"] - claims["iat"] == 3600
        assert claims["scope"] == "https://www.googleapis.com/auth/cloud-platform"
        assert claims["aud"] == "https://oauth2.googleapis.com/token"
        (root / "sig").write_bytes(base64.urlsafe_b64decode(signature + "==="))
        openssl("dgst", "-sha256", "-verify", "pub.pem", "-signature", "sig", data=(header+"."+payload).encode())
    server.shutdown()
