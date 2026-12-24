"""Default product, isolated settings and a loopback provider. No live credentials."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import sys
import tempfile
import threading
import time
from session_pty import Terminal, backends

cli = str(Path(sys.argv[1]).resolve())
requests = []


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        requests.append(request)
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        for text in ('fixture ', '中文 ok', ''):
            chunk = dict(id='local', model=request['model'], choices=[
                dict(index=0, delta={'content': text}, finish_reason=None if text else 'stop')])
            self.wfile.write(('data: ' + json.dumps(chunk) + '\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')


def exercise(root, url, storage):
    agent = root / '用户 配置'
    agent.mkdir()
    path = root / '会话 一.db'
    settings = agent / 'settings.json'
    settings.write_text(json.dumps({'defaultProvider': 'deepseek', 'defaultModel': 'model-a',
                                    'defaultThinkingLevel': 'high', 'other': {'retain': True}}))
    env = dict(DEEPSEEK_API_KEY='fixture-only', PANGU_MODEL='',
               PANGU_DEEPSEEK_ENDPOINT=url + '/v1/chat/completions')
    for mode in ('create', 'open'):
        env.update(TERM_PROGRAM='iTerm.app', PANGU_TUI_ALT_SCREEN='1')
        t = Terminal(mode, str(path), (*storage, '--agent-dir', str(agent), '--cwd', str(root),
                                     '--tui'), executable=cli, environment=env)
        try:
            t.until(b'/reload refreshes')
            if mode == 'create':
                t.send(b'/tools read,write\r')
                t.until(b'Selected tools:')
                t.send(b'/tools read,read\r')
                t.until(b'selection unchanged')
                t.send(b'/keys ctrl\r')
                t.until(b'Follow-up: Ctrl+Enter')
                t.send(b'/theme dark\r')
                t.until(b'Terminal theme: dark')
                t.send(b'/model deepseek model-b\r')
                t.until(b'Session model:')
                t.send(b'/thinking off\r')
                t.until(b'Thinking: off')
            else:
                t.send(b'/theme\r')
                t.until(b'Terminal theme: dark')
                t.send(b'/keys\r')
                t.until(b'Follow-up: Ctrl+Enter')
                t.send(b'/tools\r')
                t.until(b'Selected tools:')
                t.send(b'/thinking\r')
                t.until(b'Thinking: off')
            saved = json.loads(settings.read_text())
            assert saved['other']['retain']
            assert saved['tui'] == dict(tools=['read', 'write'], followUpKey='ctrl', theme='dark')
            before = len(requests)
            t.send(b'\x1b')
            time.sleep(.045)
            t.send(b'[200~' + '检查中文 é'.encode() + b'\r')
            time.sleep(.1)
            t.send(b'\nsecond\x1b[20')
            t.send(b'1~')
            t.until(b'second')
            time.sleep(.15)
            assert len(requests) == before, 'paste submitted before Enter'
            t.send(b'\r')
            t.until('fixture 中文 ok'.encode())
            t.until(b'Tokens:')
            assert len(requests) == before + 1
            request = requests[-1]
            assert '检查中文 é\\nsecond' in json.dumps(request['messages'], ensure_ascii=False)
            assert request['model'] == 'model-b'
            assert request['thinking']['type'] == 'disabled'
            assert [tool['function']['name'] for tool in request['tools']] == ['read','write']
            if mode == 'open':
                t.send(b'/commands\r')
                t.until(b'/commands')
                t.until(b'/retry')
                t.send(b'/tasks\r')
                t.until(b'no tasks')
                t.send(b'/open missing-directory/missing.db\r')
                t.until(b'Session switch failed')
                other = root / '另一个 会话.db'
                t.send(f'/new {other}\r'.encode())
                t.until(b'Current leaf: 0')
                t.send(b'second file\r')
                t.until(b'Tokens:')
                assert requests[-1]['model'] == 'model-a'
                assert requests[-1]['thinking']['type'] == 'enabled'
                t.send(b'/reopen\r')
                t.until(b'Current leaf:')
                t.until(b'You: second file')
                t.send(f'/open {path}\r'.encode())
                t.until(b'Current leaf:')
                t.until('检查中文'.encode())
                t.send(b'/thinking\r')
                t.until(b'Thinking: off')
                t.send(b'/switch 0\r')
                t.until(b'Current leaf: 0')
                t.send(b'/tools off\r')
                t.until(b'Tools disabled')
                t.send(b'root branch\r')
                t.until(b'Tokens:')
                assert requests[-1]['model'] == 'model-a' and not requests[-1].get('tools')
            t.close()
        finally:
            t.dispose()


if __name__ == '__main__':
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            for storage in [() if b == 'jsonl' else ('--sqlite',) for b in backends]:
                with tempfile.TemporaryDirectory(prefix='pangu-tui-product ') as directory:
                    exercise(Path(directory), f'http://127.0.0.1:{server.server_port}', storage)
        finally:
            server.shutdown()
    print('Default CLI settings, tool filtering, model/branch restore, JSONL and SQLite passed')
