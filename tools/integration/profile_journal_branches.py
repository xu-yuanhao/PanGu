"""Linux CLI diagnostic. Verify journal entries across large branch edits."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def trial(cli):
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / 'session'

        def call(*args):
            verb = 'open' if path.exists() else 'create'
            return subprocess.check_output(
                [cli, verb, path, '--agent-dir', folder, *args], cwd=folder)

        call('--demo', 'root', '--demo', 'kept', '--switch', '2',
             '--demo', 'branch', '--label', '3', 'old', '--name', 'project')
        payload = []
        for i in range(15):
            payload.extend(['--demo', f'turn{i}-' + 'x'*44000])
        start = time.monotonic()
        call(*payload)
        save = time.monotonic()-start
        rows = [json.loads(line) for line in path.read_bytes().splitlines()]
        if len(rows) != 40:
            raise ValueError('missing revisions')
        count = 0
        for seq, row in enumerate(rows):
            if (row['version'] != 2 or 'checkpoint' in row or 'messages' in row or
                    row['seq'] != seq or row['base'] != count):
                raise ValueError('invalid incremental record')
            count += len(row['tree']['nodes'])
        size = path.stat().st_size
        start = time.monotonic()
        history = call('--tree')
        elapsed = time.monotonic()-start
        if b'label=old' not in history or b'entry=5 parent=2' not in history:
            raise ValueError('missing label or parent')
        call('--switch', '4')
        old = call()
        call('--switch', '6')
        branch = call()
        if (b'user: kept' not in old or b'user: branch' in old or
                b'user: branch' not in branch or b'user: kept' in branch):
            raise ValueError('reopened the wrong branch')
        return dict(lines=len(rows), size=size, seq=rows[-1]['seq'],
                    first=rows[0]['seq'], save_ms=save*1000, reopen_ms=elapsed*1000,
                    tree=hashlib.sha256(history).hexdigest())


if __name__ == '__main__':
    cli = Path(sys.argv[1]).resolve()
    results = [trial(cli) for _ in range(3)]
    if len({item['tree'] for item in results}) != 1:
        raise ValueError('inconsistent reopened trees')
    print(json.dumps(results))
