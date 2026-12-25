"""Linux paired default CLI check, using the full history challenge on both versions."""
import hashlib
import json
import os
from pathlib import Path
from statistics import median
import sys

import claw
import claw_load
from claw_resident import children


def capture():
    observer, = (p for p in children(os.getpid())
                 if Path(f'/proc/{p}/exe').resolve() == (claw.BASE/'observer').resolve())
    pid, = children(observer)
    root = Path(f'/proc/{pid}')
    if (root/'exe').resolve() != (claw.STAGE/'pangu').resolve():
        raise RuntimeError('unrelated child')
    counters = {k: int(v) for k,v in
                (line.split(':') for line in (root/'io').read_text().splitlines())}
    path = root/'cwd/session'
    journal = path.with_name(path.name + '.journal')
    published = path.stat().st_size + (journal.stat().st_size if journal.exists() else 0)
    return dict(syscw=counters['syscw'], wchar=counters['wchar'],
                storage_bytes=counters['write_bytes'], published_bytes=published)


def main():
    stages = dict(before=Path(sys.argv[1]).resolve(), after=claw.STAGE)
    samples = {key: [] for key in stages}
    for i in range(4):
        for key in list(stages)[::(-1)**i]:
            claw.STAGE = stages[key]
            row = claw_load.sample('pangu','history')
            if i:
                samples[key].append(row)

    # Keep procfs inspection separate from timing. At the last request the
    # final model answer has not yet been delivered to the agent.
    checkpoints = []
    original = claw_load.Work.next

    def inspect(self, messages):
        reply = original(self, messages)
        if self.calls in (1,64):
            checkpoints.append(capture())
        return reply

    claw_load.Work.next = inspect
    try:
        for i in range(3):
            for key in list(stages)[::(-1)**i]:
                claw.STAGE = stages[key]
                checkpoints.clear()
                claw_load.sample('pangu','history')
                first,last = checkpoints
                samples[key][i].update({k:last[k]-first[k] for k in last})
    finally:
        claw_load.Work.next = original
    print(json.dumps(dict(
        scope='Alternating runs. Timing and wait4 peak use one warmup and three runs. '
              'Separate CLI /proc/io and published-length deltas between requests 1 and 64. '
              'Includes socket and stdout writes. Not a power-loss or flash endurance test.',
        sha256={k:hashlib.sha256((p/'pangu').read_bytes()).hexdigest() for k,p in stages.items()},
        samples=samples, median={k:{m:median(row[m] for row in v) for m in v[0]}
                                 for k,v in samples.items()}), indent=2))


if __name__ == '__main__':
    main()
