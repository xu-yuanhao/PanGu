"""CLI model catalog routing, session model selection, and DeepSeek fallback."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

cli = str(Path(sys.argv[1]).resolve())


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.requests.append(
            (self.path, body.get('model'), self.headers.get('Authorization'))
        )
        data = (
            b'data: {"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\n'
            b'data: [DONE]\n\n'
        )
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


with tempfile.TemporaryDirectory() as folder, http.server.ThreadingHTTPServer(
    ('127.0.0.1', 0), Peer
) as server:
    root = Path(folder)
    base = f'http://127.0.0.1:{server.server_port}/'
    providers = {
        name: dict(
            api='openai-completions',
            baseUrl=base + name,
            apiKey='$TEST_' + name,
            models=[dict(id='shared')],
        )
        for name in ('first', 'second')
    }
    catalog_json = json.dumps(dict(providers=providers))
    env = {
        k: os.environ[k]
        for k in ('PATH', 'SystemRoot', 'TEMP', 'TMP')
        if k in os.environ
    }
    env.update(
        HOME=folder,
        USERPROFILE=folder,
        TEST_first='one',
        TEST_second='two',
        DEEPSEEK_API_KEY='fixture-ds-key',
        PANGU_DEEPSEEK_ENDPOINT=base + 'fallback',
    )
    server.requests = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        agent = root / 'agent'
        agent.mkdir()
        (agent / 'models.json').write_text(catalog_json)

        # 1. Generic --prompt + provider switching + reopen persistence (both backends).
        for suffix, flags in (('jsonl', []), ('db', ['--sqlite'])):
            session = root / f'catalog.{suffix}'
            server.requests.clear()
            run = subprocess.run(
                [
                    cli, 'create', str(session), *flags,
                    '--cwd', folder, '--agent-dir', str(agent), '--no-tools',
                    '--model', 'first', 'shared', '--prompt', 'turn1',
                    '--model', 'second', 'shared', '--prompt', 'turn2',
                ],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert run.returncode == 0, (run.stdout, run.stderr)
            assert server.requests == [
                ('/first/chat/completions', 'shared', 'Bearer one'),
                ('/second/chat/completions', 'shared', 'Bearer two'),
            ], server.requests

            # Reopen preserves selected provider/model without repeating --model.
            server.requests.clear()
            reopened = subprocess.run(
                [
                    cli, 'open', str(session), *flags,
                    '--cwd', folder, '--agent-dir', str(agent), '--no-tools',
                    '--prompt', 'turn3',
                ],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert reopened.returncode == 0, (reopened.stdout, reopened.stderr)
            assert server.requests == [
                ('/second/chat/completions', 'shared', 'Bearer two'),
            ], server.requests

        # 2. Legacy --deepseek flag also respects catalog + session model selection.
        server.requests.clear()
        compat = subprocess.run(
            [
                cli, 'create', str(root / 'compat.jsonl'),
                '--cwd', folder, '--agent-dir', str(agent), '--no-tools',
                '--model', 'first', 'shared', '--deepseek', 'compat1',
                '--model', 'second', 'shared', '--deepseek', 'compat2',
            ],
            env=env, capture_output=True, text=True, timeout=15,
        )
        assert compat.returncode == 0, (compat.stdout, compat.stderr)
        assert server.requests == [
            ('/first/chat/completions', 'shared', 'Bearer one'),
            ('/second/chat/completions', 'shared', 'Bearer two'),
        ], server.requests

        # 3. Catalog default (first entry) when no --model or settings.json default.
        server.requests.clear()
        default_run = subprocess.run(
            [
                cli, 'create', str(root / 'default.jsonl'),
                '--cwd', folder, '--agent-dir', str(agent), '--no-tools',
                '--prompt', 'default-entry',
            ],
            env=env, capture_output=True, text=True, timeout=15,
        )
        assert default_run.returncode == 0, (default_run.stdout, default_run.stderr)
        assert server.requests == [
            ('/first/chat/completions', 'shared', 'Bearer one'),
        ], server.requests

        # 4. settings.json defaultProvider/defaultModel selects catalog provider.
        agent_settings = root / 'agent-settings'
        agent_settings.mkdir()
        (agent_settings / 'models.json').write_text(catalog_json)
        (agent_settings / 'settings.json').write_text(
            json.dumps({'defaultProvider': 'second', 'defaultModel': 'shared'})
        )
        server.requests.clear()
        settings_run = subprocess.run(
            [
                cli, 'create', str(root / 'settings.jsonl'),
                '--cwd', folder, '--agent-dir', str(agent_settings), '--no-tools',
                '--prompt', 'from-settings',
            ],
            env=env, capture_output=True, text=True, timeout=15,
        )
        assert settings_run.returncode == 0, (settings_run.stdout, settings_run.stderr)
        assert server.requests == [
            ('/second/chat/completions', 'shared', 'Bearer two'),
        ], server.requests

        # 5. Unknown provider fails without hitting fallback endpoint.
        server.requests.clear()
        unknown = subprocess.run(
            [
                cli, 'create', str(root / 'unknown.jsonl'),
                '--cwd', folder, '--agent-dir', str(agent), '--no-tools',
                '--model', 'missing', 'shared', '--prompt', 'nope',
            ],
            env=env, capture_output=True, text=True, timeout=15,
        )
        assert unknown.returncode != 0
        assert server.requests == [], server.requests

        # 6. Malformed models.json fails without falling back to DeepSeek.
        bad_agent = root / 'bad-agent'
        bad_agent.mkdir()
        (bad_agent / 'models.json').write_text('{not valid json')
        server.requests.clear()
        bad = subprocess.run(
            [
                cli, 'create', str(root / 'bad.jsonl'),
                '--cwd', folder, '--agent-dir', str(bad_agent), '--no-tools',
                '--prompt', 'bad-catalog',
            ],
            env=env, capture_output=True, text=True, timeout=15,
        )
        assert bad.returncode != 0
        assert 'model catalog plugin installation failed' in bad.stderr
        assert server.requests == [], server.requests

        # 7. Absent models.json preserves DeepSeek fallback for both --deepseek and --prompt.
        no_catalog = root / 'no-catalog'
        no_catalog.mkdir()
        server.requests.clear()
        for idx, flag in enumerate(('--deepseek', '--prompt')):
            ds = subprocess.run(
                [
                    cli, 'create', str(root / f'ds{idx}.jsonl'),
                    '--cwd', folder, '--agent-dir', str(no_catalog), '--no-tools',
                    flag, 'hello-ds',
                ],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert ds.returncode == 0, (ds.stdout, ds.stderr)
        assert server.requests == [
            ('/fallback', 'deepseek-chat', 'Bearer fixture-ds-key'),
            ('/fallback', 'deepseek-chat', 'Bearer fixture-ds-key'),
        ], server.requests

        # 8. CLI argument validation for --prompt.
        invalid_session = root / 'invalid.jsonl'
        for bad_args in (
            ['--prompt'],
            ['--demo', 'a', '--prompt', 'b'],
            ['--prompt', 'a', '--tui'],
        ):
            res = subprocess.run(
                [cli, 'create', str(invalid_session), *bad_args],
                env=env, capture_output=True, text=True, timeout=10,
            )
            assert res.returncode == 2, (bad_args, res.returncode, res.stderr)
            assert not invalid_session.exists()
    finally:
        server.shutdown()
        thread.join()

print('CLI catalog routing, session model selection, and DeepSeek fallback passed')
