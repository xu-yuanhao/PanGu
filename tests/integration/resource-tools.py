"""Verify picker submission, resource reload and tool sets across CLI restarts."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import pty
import re
import subprocess
import sys
import tempfile
import termios
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tui'))
from session_pty import Terminal


def content(message):
    value = message.get('content')
    return value if isinstance(value, str) else ''.join(b['text'] for b in value or [])


class Provider(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.requests.append(request)
        step = len(self.server.requests)
        if step in (1, 4):
            name, path = ('read', 'sample.txt') if step == 1 else ('ls', '.')
            call = {'index': 0, 'id': name + '-one',
                    'function': {'name': name, 'arguments': json.dumps({'path': path})}}
            choice = {'delta': {'tool_calls': [call]}, 'finish_reason': 'tool_calls'}
        else:
            reply = {2: 'file received', 3: 'skill received', 5: 'listing received',
                     6: 'plain reply', 7: 'archived context', 8: 'branch reply'}[step]
            choice = {'delta': {'content': reply}, 'finish_reason': 'stop'}
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        chunk = {'choices': [choice], 'usage': {'prompt_tokens': 2, 'completion_tokens': 2}}
        self.wfile.write(('data: ' + json.dumps(chunk) + '\n\ndata: [DONE]\n\n').encode())


def tools(request):
    names = [t['function']['name'] for t in request.get('tools', [])]
    assert len(names) == len(set(names)), names
    return set(names)


def terminal(cli, args, wd, env, mode):
    t = Terminal.__new__(Terminal)
    t.master, t.slave = pty.openpty()
    t.saved = termios.tcgetattr(t.slave)
    t.output, t.cursor = bytearray(), 0
    t.proc = subprocess.Popen([cli, mode, *args, '--tui'], stdin=t.slave, stdout=t.slave,
                              stderr=t.slave, cwd=wd, env=env)
    return t


def exercise(cli, server, wd, storage):
    agent = wd / 'agent'
    prompts = agent / 'prompts'
    prompts.mkdir(parents=True)
    template = prompts / 'inspectfile.md'
    template.write_text('template body')
    (wd / 'sample.txt').write_text('local file marker')
    args = [wd / 'session', *storage, '--cwd', wd, '--agent-dir', agent]
    env = dict(os.environ, TERM='xterm-256color', HOME=str(wd), DEEPSEEK_API_KEY='fixture',
               PANGU_DEEPSEEK_ENDPOINT=f'http://127.0.0.1:{server.server_port}/v1/chat/completions')
    env.pop('PANGU_MODEL', None)
    server.requests = []
    t = terminal(cli, args, wd, env, 'create')

    def pick(label, answer):
        t.send(b'/resources\r')
        t.until(label)
        t.send(b'\r')
        t.until(answer)
        t.until(b'Tokens:')

    try:
        t.until(b'Current leaf:')
        pick(b'inspectfile (template)', b'file received')
        template.unlink()
        skill = agent / 'skills/inspect/SKILL.md'
        skill.parent.mkdir(parents=True)
        skill.write_text('---\nname: inspect\ndescription: Inspect sample\n'
                         'disable-model-invocation: true\n---\ninspect body')
        settings = agent / 'settings.json'
        settings.write_text(json.dumps({'defaultTools': ['read']}))
        t.send(b'/reload\r')
        t.until(b'Resources reloaded')
        pick(b'inspect (skill)', b'skill received')
        t.close()
    finally:
        t.dispose()

    def reopen(*options):
        return subprocess.check_output([cli, 'open', *args, *options], cwd=wd, env=env,
                                       text=True, timeout=12)

    settings.write_text(json.dumps({'defaultTools': ['read', 'ls']}))
    reopen('--exec-tools', '--deepseek', 'list workspace')
    reopen('--no-tools', '--deepseek', 'plain request')
    saved = reopen()
    first, read, selected, execution, listing, plain = server.requests
    files = tools(first)
    assert {'read', 'edit', 'write'} <= files, files
    extra = {'bash', 'ls', 'grep', 'find'}
    assert not files & extra
    assert tools(read) == files
    assert tools(selected) == {'read'}
    assert tools(execution) == tools(listing) == {'read', 'ls'}
    assert not tools(plain)
    assert content(first['messages'][-1]) == 'template body'
    expanded = (f'<skill name="inspect" location="{skill}">\n'
                f'References are relative to {skill.parent}.\n\ninspect body\n</skill>')
    assert content(selected['messages'][-1]) == expanded, selected['messages'][-1]
    for request, ident, marker in ((read, 'read-one', 'local file marker'),
                                   (listing, 'ls-one', 'sample.txt')):
        last = request['messages'][-1]
        assert last['role'] == 'tool' and last['tool_call_id'] == ident
        assert marker in content(last), last
    for marker in ('template body', 'local file marker', 'file received', 'inspect body',
                   'skill received', 'listing received', 'plain reply'):
        assert marker in saved, (marker, saved)

    t = terminal(cli, args, wd, env, 'open')
    try:
        replay = t.until(b'plain reply')
        original = re.search(rb'Current leaf: (\d+)', replay)[1]
        t.send(b'/compact 0\r')
        t.until(b'Compaction complete')
        t.until(b'archived context')
        t.send(b'/tree\r')
        t.until(b' compaction')
        t.send(b'\x03')
        t.send(b'/branch 0\r')
        t.until(b'Current leaf: 0')
        t.send(b'new branch\r')
        t.until(b'branch reply')
        t.until(b'Tokens:')
        t.close()
    finally:
        t.dispose()
    summary, fork = server.requests[6:]
    assert not tools(summary)
    transcript = '\n'.join(map(content, summary['messages']))
    assert 'context summarization assistant' in transcript and 'listing received' in transcript and 'plain request' in transcript
    assert content(fork['messages'][-1]) == 'new branch'
    assert not any('plain reply' in content(m) for m in fork['messages'])
    branch = reopen()
    assert 'branch reply' in branch and 'plain reply' not in branch
    t = terminal(cli, args, wd, env, 'open')
    try:
        t.until(b'branch reply')
        t.send(b'/switch ' + original + b'\r')
        t.until(b'Current leaf: ' + original)
        t.until(b'plain reply')
        t.close()
    finally:
        t.dispose()
    assert reopen() == saved


with ThreadingHTTPServer(('127.0.0.1', 0), Provider) as server:
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        for storage in ((), ('--sqlite',)):
            with tempfile.TemporaryDirectory(prefix='pangu picker ') as tmp:
                exercise(Path(sys.argv[1]).resolve(), server, Path(tmp).resolve(), storage)
    finally:
        server.shutdown()
        thread.join()
