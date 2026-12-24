"""Exercise the services-owned native UI module through the shipped CLI."""
import json
import os
from pathlib import Path
import platform
import shutil
import sys
import tempfile
from session_pty import Terminal, backends

exe = str(Path(sys.argv[1]).resolve())
module = Path(sys.argv[2]).resolve()
for flags in [() if b == 'jsonl' else ('--sqlite',) for b in backends]:
    with tempfile.TemporaryDirectory(prefix='pangu UI 扩展 ') as directory:
        root = Path(directory)
        agent = root / 'user'
        agent.mkdir()
        trusted = root / 'trusted'
        pkg = trusted / 'packages/ui-demo'
        pkg.mkdir(parents=True)
        shutil.copyfile(module, pkg / 'module.bin')
        arch = platform.machine().lower()
        manifest = dict(name='ui-demo', version='1', entry='module.bin', abi=5,
                        platform=platform.system().lower(),
                        arch={'arm64':'aarch64','amd64':'x86_64'}.get(arch,arch))
        (pkg / 'pangu.json').write_text(json.dumps(manifest))
        session = root / '会话.db'
        args = (*flags, '--agent-dir', str(agent), '--extensions-dir', str(trusted),
                '--cwd', str(root), '--tui' if os.getenv('PG_TEST_REAL', '1') == '1' else '--tui-demo')
        env = dict(DEEPSEEK_API_KEY='synthetic', PANGU_DEEPSEEK_ENDPOINT='http://127.0.0.1:1')
        t = Terminal('create',str(session),args,executable=exe,environment=env)
        try:
            t.until(b'Current leaf:')
            t.send(b'/extensions\r')
            t.until(b'available  ui-demo')
            t.send(b'/extensions install ui-demo\r')
            t.until(b'Choose a color')
            t.send(b'\x1b[B')
            t.until(b'> Blue')
            t.send(b'\r')
            t.until(b'Send a message?')
            t.send(b'y')
            t.until(b'Enter a message')
            t.send('中文消息\r'.encode())
            t.until(b'Status ui-demo/color: Blue')
            t.until(b'Panel ui-demo/demo: UI demo')
            t.until(b'Tool ui-demo/read: Read file')
            t.until('Notice ui-demo/: 中文消息'.encode())
            t.send(b'/commands\r')
            t.until(b'/ui-demo')
            t.until(b'Show UI demo status')
            t.send(b'/ui-de\t\r')
            t.until(b'UI demo ready')
            t.send(b'/extensions config ui-demo {"label":"new-value"}\r')
            t.until(b'Extension configuration updated')
            t.until(b'Choose a color')
            t.send(b'\x03')
            t.until(b'new-value')
            for op in ('reload', 'disable', 'enable'):
                t.send(b'/extensions ' + op.encode() + (b'' if op == 'reload' else b' ui-demo') + b'\r')
                t.until(b'Extension catalog updated')
                if op == 'disable':
                    t.send(b'/extensions\r')
                    t.until(b'disabled  ui-demo')
                    t.send(b'/commands\r')
                    assert b'/ui-demo' not in t.until(b'/retry')
                    t.send(b'/queues\r')
                    assert b'ui-demo/' not in t.until(b'Queued: steer=')
                else:
                    t.until(b'Choose a color')
                    if op == 'reload':
                        t.send(b'\x03')
                        t.until(b'new-value')
            # Close while the selection is outstanding.
            t.send(b'\x04')
            t.proc.wait(timeout=6)
            assert t.proc.returncode == 0
            import termios
            assert termios.tcgetattr(t.slave) == t.saved
        finally:
            t.dispose()
        t = Terminal('open',str(session),args,executable=exe,environment=env)
        try:
            t.until(b'Choose a color')
            t.send(b'\x03')
            t.until(b'new-value')
            t.send(b'/ui-demo\r')
            t.until(b'UI demo ready')
            t.send(b'/extensions remove ui-demo\r')
            t.until(b'Extension catalog updated')
            t.send(b'/extensions\r')
            t.until(b'available  ui-demo')
            t.send(b'/queues\r')
            assert b'ui-demo/' not in t.until(b'Queued: steer=')
            t.close()
        finally:
            t.dispose()
        assert json.loads((trusted/'extensions.json').read_text()) == []
        assert '中文消息'.encode() not in session.read_bytes()
print('CLI native UI: selection, confirm, input, notice, config, unload and restart passed')
