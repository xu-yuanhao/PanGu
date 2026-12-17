"""Exercise real provider selection against a local Cloudflare stand-in."""
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

workers = 'cloudflare-workers-ai'
gateway = 'cloudflare-ai-gateway'
model = '@cf/deepseek-ai/deepseek-v4-flash-0731'


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.seen.append((self.path, body['model'], self.headers))
        if self.path.endswith('/responses'):
            events = [dict(type='response.output_item.done', output_index=0,
                           item=dict(type='message', id='msg_cf', content=[dict(type='output_text',text='ok')])),
                      dict(type='response.completed', response=dict(status='completed',id='resp_cf'))]
        elif self.path.endswith('/messages'):
            events = [dict(type='message_start',message=dict(id='msg_cf',model=body['model'])),
                      dict(type='content_block_start',index=0,content_block=dict(type='text',text='ok')),
                      dict(type='content_block_stop',index=0),
                      dict(type='message_delta',delta=dict(stop_reason='end_turn')),
                      dict(type='message_stop')]
        else:
            events = [dict(choices=[dict(delta=dict(content='ok'),finish_reason='stop')])]
        data = ''.join('data: '+json.dumps(item)+'\n\n' for item in events).encode()
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.send_header('Content-Length',str(len(data)))
        self.end_headers()
        self.wfile.write(data)


with tempfile.TemporaryDirectory() as folder, http.server.HTTPServer(('127.0.0.1',0),Peer) as server:
    root = Path(folder)
    server.seen = []
    thread = threading.Thread(target=server.serve_forever,daemon=True)
    thread.start()
    env = {k:os.environ[k] for k in ('PATH','TEMP','TMP','SystemRoot') if k in os.environ}
    env.update(HOME=folder, USERPROFILE=folder, CLOUDFLARE_ACCOUNT_ID='ambient',
               CLOUDFLARE_GATEWAY_ID='ambient-gw', CLOUDFLARE_API_KEY='fixture-env')
    base = f'http://127.0.0.1:{server.server_port}'
    config = {workers:dict(baseUrl=base+'/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1'),
              gateway:dict(baseUrl=base+'/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/proxy')}
    (root/'models.json').write_text(json.dumps(dict(providers=config)))

    def run(n, provider, name, auth, variables, expected=None):
        before = len(server.seen)
        (root/'auth.json').write_text(json.dumps(auth))
        result = subprocess.run([sys.argv[1],'create',str(root/f'session-{n}'),'--cwd',folder,
                                 '--agent-dir',folder,'--no-tools','--model',provider,name,'--prompt','hello'],
                                env=variables,capture_output=True,timeout=8)
        assert b'fixture-' not in result.stdout + result.stderr
        if expected is None:
            assert result.returncode != 0 and len(server.seen)==before, n
            return
        assert result.returncode == 0 and len(server.seen)==before+1, n
        path, actual, headers = server.seen[-1]
        assert (path,actual)==(expected,name), (n,path,actual)
        assert not headers.get('x-api-key') and not headers.get('api-key')
        if provider==gateway:
            assert not headers.get('Authorization')
            assert headers.get_all('cf-aig-authorization')==['Bearer fixture-stored']
        else:
            assert headers.get_all('Authorization')==['Bearer fixture-env']
            assert not headers.get('cf-aig-authorization')

    try:
        run(1,workers,model,{},env,'/accounts/ambient/ai/v1/chat/completions')
        stored = {gateway:dict(type='api_key',key='fixture-stored',env=dict(CLOUDFLARE_ACCOUNT_ID='local'))}
        run(2,gateway,'gpt-4.1',stored,env,'/v1/local/ambient-gw/proxy/responses')
        stored[gateway]['env']['CLOUDFLARE_GATEWAY_ID']='stored-gw'
        run(3,gateway,'claude-fable-5',stored,env,'/v1/local/stored-gw/proxy/v1/messages')
        stored[gateway].pop('env')
        run(4,gateway,'workers-ai/'+model,stored,env,'/v1/ambient/ambient-gw/proxy/chat/completions')
        run(5,gateway,'gpt-4.1',stored,{k:v for k,v in env.items() if k!='CLOUDFLARE_GATEWAY_ID'})
        run(6,workers,model,{},dict(env,CLOUDFLARE_ACCOUNT_ID='../wrong'))
        run(7,workers,model,{},dict(env,CLOUDFLARE_API_KEY=''))
    finally:
        server.shutdown()
        thread.join()
