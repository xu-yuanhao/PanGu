"""Linux PTY or headless comparison with the same file, SSE model and verified reopen."""
import argparse
import hashlib
import platform
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from concurrent.futures import ThreadPoolExecutor
import select
import base64, re, os, json, pty, subprocess, sys, tempfile, termios, threading,time,statistics
from pathlib import Path
root=Path(__file__).resolve().parents[2]
sys.path[:0]=[str(root/'tests/tui'),str(root/'tools/integration')]
from session_pty import Terminal
from resource_sampling import proc
parser = argparse.ArgumentParser(description=__doc__)
comparison = parser.add_mutually_exclusive_group(required=True)
comparison.add_argument('--code-cli', type=Path)
comparison.add_argument('--baseline-cli', type=Path)
parser.add_argument('--long-pty', action='store_true')
parser.add_argument('--headless', action='store_true')
parser.add_argument('--sample-exec-rss', action='store_true',
                    help='Headless diagnostic only. Sample post-exec VmHWM separately from wait4.')
parser.add_argument('--parallel', type=int, choices=(1,4), default=1)
for option in ('default-cli', 'node', 'pi-cli', 'output'):
    parser.add_argument('--' + option, type=Path, required=True)
parser.add_argument('--repeats', type=int, default=6)
options = parser.parse_args()
if platform.system() != 'Linux' or options.repeats not in range(3, 31, 3):
    parser.error('Linux /proc and a multiple of three repeats (3..30) are required')
if options.sample_exec_rss and not options.headless:
    parser.error('--sample-exec-rss requires --headless')
if options.headless and options.long_pty:
    parser.error('long PTY workload needs an interactive terminal')
if options.parallel != 1 and not options.headless:
    parser.error('parallel runs require headless mode')
other = 'baseline' if options.baseline_cli else 'code'
binaries = {name: getattr(options, name).resolve() for name in
            ('default_cli', other+'_cli', 'node', 'pi_cli')}
prompt='C06 fixed input'
pieces = [f'part-{i:03d} ' + 'x'*54 + '\n' for i in range(64)] if options.long_pty else ['fixture ', 'streaming ', 'reply']
answer=''.join(pieces)
file_text='C06 deterministic file content'

class Handler(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_POST(self):
        self.server.timestamps.append(time.perf_counter())
        req=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert self.path=='/v1/chat/completions',self.path
        assert req['model']=='deepseek-chat',req['model']
        last=req['messages'][-1]
        if last['role']=='user':
            assert last['content'] in (prompt,[{'type':'text','text':prompt}]),last
            names={t['function']['name'] for t in req['tools']}
            assert 'read' in names
            assert ('codemode' in names)==(self.server.host=='code'), names
            name='codemode' if self.server.host=='code' else 'read'
            args={'code':"text(await tools.read({path:'fixture.txt'}))"} if name=='codemode' else {'path':'fixture.txt'}
            self.server.steps.append('request')
            chunks=[{'tool_calls':[{'index':0,'id':'fixture-read','type':'function','function':{'name':name,'arguments':json.dumps(args)}}]}]
        else:
            assert last['role']=='tool' and last['tool_call_id']=='fixture-read' and file_text in str(last['content']), last
            self.server.steps.append('result')
            chunks=[{'content':text} for text in pieces]
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for i,delta in enumerate(chunks):
            if options.long_pty and i:
                time.sleep(.02)
            final=i==len(chunks)-1
            chunk={'id':'fixture-response','object':'chat.completion.chunk','model':'deepseek-chat','created':1,
                   'choices':[{'index':0,'delta':{'role':'assistant',**delta},'finish_reason':('tool_calls' if len(chunks)==1 else 'stop') if final else None}]}
            if final: chunk['usage']={'prompt_tokens':1,'completion_tokens':3,'total_tokens':4}
            self.wfile.write(('data: '+json.dumps(chunk)+'\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')

def reopen(host,entry,session,wd,agent,env):
    if host=='pi':
        html=wd/'record.html'
        subprocess.run([*entry,'--export',session,html],env=env,cwd=wd,capture_output=True,check=True,timeout=15)
        saved=base64.b64decode(re.search(r'<script[^>]*id="session-data"[^>]*>([^<]+)</script>',html.read_text())[1]).decode()
    else:
        saved=subprocess.check_output([*entry,'open',session,'--agent-dir',agent],env=env,cwd=wd,text=True,timeout=15)
    return saved

def single(host):
    with ThreadingHTTPServer(('127.0.0.1',0),Handler) as server:
        server.steps, server.timestamps, server.host = [], [], host
        worker=threading.Thread(target=server.serve_forever,args=(.01,),daemon=True)
        worker.start()
        try:
            row=sample(host,f'http://127.0.0.1:{server.server_port}',server)
            if server.steps != ['request','result']:
                raise RuntimeError(server.steps)
            return row
        finally:
            server.shutdown()
            worker.join()

def sample(host,url,server):
    with tempfile.TemporaryDirectory() as d:
        wd=Path(d)
        session=wd/'record.jsonl'
        agent=wd/'agent'
        agent.mkdir()
        (wd/'fixture.txt').write_text(file_text+'\n')
        env={**os.environ,'HOME':str(wd),'TERM':'xterm-256color','PI_CODING_AGENT_DIR':str(agent),'PI_OFFLINE':'1',
             'PI_SKIP_VERSION_CHECK':'1','DEEPSEEK_API_KEY':'fixture-key','PANGU_DEEPSEEK_ENDPOINT':url+'/v1/chat/completions'}
        env.pop('PANGU_MODEL', None)
        if host=='pi':
            (agent/'models.json').write_text(json.dumps({'providers':{'fixture':{'baseUrl':url+'/v1','api':'openai-completions','apiKey':'fixture-key','models':[{'id':'deepseek-chat'}]}}}))
            entry=[binaries['node'], binaries['pi_cli']]
            cmd=[*entry,'--session',session,'--provider','fixture','--model','deepseek-chat','--tools','read','--no-extensions','--no-mcp','--no-skills','--no-context-files']
            ready=b'deepseek-chat'
        else:
            entry=[binaries[other+'_cli' if host==other else 'default_cli']]
            names=['read','codemode'] if host=='code' else ['read']
            (agent/'settings.json').write_text(json.dumps({'defaultTools':names}))
            cmd=[*entry,'create',session,'--agent-dir',agent,'--cwd',wd,'--tui']
            ready=b'Current leaf:'
        if options.headless:
            if host=='pi':
                cmd += ['--print',prompt]
            else:
                cmd = cmd[:-1]+['--prompt',prompt]
            begin=time.perf_counter()
            with tempfile.TemporaryFile() as capture, subprocess.Popen(cmd,stdin=subprocess.DEVNULL,stdout=capture,
                                  stderr=subprocess.STDOUT,cwd=wd,env=env) as child:
                try:
                    fd=os.pidfd_open(child.pid)
                    try:
                        memory = {}
                        if options.sample_exec_rss:
                            # Popen returns after exec. wait4 can retain the Python
                            # launcher's pre-exec RSS, so keep both measurements.
                            high = 0
                            status_path = Path(f'/proc/{child.pid}/status')
                            deadline = time.monotonic() + 30
                            while True:
                                fields = status_path.read_text().splitlines()
                                for line in fields:
                                    if line.startswith('VmHWM:'):
                                        high = max(high, int(line.split()[1]))
                                        break
                                if select.select([fd], [], [], .001)[0]:
                                    break
                                if time.monotonic() >= deadline:
                                    raise TimeoutError(host)
                            if not high:
                                raise RuntimeError('No post-exec memory sample')
                            memory['post_exec_hwm_kib'] = high
                        elif not select.select([fd],[],[],30)[0]:
                            raise TimeoutError(host)
                    finally:
                        os.close(fd)
                    _,status,usage=os.wait4(child.pid,0)
                    child.returncode=os.waitstatus_to_exitcode(status)
                    elapsed=(time.perf_counter()-begin)*1000
                    capture.seek(0)
                    output=capture.read()
                    if child.returncode or answer.encode() not in output:
                        raise RuntimeError((host,child.returncode,output[-300:]))
                finally:
                    if child.returncode is None:
                        child.kill()
            saved=reopen(host,entry,session,wd,agent,env)
            assert prompt in saved and answer in saved and file_text in saved
            return dict(**memory, first_request_ms=(server.timestamps[0]-begin)*1000,
                        process_ms=elapsed,peak_rss_kib=usage.ru_maxrss,
                        cpu_ms=1000*(usage.ru_utime+usage.ru_stime))
        t=Terminal.__new__(Terminal)
        t.master,t.slave=pty.openpty()
        if options.long_pty:
            termios.tcsetwinsize(t.slave,(32,100))
        t.saved=termios.tcgetattr(t.slave)
        t.output,t.cursor=bytearray(),0
        t.proc=None
        try:
            begin=time.perf_counter()
            t.proc=subprocess.Popen(cmd,stdin=t.slave,stdout=t.slave,stderr=t.slave,cwd=wd,env=env)
            t.until(ready)
            startup=(time.perf_counter()-begin)*1000
            ticks,rss,_=proc(t.proc.pid)
            time.sleep(.5)
            after_idle,_,_=proc(t.proc.pid)
            if options.long_pty:
                key_start=time.perf_counter()
                t.send(prompt.encode())
                t.until(prompt.encode())
                echo_ms=(time.perf_counter()-key_start)*1000
            start=time.perf_counter()
            t.send(b'\r' if options.long_pty else prompt.encode()+b'\r')
            extra={}
            if options.long_pty:
                t.until(b'part-000')
                extra['first_chunk_ms']=(time.perf_counter()-start)*1000
                t.until(b'part-063')
                extra['echo_ms']=echo_ms
                extra['output_bytes']=len(t.output)
            else:
                t.until(answer.encode())
            elapsed=(time.perf_counter()-start)*1000
            after_turn,_,peak=proc(t.proc.pid)
            if host=='pi':
                t.send(b'\x04')
                t.proc.wait(timeout=10)
                assert t.proc.returncode==0,t.proc.returncode
                assert termios.tcgetattr(t.slave)==t.saved
            else:
                t.close()
            saved=reopen(host,entry,session,wd,agent,env)
            expected = answer.rstrip('\n')
            if host=='pi':
                expected = json.dumps(expected)[1:-1]
            assert prompt in saved and expected in saved and file_text in saved,(host,saved[:200])
            scale=1000/os.sysconf('SC_CLK_TCK')
            return {**extra,'first_request_ms':(server.timestamps[0]-start)*1000,'startup_ms':startup,'turn_ms':elapsed,'idle_rss_kib':rss,'peak_rss_kib':peak,
                    'idle_cpu_ms':(after_idle-ticks)*scale,'turn_cpu_ms':(after_turn-after_idle)*scale}
        finally:
            if t.proc is not None:
                t.dispose()
            else:
                os.close(t.master)
                os.close(t.slave)

with ThreadPoolExecutor(max_workers=options.parallel) as pool:
    results={host:[] for host in ('pangu',other,'pi')}
    for i in range(options.repeats):
        order=list(results)
        for host in order[i%3:]+order[:i%3]:
            begin=time.perf_counter()
            rows=list(pool.map(single,[host]*options.parallel))
            wall=(time.perf_counter()-begin)*1000
            for row in rows:
                row['batch_with_reopen_ms']=wall
                results[host].append(row)
            print(host,rows,flush=True)
    report={'samples':results,'median':{host:{k:statistics.median(x[k] for x in rows) for k in rows[0]} for host,rows in results.items()}}
    report['inputs'] = {k: {'path': str(p), 'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
                        for k, p in binaries.items()}
    report['scope'] = ('Local HTTP SSE, fresh JSONL sessions. Direct read on PanGu and Pi, '
                       'Code Mode when selected nests the read. Startup markers are the leaf and Pi model label. '
                       'CPU uses process ticks. Idle window is 500 ms.')
    if options.long_pty:
        report['scope'] += ' 100x32 PTY, 64 x 64 B at 20 ms intervals. Output bytes through last marker, including startup.'
    report.update(long_pty=options.long_pty, headless=options.headless, parallel=options.parallel)
    if options.headless:
        report['scope']='Fresh JSONL, same local SSE read, process launch to exit. Batch includes verified reopen. Peak RSS from wait4.'
    if options.sample_exec_rss:
        report['scope'] += ' Diagnostic only. Post-exec VmHWM polled at 1 ms may miss the final instant. Timing includes sampling.'
    report['platform'] = platform.platform()
    options.output.parent.mkdir(parents=True, exist_ok=True)
    options.output.write_text(json.dumps(report,indent=2)+'\n')
    print(report['median'])
