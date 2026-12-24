"""Validate trial coverage before reporting. No partial or tied result wins."""
from collections import Counter
import hashlib
import json
import math
from pathlib import Path
from statistics import median
import sys

import claw

MODES = ('read', 'parallel', 'history')
METRICS = ('elapsed_ms', 'peak_kib')


def summarize(path, names, arch=None):
    rows = [json.loads(line) for line in path.read_text().splitlines()]
    trials = range(1 if arch else 0, 4)
    expected = Counter((i, mode, name) for i in trials for mode in MODES for name in names)
    if arch:
        expected.update((i, 'boot', None) for i in trials)
    if Counter((r['trial'], r['mode'], r.get('name')) for r in rows) != expected:
        raise ValueError(f'{path}: incomplete, extra or duplicated measurements')
    for r in rows:
        if r.get('arch') != arch:
            raise ValueError('mixed architectures')
        if r['mode'] == 'boot':
            if not 0 < r['seconds'] <= 180 or not 0 < r['usable_kib'] <= 262144:
                raise ValueError('guest resources or boot')
            for name in ['observer', *names]:
                binary = path.parent / arch / 'bin' / name
                if hashlib.sha256(binary.read_bytes()).hexdigest() != r['sha256'][name]:
                    raise ValueError('guest binary mismatch')
            continue
        if any(not math.isfinite(r[k]) or r[k] <= 0 for k in METRICS):
            raise ValueError('invalid sample')
        if arch:
            procs = r['processes']
            if (len(procs) != (4 if r['mode'] == 'parallel' else 1)
                    or max(p[0] for p in procs) >= min(p[1] for p in procs)
                    or max(p[2] for p in procs) != r['peak_kib']
                    or (max(p[1] for p in procs)-min(p[0] for p in procs))/1e6 != r['elapsed_ms']):
                raise ValueError('invalid guest observation')
    values = {}
    wins = {}
    missing = sorted(set(claw.BIN)-set(names))
    for mode in MODES:
        for metric in METRICS:
            key = mode+'.'+metric
            v = values[key] = {name: median(r[metric] for r in rows if r['trial']
                and r['mode'] == mode and r['name'] == name) for name in names}
            wins[key] = None if missing else all(v['pangu'] < v[n] for n in claw.PINS)
    return dict(missing=missing, median=values, beats_both=wins, raw=rows)


def collect(base):
    report = json.loads(base.with_suffix('.json').read_text())
    for name, sample in report['samples'].items():
        if (sample['commit'] != claw.PINS.get(name)
                or any(len(sample[m]) != 9 for m in ('help','turn'))):
            raise ValueError('unexpected source version or repetitions')
    output = dict(cli=report, linux=summarize(base.with_suffix('.jsonl'), list(claw.BIN)))
    for arch in ('arm64', 'arm32'):
        guest = base.parent / (arch+'.guest')
        if guest.exists():
            names = list(claw.BIN)
            if arch == 'arm32':
                names.remove('nullclaw')
            output[arch] = summarize(guest, names, arch)
    output['all_metrics_pass'] = report['all_metrics_pass'] and all(
        key in output and all(output[key]['beats_both'].values())
        for key in ('linux','arm64','arm32'))
    return output


if __name__ == '__main__':
    print(json.dumps(collect(Path(sys.argv[1])), indent=2, allow_nan=False))
