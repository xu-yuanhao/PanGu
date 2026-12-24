"""Linux journal reopen and two commits. Independent of the fresh history gate."""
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


def run(target, path, wd):
    # Linux ru_oublock reports 512-byte units. This serial driver launches
    # no other children between snapshots.
    start = resource.getrusage(resource.RUSAGE_CHILDREN).ru_oublock
    cmd = [target, 'open', path, '--agent-dir', wd/'agent',
           '--name', 'revision-a', '--name', 'revision-b']
    with tempfile.TemporaryFile() as output, sp.Popen(
            cmd, cwd=wd, stdout=output, stderr=sp.STDOUT,
            env=dict(os.environ, LD_LIBRARY_PATH=str(claw.LIB))) as child:
        if child.wait():
            raise RuntimeError('CLI did not commit both revisions')
    return {'write_bytes': (resource.getrusage(resource.RUSAGE_CHILDREN).ru_oublock - start) * 512}


def measure(before, after, folder):
    binaries = {'before': before.resolve(), 'after': after.resolve()}
    samples = {k: [] for k in binaries}
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        wd = Path(tmp).resolve()
        sp.run([claw.APP/'pangu_agent_profile', 'jsonl', wd, '1', '64', '16', '64'],
               input=b'\n\n', stdout=sp.PIPE, check=True)
        path = wd/'session-0'
        fixture = path.read_bytes()
        if fixture.count(b'\n') != 129:
            raise ValueError('incomplete 64-turn fixture')
        reference = None
        for trial in range(4):
            for key in list(binaries)[::(-1)**trial]:
                path.write_bytes(fixture)
                with path.open('rb') as f:
                    os.fsync(f.fileno())
                row = run(binaries[key], path, wd)
                data = path.read_bytes()
                if not data.startswith(fixture):
                    raise ValueError('rewritten history')
                tail = [json.loads(line) for line in data[len(fixture):].splitlines()]
                if [(r['version'],r['seq'],r['name']) for r in tail] != [
                        (2,129,'revision-a'),(2,130,'revision-b')]:
                    raise ValueError('wrong journal revisions')
                if reference is None:
                    reference = data
                if data != reference:
                    raise ValueError('byte mismatch')
                if trial:
                    samples[key].append(row)
        return dict(fixture_bytes=len(fixture), final_bytes=len(reference),
                    sha256={k: hashlib.sha256(p.read_bytes()).hexdigest() for k,p in binaries.items()},
                    samples=samples, median={k: {m: median(r[m] for r in rows)
                        for m in rows[0]} for k,rows in samples.items()})


if __name__ == '__main__':
    print(json.dumps(measure(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])), indent=2))
