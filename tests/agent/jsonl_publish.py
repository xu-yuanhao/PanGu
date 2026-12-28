#!/usr/bin/env python3
"""Linux syscall-level regression for framed JSONL atomic publication.

Every commit appends one checksummed frame and then publishes a fixed-size
commit slot in place. There must be no hardlink rotation, replacement rename,
rename exchange or block-clone probe: committed payload bytes are append-only
and per-commit directory metadata traffic is unnecessary.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('profile')
parser.add_argument('scratch')
parser.add_argument('--strace', default='strace')
parser.add_argument('--require-reflink', action='store_true')
args = parser.parse_args()

turns = 8
commits = turns * 2
with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
    log = Path(tmp) / 'strace.log'
    command = [
        args.strace, '-o', str(log),
        '-e', 'trace=ioctl,link,linkat,rename,renameat,renameat2',
        args.profile, 'jsonl', tmp, '1', str(turns), '64', '256',
    ]
    run = subprocess.run(command, input=b'\n\n', stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE)
    if run.returncode:
        raise SystemExit(f'profile host failed: {run.returncode}\n{run.stderr.decode(errors="replace")}')
    text = log.read_text()

def successful(name):
    pattern = re.compile(rf'^{re.escape(name)}\(.*\) = 0$', re.MULTILINE)
    return len(pattern.findall(text))

rename_ok = successful('rename') + successful('renameat')
exchange_ok = successful('renameat2')
link_ok = successful('link') + successful('linkat')
clones = [line for line in text.splitlines() if 'FICLONE' in line]

# In-place checksum slots publish every commit without directory metadata
# traffic. No rotation, replacement rename, exchange or clone probe may remain.
if (rename_ok, exchange_ok, link_ok, clones) != (0, 0, 0, []):
    raise SystemExit(
        f'framed publication mismatch: rename={rename_ok} '
        f'exchange={exchange_ok} link={link_ok} clones={len(clones)}\n{text}')

print(f'framed-slots: commits={commits} rename=0 exchange=0 link=0 clones=0')

# Exercise the buffered reader independently of the large-frame case above.
# The profile announces the retained state before closing and replaying it.
# Trace only journal operations, separating initial verification from append.
with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
    log = Path(tmp) / 'replay.log'
    journal = Path(tmp).resolve() / 'session-0.journal'
    command = [
        args.strace, '-yy', '-s', '0', '-o', str(log),
        '-e', 'trace=pread64,preadv,pwrite64,pwritev,fdatasync,fsync',
        args.profile, 'jsonl', tmp, '1', '64', '16', '64',
    ]
    subprocess.run(command, input=b'\n\n', check=True, capture_output=True)
    ops = [line.split('(', 1)[0] for line in log.read_text().splitlines()
           if f'<{journal}>' in line and re.search(r'= \d+$', line)]
    syncs = [i for i, op in enumerate(ops) if op in ('fdatasync', 'fsync')]
    if len(syncs) != 129:
        raise SystemExit(f'expected initial sync and 128 revision syncs, saw {len(syncs)}')
    first_append = next(i for i, op in enumerate(ops) if i > syncs[0] and op.startswith('pwrite'))
    if any(op.startswith('pread') for op in ops[first_append:syncs[-1]]):
        raise SystemExit('history reread during append')
    reads = sum(op.startswith('pread') for op in ops[syncs[-1]+1:])
    if not 0 < reads < len(syncs):
        raise SystemExit(f'expected batched replay of 129 frames, saw {reads} reads')
    print(f'journal: syncs={len(syncs)} append_reads=0 replay_reads={reads}')
