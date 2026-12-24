"""Linux diagnostic only. Reuse the verified history workload, discard timings."""
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import tempfile

import claw_load as load

CALLS = ('fsync', 'fdatasync', 'rename', 'renameat', 'renameat2', 'write',
         'writev', 'pwrite64', 'pwritev', 'openat', 'execve')


def measure():
    tracer = shutil.which('strace')
    if not tracer:
        raise RuntimeError('strace required')
    stage = load.c.STAGE
    rows = {}
    with tempfile.TemporaryDirectory() as folder:
        try:
            load.c.STAGE = Path(folder)
            for name in load.c.BIN:
                binary = stage / name
                summary = Path(folder) / (name + '.summary')
                wrapper = Path(folder) / name
                args = [tracer, '-f', '-qq', '-c', '-e', 'trace=' + ','.join(CALLS),
                        '-o', str(summary), str(binary)]
                wrapper.write_text('#!/bin/sh\nexec ' + shlex.join(args) + ' "$@"\n')
                wrapper.chmod(0o700)
                load.sample(name, 'history')
                counts = dict.fromkeys(CALLS, 0)
                errors = {}
                for line in summary.read_text().splitlines():
                    fields = line.split()
                    if fields and fields[-1] in counts:
                        counts[fields[-1]] = int(fields[3])
                        if len(fields) == 6:
                            errors[fields[-1]] = int(fields[4])
                if not counts['execve'] or not counts['openat']:
                    raise ValueError('incomplete syscall summary')
                rows[name] = dict(sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                                  calls=counts, errors=errors)
        finally:
            load.c.STAGE = stage
    return rows


if __name__ == '__main__':
    print(json.dumps(measure(), indent=2))
