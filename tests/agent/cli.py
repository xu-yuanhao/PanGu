"""CLI argument validation and backend selection; network-free."""
from pathlib import Path
import os
import json
import subprocess
import sys
import tempfile

from journal_fixture import framed_records

cli = str(Path(sys.argv[1]).resolve())
for option in ('--help', '-h'):
    help_run = subprocess.run([cli, option], capture_output=True, check=True)
    assert b'create|open FILE' in help_run.stdout and not help_run.stderr
bad = subprocess.run([cli, '--unknown'], capture_output=True)
assert bad.returncode == 2 and b'create|open FILE' in bad.stderr
for backend in ('jsonl', 'sqlite'):
    path = Path('cli-options.' + backend).resolve()
    path.unlink(missing_ok=True)
    flag = ['--sqlite'] if backend == 'sqlite' else []
    created = subprocess.check_output([cli, 'create', str(path), *flag,
                                      '--demo', 'first', '--demo', 'second'], text=True)
    assert created.count('assistant: PanGu deterministic demo response') == 2
    opened = subprocess.check_output([cli, 'open', str(path), *flag], text=True)
    assert created == opened
    tree = subprocess.check_output([cli, 'open', str(path), *flag,
                                    '--switch', '2', '--demo', 'branch', '--tree'], text=True)
    assert 'entry=5 parent=2' in tree
    compacted = subprocess.check_output([cli, 'open', str(path), *flag,
                                         '--switch', '4', '--compact-summary', '3', 'synthetic summary',
                                         '--tree', '--usage'], text=True)
    assert 'kind=compaction kept=3' in compacted
    restored = subprocess.check_output([cli, 'open', str(path), *flag, '--switch', '6'], text=True)
    branch = subprocess.check_output([cli, 'open', str(path), *flag], text=True)
    assert 'user: branch' in branch and 'user: second' not in branch
    queued = subprocess.check_output([cli, 'open', str(path), *flag,
                                       '--steer', 'queued-steer', '--follow-up', 'queued-follow', '--queues'], text=True)
    assert 'Queues: steering=1 follow-up=1' in queued
    pending = subprocess.check_output([cli, 'open', str(path), *flag, '--queues'], text=True)
    assert 'Queues: steering=1 follow-up=1' in pending
    resumed = subprocess.check_output([cli, 'open', str(path), *flag, '--resume-demo', '--queues'], text=True)
    assert resumed.count('user: queued-steer') == 1 and resumed.count('user: queued-follow') == 1
    assert 'Queues: steering=0 follow-up=0' in resumed
    cleared = subprocess.check_output([cli, 'open', str(path), *flag,
                                       '--follow-up', 'discard', '--clear-queue', 'follow-up', '--queues'], text=True)
    assert 'Queues: steering=0 follow-up=0' in cleared
    path.unlink()
path = Path('cli-invalid.jsonl').resolve()
path.unlink(missing_ok=True)
for options in (['--unknown'], ['--demo'], ['--demo', 'one', '--tui-demo']):
    result = subprocess.run([cli, 'create', str(path), *options], capture_output=True)
    assert result.returncode == 2
    assert not path.exists()
env = os.environ.copy()
env.pop('DEEPSEEK_API_KEY', None)
# Missing auth is a request failure after session creation, not a CLI env gate.
# Isolate user credentials and forbid accidental external model access.
with tempfile.TemporaryDirectory() as empty:
    env['PANGU_AGENT_DIR'] = empty
    env['PANGU_DEEPSEEK_ENDPOINT'] = 'http://127.0.0.1:1/chat/completions'
    result = subprocess.run([cli, 'create', str(path), '--deepseek', 'no key'],
                            env=env, capture_output=True, timeout=5)
assert result.returncode != 0
path.unlink(missing_ok=True)
print('CLI repeated input, both backends, argument/no-key failures passed')

env['DEEPSEEK_API_KEY'] = 'synthetic-test-key'
env['PANGU_CONTEXT_TOKENS'] = 'not-a-number'
result = subprocess.run([cli, 'create', str(path), '--deepseek', 'invalid config'], env=env, capture_output=True)
assert result.returncode != 0 and not path.exists()

# No snapshot writer or silent format migration.
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)/'session'
    for flag in ('--v1', '--delta'):
        assert subprocess.run([cli,'create',path,flag],capture_output=True).returncode == 2
        assert not path.exists()
    subprocess.run([cli,'create',path,'--demo','before'], check=True, capture_output=True)
    data_path = path.with_name(path.name + '.journal')
    before = data_path.read_bytes()
    text = subprocess.check_output([cli,'open',path,'--demo','after'], text=True)
    assert 'before' in text and 'after' in text and data_path.read_bytes().startswith(before)
    rows = [json.loads(line) for line in framed_records(path)]
    assert len(rows)==5 and all(row['version']==2 and 'messages' not in row for row in rows)
    assert [len(row['tree']['nodes']) for row in rows] == [0,1,1,1,1]
    for bad in [dict(format='pangu.session', version=1, seq=0, documents={}, messages=[]),
                dict(rows[0], checkpoint=True, seq=15)]:
        old = (json.dumps(bad)+'\n').encode()
        path.write_bytes(old)
        assert subprocess.run([cli,'open',path,'--demo','after'],capture_output=True).returncode
        assert path.read_bytes() == old
