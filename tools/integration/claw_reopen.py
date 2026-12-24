"""Compare CLI reopen on one immutable profile fixture, alternating order."""
from pathlib import Path
import hashlib
import json
import statistics
import subprocess
import sys
import tempfile

from claw import BASE, BIN

before = Path(sys.argv[1]).resolve()
after = BIN['pangu']
profile = BIN['pangu'].parents[2] / 'pangu_agent_profile'
with tempfile.TemporaryDirectory(dir=BASE) as tmp:
    wd = Path(tmp)
    subprocess.run([profile, 'jsonl', wd, '1', '64', '16', '64'], input=b'\n\n',
                   check=True, stdout=subprocess.PIPE)
    path = wd/'session-0'
    original = path.read_bytes()
    samples = {'before': [], 'after': []}
    reference = None
    for i in range(3):
        for key in list(samples)[::1 if i % 2 == 0 else -1]:
            binary = before if key == 'before' else after
            raw = subprocess.check_output([BASE/'observer', binary, 'open', path,
                                           '--agent-dir', wd/'agent'], cwd=wd, timeout=60)
            output, _, info = raw.rpartition(b'CLAW_OBSERVER ')
            start, end, peak = map(int, info.split())
            if reference is None:
                reference = output
            if not output or output != reference or path.read_bytes() != original:
                raise ValueError('history changed')
            samples[key].append(dict(elapsed_ms=(end-start)/1e6, peak_kib=peak))
    med = {k:{m:statistics.median(r[m] for r in rows) for m in rows[0]}
           for k,rows in samples.items()}
    ok = (med['after']['peak_kib'] <= .8*med['before']['peak_kib'] and
          med['after']['elapsed_ms'] <= 1.2*med['before']['elapsed_ms'])
    print(json.dumps(dict(bytes=len(original), samples=samples, medians=med, passed=ok,
                          sha256={p.name:hashlib.sha256(p.read_bytes()).hexdigest()
                                  for p in (before, after)}), indent=2))
    sys.exit(0 if ok else 1)
