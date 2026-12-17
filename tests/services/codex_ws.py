"""Wire peer for Codex WebSocket continuation and safe SSE fallback."""
import base64
import hashlib
import http.server
import json
import os
import struct
import subprocess
import sys
import threading
from codex_fixture import decode_request


def events(index):
    return [dict(type="response.output_item.done", output_index=0,
                 item=dict(type="message", id=f"msg_{index}",
                           content=[dict(type="output_text", text="ok")])),
            dict(type="response.done", response=dict(id=f"resp_{index}", status="completed"))]


class Peer(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def send_frame(self, opcode, data):
        length = bytes([len(data)]) if len(data) < 126 else struct.pack("!BH", 126, len(data))
        self.wfile.write(bytes([opcode]) + length + data)

    def read_frame(self):
        head = self.rfile.read(2)
        if not head or head[0] == 136:
            return None
        assert head[0] == 129 and head[1] & 128
        size = head[1] & 127
        if size == 126:
            size = int.from_bytes(self.rfile.read(2), "big")
        elif size == 127:
            size = int.from_bytes(self.rfile.read(8), "big")
        mask = self.rfile.read(4)
        return json.loads(bytes(b ^ mask[i % 4] for i, b in enumerate(self.rfile.read(size))))

    def do_GET(self):
        self.close_connection = True
        case = self.path.split("/")[1]
        records = self.server.records[case]
        records["connections"] += 1
        assert self.headers["Upgrade"].lower() == "websocket"
        assert self.headers["chatgpt-account-id"] == "fixture"
        assert self.headers["OpenAI-Beta"] == "responses_websockets=2026-02-06"
        assert self.headers["session-id"] == self.headers["x-client-request-id"]
        assert not self.headers.get("Content-Encoding") and not self.headers.get("Content-Type")
        if case == "fallback":
            self.send_error(503)
            return
        key = self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        self.send_response(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(hashlib.sha1(key.encode()).digest()).decode())
        self.end_headers()
        while True:
            body = self.read_frame()
            if body is None:
                return
            assert body["type"] == "response.create" and body["store"] is False
            records["ws"].append(body)
            index = len(records["ws"])
            code = None
            if case == "missing" and index == 2:
                code = "previous_response_not_found"
            if case == "limit" and index == 1:
                code = "websocket_connection_limit_reached"
            if case == "denied":
                code = "invalid_request_error"
            if code:
                self.send_frame(129, json.dumps(dict(type="error", error=dict(code=code))).encode())
                return
            for item in events(index):
                data = json.dumps(item).encode()
                self.send_frame(1, data[:13])
                self.send_frame(128, data[13:])
                if case in ("broken", "cancel"):
                    return

    def do_POST(self):
        case = self.path.split("/")[1]
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        body = json.loads(decode_request(self.headers, raw, sys.argv[2:]))
        assert "previous_response_id" not in body and "type" not in body
        records = self.server.records[case]
        records["sse"].append(body)
        data = "".join("data: " + json.dumps(e) + "\n\n" for e in events(len(records["sse"]))).encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


if __name__ == "__main__":
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Peer) as server:
        server.records = {}
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        claim = {"https://api.openai.com/auth": dict(chatgpt_account_id="fixture")}
        token = "header." + base64.urlsafe_b64encode(json.dumps(claim).encode()).decode() + ".signature"
        for case in ("cached", "missing", "limit", "plain", "changed", "session", "close", "private", "broken", "denied", "cancel", "fallback"):
            records = server.records[case] = dict(connections=0, ws=[], sse=[])
            provider = dict(api="openai-codex-responses", apiKey=token,
                            baseUrl=f"http://127.0.0.1:{server.server_port}/{case}/codex",
                            models=[dict(id="test", reasoning=True, input=["text"])])
            cfg = json.dumps(dict(providers={"openai-codex": provider}))
            proc = subprocess.run([sys.argv[1], cfg, "codex-ws-" + case], stdout=subprocess.PIPE,
                                  env=dict(os.environ, NO_PROXY="*", no_proxy="*"), timeout=7)
            ws = records["ws"]
            summary = (case, records["connections"], len(ws), len(records["sse"]))
            assert not proc.returncode, summary
            enabled = b"ws" in proc.stdout.splitlines()
            if not enabled or case == "fallback":
                assert records["connections"] == int(enabled) and not ws and len(records["sse"]) == 2, summary
                continue
            assert not records["sse"], summary
            assert records["connections"] == (2 if case in ("missing", "limit", "private", "close", "session") else 1), summary
            if case in ("broken", "denied", "cancel"):
                assert len(ws) == 1
                continue
            assert len(ws) == (3 if case in ("missing", "limit") else 2), summary
            if case in ("cached", "missing", "limit"):
                i = 2 if case == "limit" else 1
                assert ws[i].get("previous_response_id") == f"resp_{i}" and len(ws[i]["input"]) == 1, summary
            if case in ("missing", "plain", "changed", "session", "close", "private"):
                assert "previous_response_id" not in ws[-1] and len(ws[-1]["input"]) == 3, summary
        server.shutdown()
        thread.join()
        print("Codex WebSocket scenarios passed" if enabled else "Codex SSE fallback passed (libcurl without ws)")
