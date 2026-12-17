"""Radius gateway snapshots including disabled accounts and offline restart."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time


class Gateway(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        assert self.path == "/v1/config"
        assert self.headers["Authorization"] == "Bearer fixture"
        response = config
        if self.server.slow:
            self.server.slow = False
            pending.set()
            assert resume.wait(5)
        calls.append("config")
        self.send_response(200)
        self.end_headers()
        self.wfile.write(json.dumps(response).encode())

    def do_POST(self):
        assert self.path == "/account/messages"
        assert self.headers["Authorization"] == "Bearer fixture"
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert body["model"] == "organization-only"
        calls.append("messages")
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(b'data: {"type":"start"}\n\ndata: {"type":"text_start","contentIndex":0}\n\n'
                         b'data: {"type":"text_end","contentIndex":0,"content":"ok"}\n\n'
                         b'data: {"type":"done","reason":"stop","usage":{}}\n\n')


with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Gateway) as server:
    root = Path(tmp)
    cache = root / "models-radius.json"
    origin = "http://127.0.0.1:" + str(server.server_port)
    env = dict(os.environ, HOME=tmp, RADIUS_API_KEY="fixture", NO_PROXY="*", no_proxy="*")
    calls = []
    server.slow = False
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def run(mode):
        subprocess.run([sys.argv[1], tmp, origin + "///", mode], env=env, check=True, timeout=6)

    run("initial")
    model = dict(id="organization-only", name="Account", input=["text","image"], reasoning=True,
                 cost={"input": 1}, contextWindow=424242, maxTokens=4096, apiKey="never-store")
    config = dict(baseUrl=origin + "/account", models=[model, dict(id="invalid")])
    result = subprocess.run([sys.argv[2], tmp, origin], env=env, capture_output=True, check=True, timeout=6)
    assert result.stdout.strip() == b"Radius models: 1"
    run("refresh")
    saved = cache.read_bytes()
    assert b"never-store" not in saved and b"fixture" not in saved
    assert len(json.loads(saved)["models"]) == 1 and json.loads(saved)["checkedAt"] > 0
    run("cancel")
    config = {"bad": True}
    run("error")
    assert cache.read_bytes() == saved
    run("offline")
    config = dict(baseUrl=origin + "/account", models=[])
    run("empty")
    run("initial")
    assert json.loads(cache.read_bytes())["models"] == []
    assert calls == ["config", "config", "messages", "config", "messages", "config"]
    pending, resume = threading.Event(), threading.Event()
    server.slow = True
    config = dict(baseUrl=origin + "/account", models=[model])
    with subprocess.Popen([sys.argv[2], tmp, origin], env=env, stderr=subprocess.PIPE) as older:
        try:
            assert pending.wait(4)
            config = dict(baseUrl=origin + "/account", models=[])
            run("empty")
        finally:
            resume.set()
        assert older.wait(timeout=5) == 1
    assert json.loads(cache.read_bytes())["models"] == []
    no_key = dict(env)
    del no_key["RADIUS_API_KEY"]
    count = len(calls)
    subprocess.run([sys.argv[2], tmp, origin], env=no_key, check=True, timeout=5)
    assert len(calls) == count
    cache.unlink()
    config["models"] = [model]
    (root / "auth.json").write_text(json.dumps(dict(radius=dict(type="oauth", gatewayConfig=config,
        access="fixture", refresh="rotate", expires=int(time.time()*1000)+3600000))))
    run("legacy")
    (root / "auth.json").unlink()
    run("legacy")
    server.shutdown()
