"""Exercise real CLI rediscovery on a single stdio or HTTP connection."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

class Peer:
    def __init__(self, log):
        self.log = log
        self.calls = 0

    def handle(self, request):
        method = request["method"]
        params = request.get("params", {})
        with self.log.open("a") as f:
            print(method, params.get("name", ""), file=f)
        messages = []
        if method == "initialize":
            result = dict(protocolVersion="2025-11-25", capabilities={"tools": {"listChanged": True}},
                          serverInfo={"name": "live", "version": "1"})
        elif method == "tools/list":
            name = ["old", "new", "partial", "last"][self.calls]
            result = {"tools": [{"name": name, "description": "version " + name,
                                 "inputSchema": {"type": "object"}}]}
            if self.calls == 2:
                if params.get("cursor"):
                    result = {"tools": [{"name": "broken"}]}
                else:
                    result["nextCursor"] = "second"
        elif method == "tools/call":
            name = params["name"]
            assert name == ["old", "new", "new", "last", "last"][self.calls]
            self.calls += 1
            if self.calls < 4:
                messages += [dict(jsonrpc="2.0", method="notifications/tools/list_changed")] * 2
            else:
                messages.append(dict(jsonrpc="2.0", method="notifications/resources/list_changed"))
            result = {"content": [{"type": "text", "text": f"finished-{name}-{self.calls}"}]}
        else:
            return []
        return messages + [dict(jsonrpc="2.0", id=request["id"], result=result)]


if sys.argv[1] == "peer":
    peer = Peer(Path(sys.argv[2]))
    for line in sys.stdin:
        for frame in peer.handle(json.loads(line)):
            print(json.dumps(frame), flush=True)
    sys.exit(0)


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, status, data=b"", mime="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        if self.path == "/mcp":
            self.send_header("Mcp-Session-Id", "same-session")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        self.reply(405)

    def do_DELETE(self):
        self.reply(204)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/mcp":
            if body["method"] != "initialize":
                assert self.headers.get("Mcp-Session-Id") == "same-session"
            frames = self.server.peer.handle(body)
            if not frames:
                self.reply(202)
                return
            if len(frames) == 1:
                self.reply(200, json.dumps(frames[0]).encode())
                return
        else:
            i = self.server.turn
            self.server.turn += 1
            expected = ["old", "new", "new", "last", "last", "last", "last"]
            names = [t["function"]["name"] for t in body["tools"]]
            assert "read" in names
            visible = [] if self.server.script else ["mcp__live__"+expected[i]]
            assert [n for n in names if n.startswith("mcp__")] == visible, names
            if self.server.script:
                assert "codemode" in names
            if i and i != 5:
                results = [m["content"] for m in body["messages"] if m["role"] == "tool"]
                count = i if i <= 4 else i - 1
                assert f"finished-{expected[i-1]}-{count}" in results[-1], results
            if i < 4 or i == 5:
                fn = dict(name="mcp__live__"+expected[i], arguments="{}")
                if self.server.script:
                    code = "text(await tools." + fn["name"] + "({}))"
                    fn = dict(name="codemode", arguments=json.dumps({"code": code}))
                delta = dict(role="assistant", tool_calls=[dict(index=0, id=f"id{i}",
                                                                 type="function", function=fn)])
                reason = "tool_calls"
            else:
                delta, reason = dict(role="assistant", content="done"), "stop"
            frames = [{"choices": [dict(index=0, delta=delta, finish_reason=None)]},
                      {"choices": [dict(index=0, delta={}, finish_reason=reason)]}]
        data = "".join("data: "+json.dumps(frame)+"\n\n" for frame in frames)
        if self.path != "/mcp":
            data += "data: [DONE]\n\n"
        self.reply(200, data.encode(), "text/event-stream")


with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as srv:
    root = Path(tmp)
    base = f"http://127.0.0.1:{srv.server_port}"
    env = dict(os.environ, DEEPSEEK_API_KEY="synthetic", PANGU_AGENT_DIR=str(root/"agent"),
               PANGU_DEEPSEEK_ENDPOINT=base+"/chat/completions", NO_PROXY="*", no_proxy="*")
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    modes = ["stdio"]
    if sys.argv[2] == "1":
        modes.append("http")
    if sys.argv[3] == "1":
        modes.append("script")
    for transport in modes:
        srv.script = transport == "script"
        srv.turn = 0
        log = root/(transport+".log")
        srv.peer = Peer(log)
        cfg = dict(command=sys.executable, args=[str(Path(__file__).resolve()), "peer", str(log)])
        if transport == "http":
            cfg = dict(url=base+"/mcp")
        if srv.script:
            cfg["exposure"] = "codemode"
        cfg["timeout"] = 2
        (root/"mcp.json").write_text(json.dumps({"mcpServers": {"live": cfg}}))
        p = subprocess.run([sys.argv[1], "create", str(root/transport), "--cwd", tmp,
                            "--mcp-config", "mcp.json", "--deepseek", "exercise refresh",
                            "--deepseek", "use the current catalog again"],
                           capture_output=True, text=True, env=env, timeout=12)
        assert p.returncode == 0 and srv.turn == 7, (transport, p.stdout, p.stderr, log.read_text())
        assert p.stderr.count("MCP tools refresh failed") == 1, p.stderr
        assert log.read_text().splitlines() == [
            "initialize ", "notifications/initialized ", "tools/list ", "tools/call old",
            "tools/list ", "tools/call new", "tools/list ", "tools/list ", "tools/call new",
            "tools/list ", "tools/call last", "tools/call last"]
    srv.shutdown()
