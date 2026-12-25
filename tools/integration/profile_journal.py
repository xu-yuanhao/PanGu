"""Compare a frozen reference binary and the current journal at identical verified load, including reopen."""
import json
from pathlib import Path
from statistics import median
import re
import subprocess
import sqlite3
from contextlib import closing
import sys
import tempfile

from resource_sampling import sample

shape = (1, 64, 16, 64)
limits = {'payload': .10, 'wchar': .50, 'write_bytes': .50, 'work_ms': 1.20, 'peak_rss_kib': 1.20}


def framed_records(path):
    data = path.read_bytes()
    records = []
    pos = 0
    while pos < len(data):
        head = data[pos:pos + 40]
        if len(head) != 40 or not head.startswith(b'#PGJ3 ') or not head.endswith(b'\n'):
            raise ValueError('invalid frame header')
        fields = head[:-1].split(b' ')
        if len(fields) != 3:
            raise ValueError('invalid frame fields')
        length = int(fields[1], 16)
        payload = data[pos + 40:pos + 40 + length]
        tail = data[pos + 40 + length:pos + 50 + length]
        if len(payload) != length or tail != b'#PGCOMMIT\n':
            raise ValueError('invalid frame payload')
        records.append(payload)
        raw = pos + 50 + length
        pos = raw + ((512 - raw % 512) % 512)
    if pos != len(data):
        raise ValueError('trailing partial frame')
    return records


def probe(binary, name, *, baseline=False):
    """Measure serialized bytes before backend padding, outside timed samples."""
    exe = Path(binary).resolve().with_name('pangu_snapshot_probe')
    with tempfile.TemporaryDirectory(dir=exe.parent) as d:
        run = subprocess.run([exe, name, d, *map(str, shape)], input='\n\n',
                             text=True, capture_output=True, check=True)
        counters = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', run.stderr)}
        if counters['revisions'] != 2*shape[1]:
            raise ValueError('unexpected commit count')
        if not baseline and (counters['messages'] or counters['nodes'] != 2*shape[1]
                             or (name == 'jsonl' and counters['prefix_read_bytes'])):
            raise ValueError('unexpected journal encoding or history scan')
        return counters


def main(binary, baseline):
    results = {}
    for store in ('jsonl', 'sqlite'):
        values = {'v1': [], 'delta': []}
        counts = {'v1': probe(baseline, store, baseline=True), 'delta': probe(binary, store)}
        for i in range(3):
            for mode in (('delta', 'v1') if i % 2 else ('v1', 'delta')):
                exe = binary if mode == 'delta' else baseline
                with tempfile.TemporaryDirectory(dir=Path(binary).resolve().parent) as d:
                    row = sample([exe, store, d], shape, idle_seconds=.5, measure_io=True)
                    row['payload'] = counts[mode]['payload']
                    if store == 'jsonl':
                        if mode == 'delta':
                            lines = framed_records(Path(d) / 'session-0.journal')
                        else:
                            lines = (Path(d) / 'session-0').read_bytes().splitlines(keepends=True)
                        if len(lines) != 2*shape[1]+1:
                            raise ValueError('unexpected revisions')
                        if row['payload'] != sum(map(len, lines[1:])):
                            raise ValueError('incorrect payload')
                    elif mode == 'delta':
                        with closing(sqlite3.connect(Path(d) / 'session-0')) as db:
                            count, size = db.execute(
                                'SELECT count(*),sum(length(cast(record AS blob))) '
                                'FROM pangu_journal WHERE id>1').fetchone()
                            if count != 2*shape[1] or size != row['payload']:
                                raise ValueError('unexpected SQLite journal')
                    values[mode].append(row)
        ratios = {k: median(x[k] for x in values['delta']) /
                  median(x[k] for x in values['v1']) for k in limits}
        results[store] = dict(probe=counts, samples=values, ratios=ratios,
                              passed=all(ratios[k] <= limits[k] for k in limits))
    print(json.dumps(dict(shape=shape, limits=limits, results=results), indent=2))
    return int(not all(s['passed'] for s in results.values()))


if __name__ == '__main__':
    raise SystemExit(main(sys.argv[1], sys.argv[2]))
