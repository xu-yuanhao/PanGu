#!/usr/bin/env python3
"""Linux syscall-level regression for JSONL atomic publication.

The profile host performs its normal byte-for-byte verification and reopen.
This test additionally pins the publication mechanism: every commit after the
first must either use one successful RENAME_EXCHANGE or the hardlink+rename
fallback, never a mixture. FICLONERANGE may be probed, but an unsupported
filesystem must not be probed again after the first failure.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('profile')
parser.add_argument('scratch')
parser.add_argument('--require-reflink', action='store_true')
args = parser.parse_args()

turns = 8
commits = turns * 2
with tempfile.TemporaryDirectory(dir=args.scratch) as tmp:
    log = Path(tmp) / 'strace.log'
    command = [
        'strace', '-o', str(log),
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

def attempted_clone_lines():
    return [line for line in text.splitlines() if 'FICLONERANGE' in line]

renameat2_ok = successful('renameat2')
rename_ok = successful('rename') + successful('renameat')
link_ok = successful('link') + successful('linkat')
clones = attempted_clone_lines()
clone_ok = sum(line.endswith('= 0') for line in clones)

if renameat2_ok:
    expected = (commits - 1, 1, 0)
    actual = (renameat2_ok, rename_ok, link_ok)
    mechanism = 'rename-exchange'
else:
    expected = (commits - 1, commits)
    actual = (link_ok, rename_ok)
    mechanism = 'hardlink-rename'
if actual != expected:
    raise SystemExit(
        f'{mechanism} publication mismatch: {actual} != {expected}\n{text}')

# Unsupported filesystems may pay one probe. Once EOPNOTSUPP/ENOSYS is known,
# ordinary commits must use the byte rewrite path without repeatedly probing.
if not clone_ok and len(clones) > 1:
    raise SystemExit(f'unsupported clone was probed {len(clones)} times')
if args.require_reflink and not clone_ok:
    raise SystemExit('reflink filesystem did not complete any FICLONERANGE clone')

print(f'{mechanism}: commits={commits} renameat2={renameat2_ok} '
      f'rename={rename_ok} link={link_ok} clone_attempts={len(clones)} clone_ok={clone_ok}')
