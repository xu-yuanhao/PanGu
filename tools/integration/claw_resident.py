"""Linux diagnostic snapshots while the CLI waits for the local model.

Run separately from timing. Inspect only children of the synthetic CLI observer.
Sum PSS at a common instant, never sum independent process high water marks.
"""
from collections import Counter
import io
import json
import os
from pathlib import Path
import re
import threading
import sys

import claw
import claw_load


def children(pid):
    for task in Path(f'/proc/{pid}/task').iterdir():
        for child in (task/'children').read_text().split():
            yield int(child)


def snapshot(pid):
    proc = Path(f'/proc/{pid}')
    binary = (proc/'exe').resolve(strict=True)
    groups = Counter()
    totals = Counter()
    for line in (proc/'smaps').read_text().splitlines():
        if re.match(r'^[a-f0-9]+-', line):
            fields = line.split(None, 5)
            path = fields[5] if len(fields) == 6 else ''
            if path == str(binary):
                group = 'executable'
            elif path.startswith('/'):
                group = Path(path).name
            else:
                group = 'anon_or_special'
        elif line.startswith(('Pss:', 'Rss:', 'Private_Clean:', 'Private_Dirty:')):
            metric, size, _ = line.split()
            totals[metric[:-1]] += int(size)
            if metric == 'Rss:':
                groups[group] += int(size)
    # Avoid per-mapping KiB rounding for proportional shared pages.
    for line in (proc/'smaps_rollup').read_text().splitlines():
        if line.startswith('Pss:'):
            totals['Pss'] = int(line.split()[1])
    return dict(exe=binary.name, kib=totals, rss_groups=groups)


def tree(pid):
    yield snapshot(pid)
    for child in children(pid):
        yield from tree(child)


def instrument(handler, rows):
    original = handler.do_POST

    def capture(self):
        data = self.rfile.read(int(self.headers['Content-Length']))
        body = json.loads(data)
        observers = [p for p in children(os.getpid())
                     if Path(f'/proc/{p}/exe').resolve() == (claw.BASE/'observer').resolve()]
        observer, = observers
        root, = children(observer)
        procs = list(tree(root))
        loaded = []
        for message in body['messages']:
            if message['role'] == 'system':
                match = re.search(r'^- Tools loaded in this runtime: (.+)$',
                                  str(message['content']), re.M)
                if match:
                    loaded = match[1].rstrip('.').split(', ')
        rows.append(dict(prompt_tool_list=loaded, request_bytes=len(data), stream=body.get('stream', False),
                         tools=[t['function']['name'] for t in body.get('tools') or []],
                         system_bytes=sum(len(str(m['content']).encode())
                                          for m in body['messages'] if m['role']=='system'),
                         processes=procs, tree_pss_kib=sum(x['kib']['Pss'] for x in procs)))
        source = self.rfile
        try:
            self.rfile = io.BytesIO(data)
            original(self)
        finally:
            self.rfile = source

    handler.do_POST = capture


def main():
    rows = []
    instrument(claw.Endpoint, rows)
    instrument(claw_load.Handler, rows)
    names = list(claw.BIN)
    with claw.http.server.HTTPServer(('127.0.0.1', 0), claw.Endpoint) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        modes = ('history',) if '--history' in sys.argv else ('turn', 'read')
        for mode in modes:
            for trial in (range(1) if mode == 'history' else range(4)):
                j = trial % len(names)
                for name in names[j:]+names[:j]:
                    rows.clear()
                    if mode == 'turn':
                        claw.run(name, claw.STAGE/name, server, mode)
                    else:
                        claw_load.sample(name, mode)
                    if len(rows) != {'turn': 1, 'read': 2, 'history': 64}[mode]:
                        raise ValueError('missing model request')
                    if mode == 'history':
                        rows[:] = [rows[0], rows[-1]]
                    print(json.dumps(dict(name=name, mode=mode, trial=trial, requests=rows)),
                          flush=True)


if __name__ == '__main__':
    main()
