"""Installed CLI. The tool effect must survive a lost session publication exactly once."""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

cli, storage, model, tool = sys.argv[1:]

def scenario(root, stage):
    session = root / 'history'
    effect = root / 'effect'
    env = dict(os.environ, PANGU_TEST_EFFECT=str(effect))
    def run(op, *args, crash=False):
        cmd = [cli, op, str(session), '--storage-plugin', storage,
               '--durable-driver', '--tasks-db', str(root/'tasks'),
               '--model-plugin', model, '--tools-plugin', tool, *args]
        result = subprocess.run(cmd, cwd=root, capture_output=True, text=True,
                                env=dict(env, PANGU_TEST_STORAGE_CRASH=stage) if crash else env,
                                timeout=10)
        if result.returncode != (73 if crash else 0):
            raise RuntimeError((stage, args, result.returncode, result.stdout, result.stderr))
        return result.stdout.splitlines()

    run('create', '--steer', 'direction', '--follow-up', 'next')
    run('open', '--prompt', 'begin', crash=True)
    if effect.read_bytes() != b'X':
        raise RuntimeError('The tool must execute before publication')
    before = run('open', '--queues')
    if stage in ('partial', 'prepared'):
        if before != ['Queues: steering=1 follow-up=1']:
            raise RuntimeError(('uncommitted messages exposed', before))
    elif 'Queues: steering=0 follow-up=1' not in before:
        raise RuntimeError(('committed steering replayed', before))
    run('open', '--resume')
    history = run('open', '--queues')
    expected = ['user: begin', 'user: direction', 'assistant: [tool mcp__sdk__echo]',
                'tool: external tool', 'assistant: installed native reply', 'user: next',
                'assistant: installed native reply', 'Queues: steering=0 follow-up=0']
    if history != expected or effect.read_bytes() != b'X':
        raise RuntimeError((stage, history, effect.stat().st_size))

def compare(root, backend):
    """Use the same queue workload and compare persisted message order."""
    def transcript(durable):
        session = root / ('durable' if durable else 'core')
        options = list(backend)
        if durable:
            options.extend(['--durable-driver', '--tasks-db', str(root/'tasks')])
        def run(op, *args):
            return subprocess.run([cli, op, str(session), *options, *args], cwd=root,
                                  text=True, capture_output=True, timeout=10, check=True).stdout
        run('create', '--steer', 's1', '--steer', 's2', '--follow-up', 'f1', '--follow-up', 'f2')
        before = run('open', '--queues')
        if before != 'Queues: steering=2 follow-up=2\n':
            raise RuntimeError(before)
        run('open', '--demo', 'base')
        return run('open', '--queues')
    reference = transcript(False)
    actual = transcript(True)
    if (actual != reference or actual.count('assistant: ') != 4 or
            not actual.endswith('Queues: steering=0 follow-up=0\n')):
        raise RuntimeError((reference, actual))

for backend in ([], ['--sqlite'], ['--storage-plugin', storage]):
    with tempfile.TemporaryDirectory() as tmp:
        compare(Path(tmp), backend)

for stage in ('partial', 'prepared', 'published', 'synced'):
    with tempfile.TemporaryDirectory() as tmp:
        scenario(Path(tmp), stage)
