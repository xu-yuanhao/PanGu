"""Compare CLI reopen cost on semantically identical 64-turn sessions.

Storage formats may differ across compared revisions, so each binary creates
its own deterministic fixture through the public CLI. Reopen output must be
identical across binaries, while each binary's own files must remain unchanged.
"""
from pathlib import Path
import hashlib
import json
import os
import statistics
import subprocess
import sys
import tempfile

from claw import BASE, BIN, LIB

before = Path(sys.argv[1]).resolve()
after = BIN['pangu']
turns = 64


def fixture(binary, wd):
    path = wd/'session'
    demo = [arg for i in range(turns) for arg in ('--demo', f'turn{i:02d}')]
    env = dict(os.environ, LD_LIBRARY_PATH=str(LIB))
    subprocess.run([binary, 'create', path, '--agent-dir', wd/'agent', *demo],
                   cwd=wd, env=env, check=True, stdout=subprocess.PIPE,
                   stderr=subprocess.PIPE)
    return path


def files(path):
    journal = path.with_name(path.name + '.journal')
    return {p.name: p.read_bytes() for p in (path, journal) if p.exists()}


with tempfile.TemporaryDirectory(dir=BASE) as tmp:
    root = Path(tmp)
    samples = {'before': [], 'after': []}
    reference = None
    sizes = {}
    for i in range(3):
        for key in list(samples)[::1 if i % 2 == 0 else -1]:
            binary = before if key == 'before' else after
            wd = root/f'{key}-{i}'
            wd.mkdir()
            path = fixture(binary, wd)
            original = files(path)
            raw = subprocess.check_output([BASE/'observer', binary, 'open', path,
                                           '--agent-dir', wd/'agent'], cwd=wd, timeout=60)
            output, _, info = raw.rpartition(b'CLAW_OBSERVER ')
            start, end, peak = map(int, info.split())
            if reference is None:
                reference = output
            if not output or output != reference or files(path) != original:
                raise ValueError('history changed')
            sizes[key] = sum(map(len, original.values()))
            samples[key].append(dict(elapsed_ms=(end-start)/1e6, peak_kib=peak))
    med = {k:{m:statistics.median(r[m] for r in rows) for m in rows[0]}
           for k,rows in samples.items()}
    ok = (med['after']['peak_kib'] <= .8*med['before']['peak_kib'] and
          med['after']['elapsed_ms'] <= 1.2*med['before']['elapsed_ms'])
    print(json.dumps(dict(turns=turns, bytes=sizes, samples=samples, medians=med, passed=ok,
                          sha256={p.name:hashlib.sha256(p.read_bytes()).hexdigest()
                                  for p in (before, after)}), indent=2))
    sys.exit(0 if ok else 1)
