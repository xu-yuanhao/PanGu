#!/usr/bin/env python3
"""Linux Core resource measurements with equivalent injected-model Pi workloads.

No provider/network/storage/UI claims. Every sample verifies final byte, message
and lifecycle-event totals before retaining measurements. Reports actual runtime
executables, source provenance and workload parameters.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
from resource_sampling import sample

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--native', type=Path, default=root / 'build/core-profile/pangu_core_profile')
parser.add_argument('--pi', type=Path, default=root / 'build/pi-full-diff')
parser.add_argument('--output', type=Path, default=root / 'build/core-profile/results.json')
parser.add_argument('--repeats', type=int, default=3)
parser.add_argument('--stream-chunks', type=int, action='append', default=[],
                    help='also measure a 1 MiB stream split into this many equal chunks')
parser.add_argument('--history-baseline', type=Path, help='compare metered pre-change Core with native')
parser.add_argument('--first-event', action='store_true',
                    help='separate probe including one extra flushed lifecycle event marker')
parser.add_argument('--idle-ms', type=int, default=200, choices=(200, 500))
parser.add_argument('--append-events', action='store_true',
                    help='run the native cumulative event provider with explicit text appends')
args = parser.parse_args()
os.environ.pop('PANGU_PROFILE_APPEND', None)
if args.append_events:
    if args.history_baseline:
        parser.error('history baseline requires the original cumulative provider')
    os.environ['PANGU_PROFILE_APPEND'] = '1'
if platform.system() != 'Linux' or not 1 <= args.repeats <= 20:
    parser.error('Linux /proc and 1..20 repeats are required')
if any(n < 1 or (1 << 20) % n for n in args.stream_chunks):
    parser.error('--stream-chunks must be a positive divisor of 1 MiB')
native, pi = args.native.resolve(), args.pi.resolve()
if args.history_baseline:
    if args.repeats < 3:
        parser.error('history comparison requires at least three repeats')
    hosts = {'base': args.history_baseline.resolve(), 'native': native}
    history = {}
    failures = []
    for turns in (1, 1000, 2000):
        shape = (1, turns, 16, 64)
        runs = {key: [] for key in hosts}
        for n in range(args.repeats):
            for key in list(hosts)[::(-1 if n % 2 else 1)]:
                runs[key].append(sample([str(hosts[key])], shape, core_counts=True))
        med = {key: {field: statistics.median(row[field] for row in rows)
                    for field in rows[0] if field != 'outcome'} for key, rows in runs.items()}
        history[turns] = dict(shape=shape, samples=runs, median=med)
        print(turns, med)
        if turns > 1:
            for field, ratio in [('work_ms', .5), ('allocations', .2), ('payload_copied', .2)]:
                if med['native'][field] > ratio * med['base'][field]:
                    failures.append((turns, field))
            peak = max(row['peak_heap'] for row in runs['native'])
            if peak >= med['base']['peak_heap'] or peak > 6 * 1024**2:
                failures.append((turns, 'peak_heap'))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(dict(platform=platform.platform(), history=history,
        binaries={k: hashlib.sha256(p.read_bytes()).hexdigest() for k,p in hosts.items()},
        failures=failures), indent=2) + '\n')
    if failures:
        raise SystemExit(f'History budget missed: {failures}')
    raise SystemExit(0)

manifest = json.loads((pi / 'source-sha256.json').read_text())
for name, expected in manifest.items():
    component, relative = name.split('/src/', 1)
    target = pi / ('agent' if component == 'agent' else f'{component}/src') / relative
    if hashlib.sha256(target.read_bytes()).hexdigest() != expected:
        raise RuntimeError(f'Copied Pi source changed: {name}')
node = subprocess.check_output(['which', 'node'], text=True).strip()


commands = {'pangu': [str(native)], 'pi': [node, str(root / 'tools/integration/profile-core.mjs'), str(pi)]}
scenes = {'small': (1, 1, 16, 256), 'stream_1mib': (1, 1, 256, 4096),
          'many_sessions': (128, 4, 16, 256)}
for turns in (1, 1000, 2000):
    scenes[f'history_{turns}'] = (1, turns, 16, 64)
for chunks in args.stream_chunks:
    if chunks != 256:  # The standard 1 MiB scene already uses 256 chunks.
        scenes[f'stream_1mib_{chunks}_chunks'] = (1, 1, chunks, (1 << 20) // chunks)
report = {'platform': platform.platform(), 'machine': platform.machine(),
          'node': subprocess.check_output([node, '--version'], text=True).strip(),
          'compiler': subprocess.check_output(['cc', '--version'], text=True).splitlines()[0],
          'native_sha256': hashlib.sha256(native.read_bytes()).hexdigest(),
          'native_bytes': native.stat().st_size,
          'pi_provenance': json.loads((pi / 'source-version.json').read_text()),
          'scope': 'Core only; no provider SDK/network, Agent storage, TUI, optional plugins or distribution-size comparison',
          'caveats': ['Sequential active sessions retained together; no concurrency claim.',
                      'Peak RSS is /proc VmHWM since exec, sampled with final state retained; idle RSS after instance creation.',
                      'Startup includes process/import/instance creation; native is CMake Release.',
                      'CPU includes startup/work/cleanup; idle ticks have kernel clock granularity.',
                      'Work duration includes final metrics; cleanup separately timed, no warmup excluded.',
                      'Pi TypeScript source entrypoints, not transpiled published distribution.',
                      'Native byte count is executable only, not an installation/dependency footprint.'],
          'append_events': args.append_events, 'commands': commands, 'results': {}}
for name, shape in scenes.items():
    result = {'shape': dict(zip(('instances', 'turns', 'chunks', 'chunk_bytes'), shape)), 'hosts': {}}
    for host, command in commands.items():
        samples = [sample(command, shape, first_event=args.first_event, idle_seconds=args.idle_ms / 1000) for _ in range(args.repeats)]
        result['hosts'][host] = {'samples': samples,
            'median': {key: statistics.median(s[key] for s in samples)
                       for key in samples[0] if key != 'outcome'}}
    report['results'][name] = result
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(json.dumps(report, indent=2) + '\n')
print(f'Verified resource measurements: {args.output}')
for name, result in report['results'].items():
    print(name, {host: {key: round(data['median'][key], 2)
                       for key in ('startup_ms', 'work_ms', 'peak_rss_kib', 'idle_rss_kib')}
                 for host, data in result['hosts'].items()})
