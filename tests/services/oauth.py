"""Only synthetic secrets. No provider requests leave the loopback interface."""
import base64
from codex_fixture import decode_request
import http.server
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import parse_qs


claim = {'https://api.openai.com/auth':dict(chatgpt_account_id='account-fixture')}
codex = 'header.'+base64.urlsafe_b64encode(json.dumps(claim).encode()).decode().rstrip('=')+'.signature'


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.paths.append(self.path)
        assert self.headers['Copilot-Integration-Id']=='vscode-chat'
        assert self.headers['User-Agent']=='GitHubCopilotChat/0.35.0'
        if self.path.endswith('/models'):
            assert self.headers['X-GitHub-Api-Version']=='2026-06-01'
            if self.path=='/limited/models':
                self.send_error(429)
                return
            if self.path=='/business/models':
                assert self.headers['Authorization']=='Bearer tid=fixture;proxy-ep=proxy.business.githubcopilot.com'
            else:
                assert self.headers['Authorization']=='Bearer fixture-access'
            rows=[dict(id='gemini-3.8-flash',policy=dict(state='enabled')),
                  dict(id='denied',model_picker_enabled=True,policy=dict(state='disabled')),
                  dict(id='plain',model_picker_enabled=True,capabilities=dict(supports=dict(tool_calls=False)))]
            if self.path=='/picker/models':
                rows.append(dict(id='gpt-5.3-codex',model_picker_enabled=True))
            response=dict(data=rows)
        else:
            assert self.headers['Authorization']=='Bearer old +&/%'
            token='tid=fixture;proxy-ep=proxy.business.githubcopilot.com' if self.path=='/business' else 'fixture-access'
            response=dict(token=token,expires_at=int(time.time())+3600)
        self.send_response(200)
        self.send_header('Content-Type','application/json')
        self.end_headers()
        self.wfile.write(json.dumps(response).encode())

    def do_POST(self):
        raw = self.rfile.read(int(self.headers['Content-Length']))
        self.server.paths.append(self.path)
        if self.path == '/backend-api/codex/responses':
            body=json.loads(decode_request(self.headers,raw,sys.argv[3:]))
            assert self.headers['Authorization']=='Bearer '+codex
            assert self.headers['chatgpt-account-id']=='account-fixture'
            assert self.headers['originator']=='pangu' and self.headers['OpenAI-Beta']=='responses=experimental'
            assert body['instructions'] and body['instructions']!='You are a helpful assistant.'
            assert body['input'][0]['role']=='user' and body['store'] is False
            data=(b'data: {"type":"response.output_item.done","output_index":0,"item":{"type":"message",'
                  b'"id":"msg_ok","content":[{"type":"output_text","text":"ok"}]}}\n\n'
                  b'data: {"type":"response.done","response":{"id":"resp_ok","status":"completed"}}')
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path.startswith('/copilot/'):
            assert self.headers['Authorization']=='Bearer fixture-access'
            assert self.headers['X-Initiator']=='user' and 'Copilot-Vision-Request' not in self.headers
            assert self.headers['Openai-Intent']=='conversation-edits'
            assert self.headers['Editor-Version']=='vscode/1.107.0'
            assert self.headers['Editor-Plugin-Version']=='copilot-chat/0.35.0'
            if self.path.endswith('/responses'):
                events=[dict(type='response.output_item.done',output_index=0,
                             item=dict(id='msg_test',type='message',content=[dict(type='output_text',text='ok')])),
                        dict(type='response.completed',response=dict(id='resp_test',status='completed'))]
            else:
                assert self.path=='/copilot/chat/completions'
                events=[dict(choices=[dict(delta=dict(content='ok'),finish_reason='stop')])]
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
            self.end_headers()
            for event in events:
                self.wfile.write(('data: '+json.dumps(event)+'\n\n').encode())
            return
        if self.path == '/v1/messages':
            assert self.headers['Authorization'] == 'Bearer sk-ant-oat-fixture'
            assert self.headers.get('x-api-key') is None
            assert self.headers['anthropic-beta'] == 'oauth-2025-04-20'
            events = [dict(type='message_start',message=dict(id='id')),
                      dict(type='content_block_start',index=0,content_block=dict(type='text',text='ok')),
                      dict(type='content_block_stop',index=0),
                      dict(type='message_delta',delta=dict(stop_reason='end_turn')),
                      dict(type='message_stop')]
            data = ''.join('data: '+json.dumps(e)+'\n\n' for e in events).encode()
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
        else:
            if self.path == '/meta':
                assert self.headers['Authorization'] == 'Bearer old +&/%'
                assert self.headers['x-api-version'] == '1.0.0' and json.loads(raw) == {}
            else:
                assert self.headers.get('Authorization') is None
            if self.path == '/anthropic':
                params = json.loads(raw)
            elif self.path != '/meta':
                params = {k:v[0] for k,v in parse_qs(raw.decode()).items()}
            if self.path != '/meta':
                assert params['refresh_token'] == 'old +&/%' and params['client_id']
                assert params['grant_type'] == 'refresh_token'
            status = 200
            response = dict(access_token='new', refresh_token='rotated', expires_in=3600)
            if self.path == '/anthropic':
                response['access_token'] = 'sk-ant-oat-fixture'
            elif self.path == '/meta':
                response = dict(api_key='minted')
            elif self.path in ('/openai','/no-scope'):
                assert params['resource'] == 'https://api.openai.com/v1'
                assert params['client_id'] == 'client +&/%'
                response['scope'] = 'openid chatgpt.tokens.use.direct' if self.path == '/openai' else 'openid'
            elif self.path in ('/codex','/codex-invalid'):
                assert params['client_id']=='app_EMoamEEZ73f0CkXaXp7hrann' and 'resource' not in params
                response['access_token']=codex if self.path=='/codex' else 'header.e30.signature'
            elif self.path == '/xai':
                time.sleep(.3)
                del response['refresh_token']
                del response['expires_in']
            elif self.path == '/deny':
                status = 401
                response = dict(error='invalid_grant')
            elif self.path == '/malformed':
                del response['refresh_token']
            elif self.path == '/retry' and self.server.paths.count('/retry') == 1:
                status = 503
                response = dict(error='temporary')
            data = json.dumps(response).encode()
            self.send_response(status)
            self.send_header('Content-Type','application/json')
        self.send_header('Content-Length',str(len(data)))
        self.end_headers()
        self.wfile.write(data)


with tempfile.TemporaryDirectory() as tmp, http.server.HTTPServer(('127.0.0.1',0),Peer) as server:
    root = Path(tmp)
    auth = root / 'auth.json'
    env = {k:os.environ[k] for k in ('PATH','SystemRoot','TMP','TEMP') if k in os.environ}
    env.update(HOME=tmp, USERPROFILE=tmp, KIMI_CODING_API_KEY='never-fallback')
    server.paths = []
    base = f'http://127.0.0.1:{server.server_port}'
    thread = threading.Thread(target=server.serve_forever,daemon=True)
    thread.start()

    def initialize(name, seconds=60):
        entry = dict(type='oauth',access='old',refresh='old +&/%',accountId='preserved',
                     expires=int(time.time()+seconds)*1000)
        if name == 'openai':
            entry['clientId'] = 'client +&/%'
        auth.write_text(json.dumps({name:entry,'other':dict(type='api_key',key='unrelated')}))
        return auth.read_bytes()

    def run(name, endpoint, expected, workers=1):
        args = [sys.argv[1],tmp,name,base+endpoint,expected]
        processes = [subprocess.Popen(args,env=env) for _ in range(workers)]
        for p in processes:
            assert p.wait(timeout=16) == 0
        assert not (root/'auth.json.lock').exists()

    try:
        auth.write_text(json.dumps(dict(openai=dict(type='api_key',key='test'))))
        run('openai','/openai','classifier-guard')
        assert not server.paths
        before = initialize('xai',3600)
        run('xai','/xai','old')
        assert auth.read_bytes() == before and not server.paths
        before = initialize('xai')
        lock = root/'auth.json.lock'
        lock.mkdir()
        subprocess.run([sys.argv[1],tmp,'xai',base+'/xai','cancel'],env=env,check=True,timeout=4)
        assert lock.is_dir() and auth.read_bytes() == before and not server.paths
        lock.rmdir()
        run('xai','/xai','new',2)
        assert server.paths == ['/xai']
        doc = json.loads(auth.read_text())
        assert doc['xai']['refresh'] == 'old +&/%'
        assert doc['xai']['accountId'] == 'preserved' and doc['other']['key'] == 'unrelated'
        assert abs(doc['xai']['expires']/1000-time.time()-3300) < 10
        if os.name == 'posix':
            assert auth.stat().st_mode & 0o077 == 0
        before = initialize('kimi-coding',-60)
        for endpoint in ('/deny','/malformed'):
            run('kimi-coding',endpoint,'error')
            assert auth.read_bytes() == before and server.paths.count(endpoint) == 1
        run('kimi-coding','/retry','new')
        assert server.paths.count('/retry') == 2
        assert json.loads(auth.read_text())['kimi-coding']['refresh'] == 'rotated'
        initialize('meta')
        run('meta','/meta','minted')
        assert json.loads(auth.read_text())['meta']['refresh'] == 'old +&/%'
        before = initialize('openai')
        run('openai','/no-scope','error')
        assert auth.read_bytes() == before
        run('openai','/openai','new')
        saved = json.loads(auth.read_text())['openai']
        assert saved['clientId'] == 'client +&/%'
        assert saved['scopes'] == ['openid','chatgpt.tokens.use.direct']
        before=initialize('openai-codex',-60)
        run('openai-codex','/codex-invalid','error')
        assert auth.read_bytes()==before
        run('openai-codex','/codex',codex,2)
        saved=json.loads(auth.read_text())['openai-codex']
        assert saved['accountId']=='account-fixture' and saved['refresh']=='rotated'
        assert abs(saved['expires']/1000-time.time()-3600)<10 and server.paths.count('/codex')==1
        if len(sys.argv)>2:
            (root/'models.json').write_text(json.dumps(dict(providers={'openai-codex':dict(baseUrl=base+'/backend-api')})))
            result=subprocess.run([sys.argv[2],'create',str(root/'codex'),'--cwd',tmp,'--agent-dir',tmp,
                                   '--no-tools','--model','openai-codex','gpt-5.6-luna','--prompt','test'],
                                  capture_output=True,env=env,timeout=10)
            assert result.returncode==0 and server.paths[-1]=='/backend-api/codex/responses'
            assert codex.encode() not in result.stdout+result.stderr+(root/'codex').read_bytes()
        cp='github-copilot'
        before=initialize(cp,-60)
        run(cp,'/limited','error')
        assert auth.read_bytes()==before and server.paths.count('/limited/models')==1
        run(cp,'/business','tid=fixture;proxy-ep=proxy.business.githubcopilot.com')
        assert json.loads(auth.read_text())[cp]['availableModelIds']==[]
        for route, model, path in [('fallback','gemini-3.8-flash','chat/completions'),
                                   ('picker','gpt-5.3-codex','responses')]:
            initialize(cp,-60)
            run(cp,'/'+route,'fixture-access',2)
            assert server.paths.count('/'+route+'/models')==1
            stored=json.loads(auth.read_text())[cp]
            assert stored['availableModelIds']==[model] and stored['refresh']=='old +&/%'
            assert abs(stored['expires']/1000-time.time()-3300)<10
            if len(sys.argv)>2:
                (root/'models.json').write_text(json.dumps(dict(providers={cp:dict(baseUrl=base+'/copilot')})))
                for selected in [model,'claude-fable-5']:
                    count=len(server.paths)
                    result=subprocess.run([sys.argv[2],'create',str(root/(route+selected)),'--cwd',tmp,
                                           '--agent-dir',tmp,'--no-tools','--model',cp,selected,'--prompt','test'],
                                          capture_output=True,env=env,timeout=10)
                    assert b'fixture-access' not in result.stdout+result.stderr
                    if selected==model:
                        assert result.returncode==0 and server.paths[count:]==['/copilot/'+path]
                    else:
                        assert result.returncode!=0 and len(server.paths)==count
        if len(sys.argv)>2:
            auth.write_text('{}')
            result=subprocess.run([sys.argv[2],'create',str(root/'env-copilot'),'--cwd',tmp,
                                   '--agent-dir',tmp,'--no-tools','--model',cp,'gemini-3.8-flash',
                                   '--prompt','test'],capture_output=True,
                                  env=dict(env,COPILOT_GITHUB_TOKEN='fixture-access'),timeout=10)
            assert result.returncode==0 and server.paths[-1]=='/copilot/chat/completions'
        initialize('anthropic')
        run('anthropic','/anthropic','sk-ant-oat-fixture')
        saved = json.loads(auth.read_text())['anthropic']
        assert saved['refresh'] == 'rotated' and saved['access'] == 'sk-ant-oat-fixture'
        if len(sys.argv) > 2:
            (root/'models.json').write_text(json.dumps(dict(providers=dict(anthropic=dict(baseUrl=base)))))
            result = subprocess.run([sys.argv[2],'create',str(root/'session'),'--cwd',tmp,
                                     '--agent-dir',tmp,'--no-tools','--model','anthropic',
                                     'claude-haiku-4-5','--prompt','test'],capture_output=True,env=env,timeout=12)
            assert result.returncode == 0 and server.paths[-1] == '/v1/messages'
            assert b'sk-ant-oat-fixture' not in result.stdout+result.stderr+(root/'session').read_bytes()
    finally:
        server.shutdown()
        thread.join()
