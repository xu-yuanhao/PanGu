"""Separate Linux diagnostic: a reader holds the last published request
until the following request arrives. No changes to the 64-turn model."""
import hashlib
import json
import os
from pathlib import Path
from statistics import median
import sys

import claw
import claw_load
from claw_resident import children
from claw_storage import capture


def sample():
    original = claw_load.Work.next
    held = None
    checkpoints = []

    def inspect(self, messages):
        nonlocal held
        reply = original(self, messages)
        observer, = (pid for pid in children(os.getpid())
                     if Path(f'/proc/{pid}/exe').resolve() == (claw.BASE/'observer').resolve())
        pid, = children(observer)
        path = Path(f'/proc/{pid}/cwd/session')
        if held:
            if os.fstat(held.fileno()).st_size != expected[-1]:
                raise ValueError('an old reader observed a later revision')
            held.close()
        held = path.open('rb')
        expected.append(os.fstat(held.fileno()).st_size)
        if self.calls in (1, 64):
            checkpoints.append(capture())
        return reply

    expected = []
    claw_load.Work.next = inspect
    try:
        row = claw_load.sample('pangu','history')
        if len(expected)!=64 or os.fstat(held.fileno()).st_size!=expected[-1]:
            raise ValueError('missing or modified reader snapshot')
        first, last = checkpoints
        row.update({k:last[k]-first[k] for k in first})
        return row
    finally:
        if held:
            held.close()
        claw_load.Work.next = original


def main():
    stages = dict(before=Path(sys.argv[1]).resolve(), after=claw.STAGE)
    samples = {key: [] for key in stages}
    for i in range(4):
        for key in list(stages)[::(-1)**i]:
            claw.STAGE = stages[key]
            row = sample()
            if i:
                samples[key].append(row)
    print(json.dumps(dict(
        sha256={k:hashlib.sha256((p/'pangu').read_bytes()).hexdigest() for k,p in stages.items()},
        samples=samples, median={k:{m:median(row[m] for row in v) for m in v[0]}
                                 for k,v in samples.items()}), indent=2))


if __name__=='__main__':
    main()
