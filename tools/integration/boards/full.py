"""Run full-product measurements on disposable guest disks. No serial recording."""
import argparse
import http.server
import json
import os
from pathlib import Path
import re
import select
import subprocess
import tempfile
import threading
import time

from run import ARCH, command

ROOT = Path(__file__).resolve().parents[3]
CASES = ['tui', 'warm-tui', 'startup-cli', 'cli', 'stream-tui', 'live-cli', 'live-tui', 'memory', 'jsonl',
         'sqlite', 'long-cli', 'long-sql', 'long-tui', 'long-sql-tui']
PROMPT = 'C06 fixed input'


class Fixture(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        case = self.path.split('/')[1]
        assert self.path == f'/{case}/v1/chat/completions' and case in CASES
        assert self.headers.get('Authorization') == 'Bearer fixture'
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert request['model'] == 'deepseek-chat'
        last = request['messages'][-1]
        steps = self.server.steps.setdefault(case, [])
        reason = 'stop'
        if case.startswith('long-'):
            i = len(steps)
            assert last['role'] == 'user' and 'history' in str(last['content'])
            pieces = [f'r{i:03d}-{j:02d}-'+'x'*56 for j in range(16)]
            pieces[-1] = pieces[-1][:-6]+f'END{i:03d}'
            chunks = [{'content': part} for part in pieces]
            steps.append('turn')
        elif last['role'] == 'user':
            assert PROMPT in str(last['content'])
            assert 'read' in [t['function']['name'] for t in request['tools']]
            chunks = [{'tool_calls':[{'index':0, 'id':'fixture-read', 'type':'function',
                       'function':{'name':'read','arguments':'{"path":"fixture.txt"}'}}]}]
            reason = 'tool_calls'
            steps.append('request')
        else:
            assert last['role']=='tool' and last['tool_call_id']=='fixture-read'
            assert re.search('PANGU_[A-F0-9]{24}',str(last['content']))
            pieces = ([f'part-{i:03d} ' + 'x'*54 + '\n' for i in range(64)]
                      if case == 'stream-tui' else ['fixture ', 'streaming ', 'reply'])
            chunks = [{'content':s} for s in pieces]
            steps.append('result')
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for i,delta in enumerate(chunks):
            if case=='stream-tui' and i:
                time.sleep(.02)
            final = i==len(chunks)-1
            chunk = {'id':'fixture-response','object':'chat.completion.chunk',
                     'model':'deepseek-chat','created':1,
                     'choices':[{'index':0,'delta':{'role':'assistant',**delta},
                                 'finish_reason':reason if final else None}]}
            if final:
                chunk['usage']={'prompt_tokens':1,'completion_tokens':3,'total_tokens':4}
            self.wfile.write(('data: '+json.dumps(chunk)+'\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')


def credential():
    for row in (ROOT/'.private/deepseek.env').read_text().splitlines():
        if row.startswith('DEEPSEEK_API_KEY='):
            key = row.split('=',1)[1].strip().strip('"').strip("'")
            if re.fullmatch(r'[-A-Za-z0-9_.]{10,500}',key):
                return key.encode()
    raise ValueError('usable DeepSeek credential required')


def trial(arch, index, cases, server, startup_io=False, image=None):
    base = ROOT/'build/p1full'/arch
    server.steps = {}
    with tempfile.TemporaryDirectory(dir=base) as tmp:
        disk = Path(tmp)/'test.img'
        subprocess.run(['cp','--sparse=always',image if image is not None else base/'full.ext2',disk],check=True)
        start = time.monotonic()
        vm = subprocess.Popen(command(arch,256,disk),stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT)
        buf = bytearray()
        def send(data):
            vm.stdin.write(data+b'\n')
            vm.stdin.flush()

        def expect(pattern,seconds=180):
            end = time.monotonic()+seconds
            while True:
                m = re.search(pattern,bytes(buf),re.M)
                if m:
                    del buf[:m.end()]
                    return m
                timeout = end-time.monotonic()
                if timeout<=0 or not select.select([vm.stdout],[],[],timeout)[0]:
                    raise TimeoutError(pattern)
                block = os.read(vm.stdout.fileno(),8192)
                if not block:
                    raise EOFError(pattern)
                buf.extend(block)

        def record(row):
            print(json.dumps(dict(arch=arch,trial=index,**row)),flush=True)
        try:
            physical = int(expect(rb'Memory: \d+K/(\d+)K available')[1])
            expect(rb'login: ')
            send(b'root')
            expect(rb'^# ')
            boot = time.monotonic()-start
            send(b"uname -m; grep -E 'MemTotal|SwapTotal' /proc/meminfo")
            machine = expect(rb'^(armv7l|aarch64)\r?$')[1].decode()
            usable = int(expect(rb'^MemTotal:\s+(\d+)\s+kB')[1])
            swap = int(expect(rb'^SwapTotal:\s+(\d+)\s+kB')[1])
            assert physical==262144 and swap==0 and machine==ARCH[arch] and boot<=180
            record(dict(case='boot',machine=machine,seconds=round(boot,3),
                        physical_kib=physical,usable_kib=usable,swap_kib=swap))
            send(b'cd /root; /lib/ld-musl-*.so.1 --list /usr/bin/pangu; echo LIBCHECK-$?')
            libs = expect(rb'((?:[^\n]*\n)*)^LIBCHECK-(\d+)\r?$')
            assert libs[2]==b'0'
            names = re.findall(rb'=> (/\S+)',libs[1])
            record(dict(case='loader',files=[x.decode() for x in names]))
            send(b"curl --version | grep '^Protocols:'")
            expect(rb'^Protocols: [^\r\n]*\bhttps\b')
            send(b'sync && echo 3 >/proc/sys/vm/drop_caches && echo DROPPED')
            expect(rb'^DROPPED\r?$')
            failed = []
            for case in cases:
                extra = ' ' + arch if startup_io else ''
                send(f'measure {case} {server.server_port}{extra}; echo DONE-$?'.encode())
                if case.startswith('live'):
                    expect(rb'^KEY_READY\r?$')
                    send(credential())
                # Never persist output beyond the observer's structured counters.
                match = expect(rb'^(METRIC \{[^\r\n]+\}|FAIL [a-z0-9-]+ line=\d+ errno=\d+ bytes=\d+|DONE-\d+)\r?\n',900)
                if not match[1].startswith(b'METRIC '):
                    failed.append(case)
                    record(dict(case=case,failure=match[1].decode()))
                    if not match[1].startswith(b'DONE-'):
                        expect(rb'^DONE-\d+\r?$')
                    continue
                row = json.loads(match[1][7:])
                assert row['case']==case and expect(rb'^DONE-(\d+)\r?$')[1]==b'0'
                if case in ('cli','tui','warm-tui','stream-tui'):
                    assert server.steps[case]==['request','result']
                if case.startswith('long-'):
                    assert server.steps[case]==['turn']*64
                record(row)
            send(b'sync; reboot -f')
            assert vm.wait(timeout=30)==0
            if failed:
                raise RuntimeError(f"failed cases: {failed}")
        finally:
            if vm.poll() is None:
                vm.kill()
            vm.wait()


if __name__=='__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('arch',choices=ARCH)
    parser.add_argument('--cases',nargs='+',choices=CASES,default=CASES)
    parser.add_argument('--trials',type=int,default=3)
    parser.add_argument('--startup-io',action='store_true',
                        help='diagnostic only: sample disk counters before TUI readiness')
    parser.add_argument('--image', type=Path, help='copy a previous full.ext2 for paired trials')
    parser.add_argument('--first',type=int,default=1)
    parser.add_argument("--interactive", action="store_true",
                        help="boot a disposable full-product guest without injecting credentials")
    args = parser.parse_args()
    if args.startup_io and any(case not in ('tui','warm-tui') for case in args.cases):
        parser.error('--startup-io requires --cases tui warm-tui or a subset')
    if args.interactive:
        base = ROOT / "build/p1full" / args.arch
        with tempfile.TemporaryDirectory(dir=base) as tmp:
            disk = Path(tmp) / "guest.img"
            subprocess.run(["cp", "--sparse=always", args.image if args.image is not None else base / "full.ext2", disk], check=True)
            subprocess.run(command(args.arch, 256, disk), check=True)
        raise SystemExit(0)
    if not __debug__:
        parser.error("verification requires Python assertions")
    if args.first < 1 or args.trials < 1:
        parser.error("positive trial numbers required")
    with http.server.ThreadingHTTPServer(('127.0.0.1',0),Fixture) as httpd:
        threading.Thread(target=httpd.serve_forever,daemon=True).start()
        for number in range(args.first,args.first+args.trials):
            trial(args.arch,number,args.cases,httpd,args.startup_io,args.image)
        httpd.shutdown()
