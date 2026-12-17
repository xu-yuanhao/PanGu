"""Real CLI, local streaming model and a real stdio MCP process."""
import http.server
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time

cli, peer = [str(Path(p).resolve()) for p in sys.argv[1:3]]
echo = "mcp__alpha__echo"
search = ("tool_search", {"query": "echo", "limit": 1})
script = ("codemode", {"code": "text((await tools.mcp__alpha__echo({text:'nested'})).ok)"})

class Model(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        i = len(self.server.requests)
        self.server.requests.append(request)
        if i < len(self.server.calls):
            name, args = self.server.calls[i]
            delta = {"role": "assistant", "tool_calls": [
                {"index": 0, "id": f"t{i}", "type": "function",
                 "function": {"name": name, "arguments": json.dumps(args)}}]}
            reason = "tool_calls"
        else:
            delta, reason = {"role": "assistant", "content": "finished"}, "stop"
        frames = [{"choices": [{"index": 0, "delta": d, "finish_reason": r}]}
                  for d, r in [(delta, None), ({}, reason)]]
        data = ("".join("data: " + json.dumps(f) + "\n\n" for f in frames)
                + "data: [DONE]\n\n").encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

def names(request):
    return {t["function"]["name"] for t in request.get("tools", [])}

def result(request):
    return [m["content"] for m in request["messages"] if m["role"] == "tool"][-1]

with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    agent = root / "agent"
    agent.mkdir()
    (agent / "settings.json").write_text(json.dumps({"defaultTools": ["codemode", "read"]}))
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
    worker = threading.Thread(target=server.serve_forever, daemon=True)
    worker.start()
    env = dict(os.environ, PANGU_AGENT_DIR=str(agent), PANGU_MCP_FIXTURE="controlled",
               DEEPSEEK_API_KEY="synthetic", PANGU_DEEPSEEK_ENDPOINT=
               f"http://127.0.0.1:{server.server_port}/chat/completions")
    env.pop("PANGU_MCP_INHERITED", None)
    env.pop("PANGU_CONTEXT_TOKENS", None)
    config = {"command": sys.executable, "args": [peer, "normal", temp],
              "timeout": 5, "cwd": temp, "exposure": "deferred"}
    (root / "mcp.json").write_text(json.dumps({"mcpServers": {"alpha": config}}))
    log = root / "normal.jsonl"

    def invoke(path, calls, *flags, cancel=False):
        server.calls, server.requests = calls, []
        args = [cli, "open" if path.exists() else "create", str(path),
                "--cwd", temp, "--mcp-config", "mcp.json", *flags, "--prompt", "test"]
        if path.suffix == ".db":
            args.append("--sqlite")
        log.unlink(missing_ok=True)
        process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   env=env, text=True)
        try:
            if cancel:
                end = time.monotonic() + 5
                while not (log.exists() and '"tools/call"' in log.read_text()):
                    assert time.monotonic() < end and process.poll() is None
                    time.sleep(.02)
                process.send_signal(signal.SIGINT)
            out, err = process.communicate(timeout=8)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
        assert (process.returncode != 0) == cancel, (process.returncode, out, err)
        assert process.returncode != -signal.SIGINT
        if not cancel:
            assert len(server.requests) == len(calls) + 1, (out, err)
        return server.requests

    try:
        for suffix in (".jsonl", ".db"):
            path = root / ("session" + suffix)
            first, second, third, last = invoke(path, [search, (echo, {"text": "direct"}), script])
            assert names(first) == {"read", "codemode", "tool_search"}, names(first)
            assert names(second) == names(first) | {echo}, (names(second), result(second))
            assert "direct" in result(third), result(third)
            assert "true" in result(last), result(last)
            assert echo in names(invoke(path, [])[0])
            assert echo not in names(invoke(path, [], "--switch", "1")[0])
            assert echo not in names(invoke(path, [])[0])
            blocked = invoke(path, [search, script], "--approval", "never")
            assert echo not in names(blocked[-1])
            assert "approval rejected" in result(blocked[-1]).lower()
            assert '"tools/call"' not in log.read_text()
        config["toolExposure"] = {"echo": "hidden", "structured": "direct"}
        (root / "mcp.json").write_text(json.dumps({"mcpServers": {"alpha": config}}))
        hidden = ("codemode", {"code": "text('mcp__alpha__echo' in tools)"})
        first, second, last = invoke(root / "mixed.jsonl", [search, hidden])
        assert "mcp__alpha__structured" in names(first), names(first)
        assert echo not in names(second) and "false" in result(last), result(last)
        assert '"tools/call"' not in log.read_text()
        assert not names(invoke(root / "disabled.jsonl", [], "--no-tools")[0])
        assert not log.exists()
        path = root / "cancel.jsonl"
        invoke(path, [("codemode", {"code": "await tools.mcp__alpha__wait({})"})], cancel=True)
        assert "notifications/cancelled" in log.read_text()
    finally:
        server.shutdown()
        server.server_close()
        worker.join()
