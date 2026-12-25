"""Linux journal reopen and two commits, using semantically identical fixtures.

Compared revisions may use incompatible physical storage formats. Each binary
therefore creates its own deterministic 64-turn fixture through the public CLI;
record semantics and append-only preservation are checked in that format.
"""
import hashlib
import json
import os
import resource
from pathlib import Path
from statistics import median
import subprocess as sp
import sys
import tempfile

import claw

turns = 64


def framed_records(data):
    records = []
    pos = 0
    while pos < len(data):
        head = data[pos:pos + 40]
        if len(head) != 40 or not head.startswith(b'#PGJ3 '):
            raise ValueError('invalid frame header')
        length = int(head[:-1].split(b' ')[1], 16)
        payload = data[pos + 40:pos + 40 + length]
        if len(payload) != length or data[pos + 40 + length:pos + 50 + length] != b'#PGCOMMIT\n':
            raise ValueError('invalid frame')
        records.append(payload)
        raw = pos + 50 + length
        pos = raw + ((512 - raw % 512) % 512)
    if pos != len(data):
        raise ValueError('partial trailing frame')
    return records


def journal_path(path):
    return path.with_name(path.name + '.journal')


def files(path):
    journal = journal_path(path)
    return {p.name: p.read_bytes() for p in (path, journal) if p.exists()}


def write_files(path, state):
    journal = journal_path(path)
    for p in (path, journal):
        if p.name in state:
            p.write_bytes(state[p.name])
            with p.open('rb') as f:
                os.fsync(f.fileno())
        elif p.exists():
            p.unlink()


def make_fixture(binary, path, wd):
    demo = [arg for i in range(turns) for arg in ('--demo', f'turn{i:02d}')]
    env = dict(os.environ, LD_LIBRARY_PATH=str(claw.LIB))
    sp.run([binary, 'create', path, '--agent-dir', wd/'agent', *demo],
           input=b'\n\n', stdout=sp.PIPE, stderr=sp.PIPE, check=True, env=env)
    return files(path)


def run(target, path, wd):
    # Linux ru_oublock reports 512-byte units. This serial driver launches
    # no other children between snapshots.
    start = resource.getrusage(resource.RUSAGE_CHILDREN).ru_oublock
    cmd = [target, 'open', path, '--agent-dir', wd/'agent',
           '--name', 'revision-a', '--name', 'revision-b']
    env = dict(os.environ, LD_LIBRARY_PATH=str(claw.LIB))
    with tempfile.TemporaryFile() as output, sp.Popen(
            cmd, cwd=wd, stdout=output, stderr=sp.STDOUT, env=env) as child:
        if child.wait():
            raise RuntimeError('CLI did not commit both revisions')
    return {'write_bytes': (resource.getrusage(resource.RUSAGE_CHILDREN).ru_oublock - start) * 512}


def measure(before, after, folder):
    binaries = {'before': before.resolve(), 'after': after.resolve()}
    samples = {k: [] for k in binaries}
    final_bytes = {}
    fixture_bytes = {}
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        root = Path(tmp).resolve()
        fixtures = {}
        for key, binary in binaries.items():
            wd = root/(key+'-fixture')
            wd.mkdir()
            fixtures[key] = make_fixture(binary, wd/'session', wd)
            fixture_bytes[key] = sum(map(len, fixtures[key].values()))
        reference = {}
        for trial in range(4):
            for key in list(binaries)[::(-1)**trial]:
                wd = root/f'{key}-{trial}'
                wd.mkdir()
                path = wd/'session'
                write_files(path, fixtures[key])
                original = files(path)
                row = run(binaries[key], path, wd)
                data = files(path)
                journal_name = 'session.journal'
                if journal_name in original and not data[journal_name].startswith(original[journal_name]):
                    raise ValueError('rewritten history')
                raw_records = framed_records(data[journal_name]) if journal_name in data \
                    else data['session'].splitlines(keepends=True)
                if len(raw_records) != 2*turns + 3:
                    raise ValueError('wrong journal length')
                tail = [json.loads(line) for line in raw_records[-2:]]
                if [(r['version'],r['seq'],r['name']) for r in tail] != [
                        (2,129,'revision-a'),(2,130,'revision-b')]:
                    raise ValueError('wrong journal revisions')
                if key not in reference:
                    reference[key] = data
                if data != reference[key]:
                    raise ValueError('byte mismatch')
                if trial:
                    samples[key].append(row)
        final_bytes = {k: sum(map(len, v.values())) for k,v in reference.items()}
        return dict(fixture_bytes=fixture_bytes, final_bytes=final_bytes,
                    sha256={k: hashlib.sha256(p.read_bytes()).hexdigest() for k,p in binaries.items()},
                    samples=samples, median={k: {m: median(r[m] for r in rows)
                        for m in rows[0]} for k,rows in samples.items()})


if __name__ == '__main__':
    print(json.dumps(measure(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])), indent=2))
