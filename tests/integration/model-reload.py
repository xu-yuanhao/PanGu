"""Verify that the real TUI reload reaches the HTTP model request."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os, json, pty, subprocess, sys, tempfile, termios, threading
from pathlib import Path
root=Path(__file__).resolve().parents[2]
sys.path.insert(0, str(root/'tests/tui'))
from session_pty import Terminal
turns = (
    ('model-before', 'first model prompt', 'fixture reply before reload'),
    ('model-after', 'second model prompt', 'fixture reply after reload'),
    ('model-after', 'rollback model prompt', 'fixture reply after rollback'),
    ('model-after', 'cancel model prompt', 'fixture cancellable partial'),
    ('model-after', 'resume model prompt', 'fixture reply after cancellation'),
)
responses = {prompt: (model, answer) for model, prompt, answer in turns}
requests=[]
resume = threading.Event()
class Handler(BaseHTTPRequestHandler):
    def log_message(self,*args): pass
    def do_POST(self):
        req=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert self.path=='/v1/chat/completions',self.path
        prompt = req['messages'][-1]['content']
        if isinstance(prompt, list):
            assert len(prompt) == 1 and prompt[0]['type'] == 'text', prompt
            prompt = prompt[0]['text']
        model, answer = responses[prompt]
        assert req['model'] == model, req['model']
        requests.append((model, prompt))
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        if prompt == 'cancel model prompt':
            chunk = {'id': 'fixture-cancel', 'model': model,
                     'choices': [{'index': 0, 'delta': {'content': answer}, 'finish_reason': None}]}
            self.wfile.write(('data: ' + json.dumps(chunk) + '\n\n').encode())
            self.wfile.flush()
            # Keep the SSE response incomplete until a subsequent request arrives.
            resume.wait(10)
            return
        if prompt == 'resume model prompt':
            resume.set()
            assert turns[3][2] not in json.dumps(req['messages'])
            assert any(turns[3][1] in json.dumps(m) for m in req['messages'] if m['role'] == 'user')
        for i, text in enumerate((answer[:8], answer[8:16], answer[16:])):
            chunk={'id':'fixture-response','object':'chat.completion.chunk','model':req['model'],'created':1,
                   'choices':[{'index':0,'delta':{'role':'assistant','content':text},'finish_reason':'stop' if i==2 else None}]}
            if i==2: chunk['usage']={'prompt_tokens':1,'completion_tokens':3,'total_tokens':4}
            self.wfile.write(('data: '+json.dumps(chunk)+'\n\n').encode())
            self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')

def exercise(cli, url, storage):
    with tempfile.TemporaryDirectory() as d:
        wd=Path(d)
        session=wd/'record.jsonl'
        agent=wd/'agent'
        agent.mkdir()
        env = dict(os.environ, TERM='xterm-256color', DEEPSEEK_API_KEY='fixture-key',
                   PANGU_DEEPSEEK_ENDPOINT=url+'/v1/chat/completions')
        env.pop('PANGU_MODEL', None)
        settings=agent/'settings.json'
        def select(model):
            settings.write_text(json.dumps({'defaultProvider':'deepseek','defaultModel':model}))
        select('model-before')
        cmd=[cli,'create',session,*storage,'--agent-dir',agent,'--no-tools','--tui']
        ready=b'Current leaf:'
        t=Terminal.__new__(Terminal)
        t.master,t.slave=pty.openpty()
        t.saved=termios.tcgetattr(t.slave)
        t.output,t.cursor=bytearray(),0
        try:
            t.proc=subprocess.Popen(cmd,stdin=t.slave,stdout=t.slave,stderr=t.slave,cwd=wd,env=env)
            t.until(ready)
            for index, (model, prompt, answer) in enumerate(turns):
                if index == 1:
                    select(model)
                    t.send(b'/reload\r')
                    t.until(b'Resources reloaded; next input uses refreshed')
                elif index == 2:
                    settings.write_text('{"defaultModel":')
                    t.send(b'/reload\r')
                    t.until(b'Resource reload failed; previous snapshot retained')
                t.send(prompt.encode() + b'\r')
                t.until(answer.encode())
                if prompt == 'cancel model prompt':
                    t.send(b'\x03')
                    t.until(b'[cancelled]')
                else:
                    t.until(b'Tokens:')
            t.close()
            select('model-after')  # The disk configuration is read again at reopen.
            saved = subprocess.check_output(
                [cli, 'open', session, *storage, '--agent-dir', agent],
                env=env, cwd=wd, text=True, timeout=15)
            lines = [line for line in saved.splitlines()
                     if line.startswith(('user: ', 'assistant: '))]
            expected = []
            for _, prompt, answer in turns:
                suffix = '[cancelled]' if prompt == 'cancel model prompt' else ''
                expected.extend((f'user: {prompt}', f'assistant: {answer}{suffix}'))
            assert lines == expected, lines
        finally:
            t.dispose()

with ThreadingHTTPServer(('127.0.0.1',0),Handler) as server:
    worker=threading.Thread(target=server.serve_forever,daemon=True)
    worker.start()
    url=f'http://127.0.0.1:{server.server_port}'
    try:
        cli = Path(sys.argv[1]).resolve()
        for storage in ((), ('--sqlite',)):
            requests.clear()
            resume.clear()
            exercise(cli, url, storage)
            assert requests == [(model, prompt) for model, prompt, _ in turns], requests
        print('CLI TUI model switch, rollback, HTTP cancellation and reopen passed for JSONL/SQLite')
    finally:
        resume.set()
        server.shutdown()
        worker.join()
