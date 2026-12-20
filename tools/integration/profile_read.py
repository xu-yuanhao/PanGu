"""Linux PTY comparison with an identical file, SSE model and verified reopen."""
import argparse
import hashlib
import platform
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import base64, re, os, json, pty, subprocess, sys, tempfile, termios, threading,time,statistics
from pathlib import Path
root=Path(__file__).resolve().parents[2]
sys.path[:0]=[str(root/'tests/tui'),str(root/'tools/integration')]
from session_pty import Terminal
from resource_sampling import proc
parser = argparse.ArgumentParser(description=__doc__)
for option in ('default-cli', 'code-cli', 'node', 'pi-cli', 'output'):
    parser.add_argument('--' + option, type=Path, required=True)
parser.add_argument('--repeats', type=int, default=6)
options = parser.parse_args()
if platform.system() != 'Linux' or options.repeats not in range(3, 31, 3):
    parser.error('Linux /proc and a multiple of three repeats (3..30) are required')
binaries = {name: getattr(options, name).resolve() for name in
            ('default_cli', 'code_cli', 'node', 'pi_cli')}
prompt='C06 fixed input'
answer='fixture streaming reply'
file_text='C06 deterministic file content'
requests=[]
class Handler(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_POST(self):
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
            requests.append('request')
            chunks=[{'tool_calls':[{'index':0,'id':'fixture-read','type':'function','function':{'name':name,'arguments':json.dumps(args)}}]}]
        else:
            assert last['role']=='tool' and last['tool_call_id']=='fixture-read' and file_text in str(last['content']), last
            requests.append('result')
            chunks=[{'content':text} for text in ('fixture ','streaming ','reply')]
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for i,delta in enumerate(chunks):
            final=i==len(chunks)-1
            chunk={'id':'fixture-response','object':'chat.completion.chunk','model':'deepseek-chat','created':1,
                   'choices':[{'index':0,'delta':{'role':'assistant',**delta},'finish_reason':('tool_calls' if len(chunks)==1 else 'stop') if final else None}]}
            if final: chunk['usage']={'prompt_tokens':1,'completion_tokens':3,'total_tokens':4}
            self.wfile.write(('data: '+json.dumps(chunk)+'\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')

def sample(host,url):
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
            entry=[binaries['code_cli' if host=='code' else 'default_cli']]
            names=['read','codemode'] if host=='code' else ['read']
            (agent/'settings.json').write_text(json.dumps({'defaultTools':names}))
            cmd=[*entry,'create',session,'--agent-dir',agent,'--cwd',wd,'--tui']
            ready=b'Current leaf:'
        t=Terminal.__new__(Terminal)
        t.master,t.slave=pty.openpty()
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
            start=time.perf_counter()
            t.send(prompt.encode()+b'\r')
            t.until(answer.encode())
            elapsed=(time.perf_counter()-start)*1000
            after_turn,_,peak=proc(t.proc.pid)
            if host=='pi':
                t.send(b'\x04')
                t.proc.wait(timeout=10)
                assert t.proc.returncode==0,t.proc.returncode
                assert termios.tcgetattr(t.slave)==t.saved
                html=wd/'record.html'
                subprocess.run([*entry,'--export',session,html],env=env,cwd=wd,capture_output=True,check=True,timeout=15)
                saved=base64.b64decode(re.search(r'<script[^>]*id="session-data"[^>]*>([^<]+)</script>',html.read_text())[1]).decode()
            else:
                t.close()
                saved=subprocess.check_output([*entry,'open',session,'--agent-dir',agent],env=env,cwd=wd,text=True,timeout=15)
            assert prompt in saved and answer in saved and file_text in saved,(host,saved[:200])
            scale=1000/os.sysconf('SC_CLK_TCK')
            return {'startup_ms':startup,'turn_ms':elapsed,'idle_rss_kib':rss,'peak_rss_kib':peak,
                    'idle_cpu_ms':(after_idle-ticks)*scale,'turn_cpu_ms':(after_turn-after_idle)*scale}
        finally:
            if t.proc is not None:
                t.dispose()
            else:
                os.close(t.master)
                os.close(t.slave)

with ThreadingHTTPServer(('127.0.0.1',0),Handler) as server:
    worker=threading.Thread(target=server.serve_forever,daemon=True)
    worker.start()
    url=f'http://127.0.0.1:{server.server_port}'
    results={host:[] for host in ('pangu','code','pi')}
    try:
        for i in range(options.repeats):
            order=list(results)
            for host in order[i%3:]+order[:i%3]:
                server.host=host
                row=sample(host,url)
                results[host].append(row)
                print(host,row,flush=True)
        assert requests==['request','result']*(3*options.repeats),requests
    finally:
        server.shutdown()
        worker.join()
    report={'samples':results,'median':{host:{k:statistics.median(x[k] for x in rows) for k in rows[0]} for host,rows in results.items()}}
    report['inputs'] = {k: {'path': str(p), 'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
                        for k, p in binaries.items()}
    report['scope'] = ('Local HTTP SSE, fresh JSONL sessions. Direct read on PanGu and Pi, '
                       'nested read on Code Mode. Startup markers are the leaf and Pi model label. '
                       'CPU uses process ticks. Idle window is 500 ms.')
    report['platform'] = platform.platform()
    options.output.parent.mkdir(parents=True, exist_ok=True)
    options.output.write_text(json.dumps(report,indent=2)+'\n')
    print(report['median'])
