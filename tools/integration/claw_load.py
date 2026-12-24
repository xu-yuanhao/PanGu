"""Local CLI workloads. Refuse to count missing tool results or truncated history."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
import signal
import select
import subprocess
import tempfile
import threading
import time
from pathlib import Path

import claw as c

READ = 'Use the file read tool to read fixture.txt and return its contents.'
CHATS = [f'History turn {i:03d}' for i in range(64)]


class Handler(c.Endpoint):
    def do_POST(self):
        state = self.server.state
        try:
            body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            if body.get('model') != c.MODEL or self.path != '/v1/chat/completions':
                raise ValueError('endpoint')
            chunks, reason = state.next(body['messages'])
        except Exception as exc:
            state.error = str(exc)
            self.send_error(400)
            return
        stream = body.get('stream', False)
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream' if stream else 'application/json')
        self.end_headers()
        if not stream and len(chunks) > 1:
            chunks = [{'content': ''.join(x['content'] for x in chunks)}]
        for i, chunk in enumerate(chunks):
            final = i == len(chunks)-1
            item = {'index': 0, 'finish_reason': reason if final else None,
                    'delta' if stream else 'message': {'role':'assistant', **chunk}}
            msg = dict(id='chatcmpl-1', model=c.MODEL, created=1, choices=[item],
                       object='chat.completion.chunk' if stream else 'chat.completion')
            if final:
                msg['usage'] = dict(prompt_tokens=10, completion_tokens=4, total_tokens=14)
            text = json.dumps(msg)
            self.wfile.write(('data: '+text+'\n\n' if stream else text).encode())
        if stream:
            self.wfile.write(b'data: [DONE]\n\n')


class Work:
    def __init__(self, name, mode):
        self.name = name
        self.mode = mode
        self.proof = 'FILE_' + os.urandom(12).hex()
        self.answers = []
        self.calls = 0
        self.error = None

    def next(self, messages):
        if self.error:
            raise ValueError(self.error)
        index = self.calls
        self.calls += 1
        last = str(messages[-1]['content'])
        if self.mode == 'history':
            if index >= 64 or CHATS[index] not in last:
                raise ValueError(f'prompt mismatch {index}')
            history = ''.join(str(m['content']) for m in messages if m['role']=='assistant')
            pos = 0
            for k, reply in enumerate(self.answers):
                found = history.find(reply, pos)
                if found < 0:
                    raise ValueError(f'missing reply {k} at {index}')
                pos = found+len(reply)
            chunks = [{'content':f'r{index:03d}-{j:02d}-'+'x'*56} for j in range(16)]
            self.answers.append(''.join(x['content'] for x in chunks))
            return chunks, 'stop'
        if index == 0 and READ in last and self.proof not in str(messages):
            tool = 'read' if self.name == 'pangu' else 'file_read'
            args = {'path':'fixture.txt'}
            if self.name == 'nullclaw':
                text = json.dumps(dict(name=tool, arguments=args))
                return [{'content':'<tool_call>'+text+'</tool_call>'}], 'stop'
            call = dict(index=0, id='fixture', type='function',
                        function=dict(name=tool, arguments=json.dumps(args)))
            return [{'tool_calls':[call]}], 'tool_calls'
        if index != 1 or self.proof not in last:
            raise ValueError(f'tool proof missing {index}: {last[-155:]}')
        self.answers.append(self.proof)
        return [{'content':self.proof}], 'stop'


def prepare(name, wd, url, state):
    env, args = c.setup(name, wd, url)
    stdin = b''
    if name == 'zeroclaw':
        cfg = wd/'.zeroclaw/config.toml'
        cfg.write_text(cfg.read_text().replace('model =', 'native_tools = true\nmodel ='))
    if state.mode == 'history':
        # Default 50-turn limits cannot retain the required 64 replies.
        if name == 'nullclaw':
            cfg = wd/'.nullclaw/config.json'
            obj = json.loads(cfg.read_text())
            obj['agent'] = dict(max_history_messages=256, token_limit=131072)
            cfg.write_text(json.dumps(obj))
        if name == 'zeroclaw':
            cfg.write_text(cfg.read_text().replace('native_tools = true',
                'context_window = 131072\nnative_tools = true').replace('[agents.local]',
                '[runtime_profiles.history]\nmax_history_messages = 256\n[agents.local]\nruntime_profile = "history"'))
        args = args[:-2]
        if name == 'pangu':
            for prompt in CHATS:
                args += ['--prompt', prompt]
        else:
            stdin = ('\n'.join(CHATS)+'\n').encode()
    else:
        args[-1] = READ
        if name == 'nullclaw':
            args += ['--workspace', str(wd)]
        folder = wd/'.zeroclaw/agents/local/workspace' if name == 'zeroclaw' else wd
        folder.mkdir(parents=True, exist_ok=True)
        (folder/'fixture.txt').write_text(state.proof+'\n')
    return env, args, stdin


def execute(name, mode, barrier=None):
    with tempfile.TemporaryDirectory(dir=c.BASE) as tmp, c.http.server.HTTPServer(
            ('127.0.0.1',0), Handler) as server:
        wd = Path(tmp)
        state = server.state = Work(name, mode)
        threading.Thread(target=server.serve_forever, args=(.01,), daemon=True).start()
        env, args, stdin = prepare(name, wd, f'http://127.0.0.1:{server.server_port}/v1', state)
        if barrier:
            barrier.wait(15)
        with subprocess.Popen([c.BASE/'observer', c.STAGE/name, *args], env=env, cwd=wd,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, start_new_session=True) as child:
            try:
                if not stdin:
                    output = child.communicate(timeout=180)[0]
                else:
                    output = bytearray()
                    deadline = time.monotonic()+600
                    for i, line in enumerate(stdin.splitlines(keepends=True)):
                        child.stdin.write(line)
                        child.stdin.flush()
                        offset = len(output)
                        while True:
                            if state.error:
                                raise ValueError(state.error)
                            if not select.select([child.stdout], [], [], 10)[0]:
                                raise ValueError((i, state.calls, output[-150:]))
                            part = os.read(child.stdout.fileno(), 65536)
                            if not part or time.monotonic() > deadline:
                                raise ValueError((i,state.calls,output[-150:]))
                            output.extend(part)
                            if len(state.answers) > i and state.answers[i].encode() in output[offset:]:
                                break
                    output.extend(child.communicate(timeout=15)[0])
            except BaseException:
                os.killpg(child.pid, signal.SIGKILL)
                child.communicate()
                raise
            finally:
                server.shutdown()
        text, _, info = output.decode(errors='replace').rpartition('CLAW_OBSERVER ')
        if state.error or child.returncode or state.calls != (64 if mode=='history' else 2):
            raise ValueError((state.error,state.calls,child.returncode,text[-240:]))
        pos = 0
        for reply in state.answers:
            at = text.find(reply,pos)
            if at < 0:
                raise ValueError(('output mismatch',pos,text[-125:]))
            pos = at+len(reply)
        start,end,rss = map(int,info.split())
        return dict(start=start,end=end,peak_kib=rss)


def sample(name, mode):
    if mode == 'parallel':
        barrier = threading.Barrier(4)
        with ThreadPoolExecutor(4) as pool:
            rows = list(pool.map(lambda _:execute(name,'read',barrier),range(4)))
        if max(r['start'] for r in rows) >= min(r['end'] for r in rows):
            raise ValueError('not four overlapping processes')
    else:
        rows = [execute(name,mode)]
    return dict(elapsed_ms=(max(x['end'] for x in rows)-min(x['start'] for x in rows))/1e6,
                peak_kib=max(x['peak_kib'] for x in rows))


if __name__ == '__main__':
    names = list(c.BIN)
    for mode in ('read','parallel','history'):
        for trial in range(4):
            j = trial % 3
            for name in names[j:]+names[:j]:
                print(json.dumps(dict(name=name, mode=mode, trial=trial,
                                      **sample(name, mode))), flush=True)
