"""Shared Linux /proc and handshake sampling for measured hosts."""
import json
import os
from pathlib import Path
import select
import subprocess
import time

def proc(pid):
    # stat fields after comm: state, ppid, ..., utime(field14), stime(field15).
    fields = Path(f'/proc/{pid}/stat').read_text().rsplit(')', 1)[1].split()
    ticks = int(fields[11]) + int(fields[12])
    status = Path(f'/proc/{pid}/status').read_text().splitlines()
    rss = int(next(line.split()[1] for line in status if line.startswith('VmRSS:')))
    high = int(next(line.split()[1] for line in status if line.startswith('VmHWM:')))
    return ticks, rss, high


def line(process, timeout=60):
    if not select.select([process.stdout], [], [], timeout)[0]:
        raise RuntimeError('Measurement host did not respond')
    data = process.stdout.readline()
    if not data:
        raise RuntimeError('Measurement host exited early')
    return json.loads(data)


def write_counters(pid):
    # wchar counts successful system-call bytes, not physical device traffic.
    values = dict(line.split(': ') for line in Path(f'/proc/{pid}/io').read_text().splitlines())
    return {key: int(values[key]) for key in ('wchar', 'write_bytes', 'syscw')}


def sample(command, shape, *, durable=False, core_counts=False, first_event=False, idle_seconds=.2, measure_io=False):
    started = time.perf_counter()
    env = os.environ.copy()
    env.pop('PANGU_PROFILE_FIRST', None)
    if first_event:
        env['PANGU_PROFILE_FIRST'] = '1'
    process = subprocess.Popen([*command, *map(str, shape)], stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0, env=env)
    try:
        assert line(process) == {'ready': True}
        ready = time.perf_counter()
        ticks, idle_rss, _ = proc(process.pid)
        time.sleep(idle_seconds)
        after_ticks, _, _ = proc(process.pid)
        idle_elapsed = time.perf_counter() - ready
        if measure_io:
            initial_io = write_counters(process.pid)
        work_started = time.perf_counter()
        process.stdin.write(b'\n')
        if first_event:
            if line(process) != {'first': True}:
                raise RuntimeError('Missing first lifecycle event')
            first_ms = (time.perf_counter()-work_started)*1000
        outcome = line(process)
        work_finished = time.perf_counter()
        _, retained_rss, high = proc(process.pid)
        if measure_io:
            final_io = write_counters(process.pid)
        process.stdin.write(b'\n')
        process.stdin.close()
        _, status, usage = os.wait4(process.pid, 0)
        process.returncode = os.waitstatus_to_exitcode(status)
        finished = time.perf_counter()
        errors = process.stderr.read().decode()
        if process.returncode:
            raise RuntimeError(f'Measurement host failed: {process.returncode}: {errors}')
        instances, turns, chunks, chunk_bytes = shape
        # Durable commits the user before entering Core, so its Core callback
        # sees no user message_start/message_end for the admitted submission.
        overhead = 5 if durable else 7
        expected = {'messages': instances * turns * 2,
                    'bytes': instances * turns * (7 + chunks * chunk_bytes),
                    'events': instances * turns * (chunks + overhead)}
        if outcome != expected:
            raise RuntimeError(f'Workload mismatch: {outcome} != {expected}')
        counts = json.loads(errors) if core_counts else {}
        if measure_io:
            counts.update({k: final_io[k]-v for k,v in initial_io.items()})
        if first_event:
            counts['first_event_ms'] = first_ms
        if core_counts and counts['live_heap']:
            raise RuntimeError(f'Core leaked allocations: {counts}')
        return {**counts, 'startup_ms': (ready-started)*1000,
                'work_ms': (work_finished-work_started)*1000,
                'cleanup_ms': (finished-work_finished)*1000,
                'peak_rss_kib': high, 'retained_rss_kib': retained_rss, 'idle_rss_kib': idle_rss,
                'idle_cpu_ms': (after_ticks-ticks)*1000/os.sysconf('SC_CLK_TCK'),
                'idle_sample_ms': idle_elapsed*1000,
                'process_cpu_ms': (usage.ru_utime+usage.ru_stime)*1000,
                'outcome': outcome}
    finally:
        if process.returncode is None:
            process.kill()
            process.wait()
        if not process.stdin.closed:
            process.stdin.close()
        process.stdout.close()
        process.stderr.close()


