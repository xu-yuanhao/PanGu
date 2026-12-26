"""Sample fixed service lifetimes. RSS is observational, not a leak oracle."""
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
from codex_ws import Peer

linux = sys.platform.startswith("linux")
if linux:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "integration"))
    from resource_sampling import line, proc


class TrackingPeer(Peer):
    def do_GET(self):
        with self.server.lock:
            self.server.live += 1
        try:
            super().do_GET()
        finally:
            with self.server.lock:
                self.server.live -= 1


def stable_thread_count(root):
    """Wait out short-lived dependency teardown without accepting persistent leaks."""
    deadline = time.monotonic() + 2
    last = None
    stable = 0
    while time.monotonic() < deadline:
        count = len(list((root / "task").iterdir()))
        stable = stable + 1 if count == last else 0
        if stable >= 5:
            return count
        last = count
        time.sleep(0.02)
    raise AssertionError("thread count did not stabilize")


def sample(process, server, expected):
    point = line(process, 12) if linux else json.loads(process.stdout.readline())
    assert point["phase"] in expected, point
    if linux:
        root = Path("/proc") / str(process.pid)
        assert point["handles"] == len(list((root / "fd").iterdir())), point
        if point["phase"] == "workers":
            point["threads"] = len(list((root / "task").iterdir()))
        else:
            point["threads"] = stable_thread_count(root)
        _, point["rss_kib"], point["peak_kib"] = proc(process.pid)
    if point["phase"] == "idle":
        if linux:
            before = proc(process.pid)[0]
        time.sleep(0.25)
        if linux:
            point["idle_cpu_ticks"] = proc(process.pid)[0] - before
    # The peer observes FIN asynchronously after client-side close.
    if point["phase"] in ("warm_ws", "warm_sse", "unloaded", "destroyed"):
        deadline = time.monotonic() + 2
        while server.live and time.monotonic() < deadline:
            time.sleep(0.01)
        assert server.live == 0, point
    point["connections"] = server.live
    print(json.dumps(point), flush=True)
    process.stdin.write(b"\n")
    process.stdin.flush()
    return point


with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), TrackingPeer) as server:
    Path(tmp, "sample.txt").write_bytes(b"z" * 4096)
    server.records = {"profile": dict(connections=0, ws=[], sse=[])}
    server.live = 0
    server.lock = threading.Lock()
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    claim = {"https://api.openai.com/auth": dict(chatgpt_account_id="fixture")}
    token = "header." + base64.urlsafe_b64encode(json.dumps(claim).encode()).decode() + ".signature"
    provider = dict(api="openai-codex-responses", apiKey=token,
                    baseUrl=f"http://127.0.0.1:{server.server_port}/profile/codex",
                    models=[dict(id="test", input=["text"])])
    cfg = json.dumps(dict(providers={"openai-codex": provider}))
    child = subprocess.Popen([sys.argv[1], tmp, cfg], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             env=dict(os.environ, NO_PROXY="*", no_proxy="*"), bufsize=0)
    try:
        warm = sample(child, server, ("warm_ws", "warm_sse"))
        ws = warm["phase"] == "warm_ws"
        for cycle in range(2):
            phases = ("idle", "idle_end", "workers", "joined", "reloaded", "unloaded", "destroyed")
            samples = [sample(child, server, (phase,)) for phase in phases]
            for point in samples[:5]:
                assert point["connections"] == (4 if ws else 0), point
            if linux:
                assert samples[2]["threads"] == samples[0]["threads"] + 8
                assert samples[3]["threads"] == samples[0]["threads"]
                assert samples[-1]["threads"] == warm["threads"]
            assert samples[-1]["handles"] == warm["handles"]
            assert samples[4]["handles"] == samples[3]["handles"]
            print(json.dumps(dict(round=cycle + 1, reads=1024, reloads=128,
                                  idle_cpu_us=samples[1]["cpu_us"]-samples[0]["cpu_us"],
                                  read_cpu_us=samples[3]["cpu_us"]-samples[1]["cpu_us"],
                                  reload_cpu_us=samples[4]["cpu_us"]-samples[3]["cpu_us"])))
        assert child.wait(timeout=5) == 0
        records = server.records["profile"]
        assert len(records["ws"]) == (12 if ws else 0)
        assert len(records["sse"]) == (0 if ws else 12)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()
        server.shutdown()
        thread.join()
