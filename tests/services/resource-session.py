"""Run with the built Agent CLI. Only synthetic data reaches the local peer."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.server.requests.append(json.loads(self.rfile.read(int(self.headers['Content-Length']))))
        phase = len(self.server.requests)
        project = self.server.project
        template = project / 'prompts/today.md'
        skill = project / 'skills/temporary/SKILL.md'
        if phase == 1:
            template.parent.mkdir()
            template.write_text('expanded $1', encoding='utf-8')
            skill.parent.mkdir(parents=True)
            skill.write_text('---\nname: temporary\ndescription: visible marker\n---\nbody',
                             encoding='utf-8')
        if phase == 2:
            template.unlink()
            skill.unlink()
            (project / 'settings.json').write_text('{"defaultTools":["write"]}')
        data = (b'data: {"id":"fixture","model":"local","choices":[{"index":0,'
                b'"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n')
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def run(cli, sqlite):
    with tempfile.TemporaryDirectory(prefix='PanGu session ') as d, \
            http.server.HTTPServer(('127.0.0.1', 0), Peer) as server:
        root = Path(d)
        user = root / 'agent'
        user.mkdir()
        (user / 'settings.json').write_text(json.dumps({
            'defaultTools': ['read'], 'defaultProvider': 'deepseek',
            'defaultModel': 'deepseek-chat'}))
        server.project = root / '.pangu'
        server.project.mkdir()
        server.requests = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        env = {k: os.environ[k] for k in ('PATH', 'SystemRoot', 'TEMP', 'TMP') if k in os.environ}
        env.update(HOME=d, USERPROFILE=d, DEEPSEEK_API_KEY='synthetic',
                   PANGU_DEEPSEEK_ENDPOINT=f'http://127.0.0.1:{server.server_port}/chat/completions')
        flags = ['--sqlite'] if sqlite else []
        try:
            subprocess.run([cli, 'create', str(root / 'session'), *flags,
                            '--agent-dir', str(user), '--cwd', d, '--trust-project',
                            '--deepseek', '/today first', '--reload', '--deepseek', '/today second',
                            '--reload', '--deepseek', '/today third'],
                           env=env, check=True, capture_output=True, timeout=20)
        finally:
            server.shutdown()
            thread.join()
        assert len(server.requests) == 3
        for i, req in enumerate(server.requests):
            assert req['model'] == 'deepseek-chat'
            assert [t['function']['name'] for t in req['tools']] == [['read'], ['read'], ['write']][i]
            system = req['messages'][0]['content']
            assert 'PanGu' in system
            assert ('visible marker' in system) == (i == 1)
            assert ('- read:' in system) == (i < 2)
            assert ('- write:' in system) == (i == 2)
            assert req['messages'][-1]['content'] == ['/today first', 'expanded second', '/today third'][i]


if __name__ == '__main__':
    for sqlite in (False, True):
        run(sys.argv[1], sqlite)
    print('resource session: template/skill insertion, removal and tools reload passed on JSONL and SQLite')
