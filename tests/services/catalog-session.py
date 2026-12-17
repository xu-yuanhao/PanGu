"""Offline end-to-end provider selection. Only synthetic credentials."""
import http.server
from bedrock_fixture import frame
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        if self.path == '/auth/v1/oauth/token':
            assert body==dict(grant_type="urn:ietf:params:oauth:grant-type:jwt-bearer",
                assertion="projected-fixture",federation_rule_id="rule",organization_id="org",
                workspace_id="default",service_account_id="service")
            assert not self.headers.get("Authorization") and not self.headers.get("x-api-key")
            assert self.headers["anthropic-beta"]=="oauth-2025-04-20,oidc-federation-2026-04-01"
            self.server.exchanges+=1
            self.send_response(403 if self.server.deny else 200)
            self.send_header("Content-Type","application/json")
            self.end_headers()
            self.wfile.write(json.dumps(dict(access_token="federated-fixture",
                                            expires_in=self.server.ttl)).encode())
            return
        if self.path == '/bedrock/model/amazon.nova-2-lite-v1%3A0/converse-stream':
            assert body['system'][0]['text'] and body['messages'][-1]['role']=='user'
            assert 'model' not in body and 'stream' not in body
            credential=self.headers['Authorization']
            data=(frame('messageStart',dict(role='assistant')) +
                  frame('contentBlockDelta',dict(contentBlockIndex=0,delta=dict(text='ok'))) +
                  frame('contentBlockStop',dict(contentBlockIndex=0)) +
                  frame('messageStop',dict(stopReason='end_turn')))
        elif self.path == '/radius/messages':
            assert body['context']['messages'][-1]['role']=='user'
            assert body['context']['messages'][0]['role']=='system'
            credential = self.headers['Authorization']
            data = (b'data: {"type":"start"}\n\ndata: {"type":"text_start","contentIndex":0}\n\n'
                    b'data: {"type":"text_end","contentIndex":0,"content":"ok"}\n\n'
                    b'data: {"type":"done","reason":"stop","usage":{}}\n\n')
        elif self.path == '/azure/chat/completions':
            assert 'thinking' not in body and 'prompt_cache_key' not in body
            assert body['messages'][0]['role'] == 'system'
            credential = self.headers['Authorization']
            data = b'data: {"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\n'
        elif self.path == '/azure/responses?api-version=preview':
            assert not self.headers.get('Authorization') and body['store'] is False
            credential = self.headers['api-key']
            data = (b'data: {"type":"response.output_item.done","output_index":0,"item":{"type":"message",'
                    b'"id":"msg_azure","content":[{"type":"output_text","text":"ok"}]}}\n\n'
                    b'data: {"type":"response.completed","response":{"id":"resp_test","status":"completed"}}\n\n')
        elif self.path == '/mistral/v1/chat/completions':
            assert body['reasoning_effort'] in ('low','medium','high')
            assert body['messages'][-1]['content'][0]['text'] == 'mistral'
            credential = self.headers['Authorization']
            data = b'data: {"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\n'
        elif self.path.startswith('/google/'):
            assert body['systemInstruction']['parts'][0]['text']
            assert not self.headers.get('Authorization') and 'model' not in body
            credential = self.headers['x-goog-api-key']
            data = b'data: {"candidates":[{"content":{"parts":[{"text":"ok"}]},"finishReason":"STOP"}]}\n\n'
        elif self.path in ('/fourth/responses','/builtin/responses'):
            assert not self.headers.get('x-api-key')
            assert body['input'][0]['role'] == 'developer'
            assert any(item.get('role') == 'assistant' and item['content'][0]['text'] == 'third reply'
                       for item in body['input'])
            credential = self.headers['Authorization']
            events = [
                dict(type='response.output_item.done', output_index=0,
                     item=dict(type='message',id='msg_test',content=[dict(type='output_text',text='last')])),
                dict(type='response.completed',response=dict(status='completed',id='resp_test'))]
            data = ''.join('data: '+json.dumps(e)+'\n\n' for e in events).encode()
        elif self.path == '/auth/v1/messages':
            assert body['model']=='claude-fable-5'
            assert self.headers.get_all("Authorization",[])==self.server.expected_bearer
            assert self.headers.get_all("x-api-key",[])==self.server.expected_key
            assert ("oauth-2025-04-20" in self.headers.get('anthropic-beta',''))==self.server.oauth
            self.server.auth_calls+=1
            data=(b'data: {"type":"message_start","message":{"id":"fixture"}}\n\n'
                  b'data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}\n\n'
                  b'data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"ok"}}\n\n'
                  b'data: {"type":"content_block_stop","index":0}\n\n'
                  b'data: {"type":"message_delta","delta":{"stop_reason":"end_turn"}}\n\n'
                  b'data: {"type":"message_stop"}\n\n')
            self.send_response(200)
            self.send_header("Content-Type","text/event-stream")
            self.send_header("Content-Length",str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        elif self.path == '/third/v1/messages':
            assert not self.headers.get('Authorization')
            assert self.headers['anthropic-version'] == '2023-06-01'
            assert body['system'][0]['type'] == 'text'
            assert any(m['role'] == 'assistant' and m['content'][0]['text'] == 'done'
                       for m in body['messages'])
            credential = self.headers['x-api-key']
            events = [
                dict(type='message_start', message=dict(id='msg', model='shared')),
                dict(type='content_block_start', index=0, content_block=dict(type='text',text='')),
                dict(type='content_block_delta', index=0, delta=dict(type='text_delta',text='third reply')),
                dict(type='content_block_stop', index=0),
                dict(type='message_delta', delta=dict(stop_reason='end_turn')),
                dict(type='message_stop')]
            data = ''.join('data: '+json.dumps(e)+'\n\n' for e in events).encode()
        else:
            assert not self.headers.get('x-api-key')
            credential = self.headers['Authorization']
            data = (b'data: {"choices":[{"delta":{"content":"done"},"finish_reason":"stop"}]}\n\n'
                    b'data: [DONE]\n\n')
        self.server.requests.append((self.path, body.get('model'), credential))
        self.send_response(200)
        self.send_header('Content-Type', 'application/vnd.amazon.eventstream' if self.path.startswith('/bedrock/') else 'text/event-stream')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


resume = sys.argv[-1] == "--resume-without-router"
if resume:
    sys.argv.pop()

with tempfile.TemporaryDirectory() as folder, http.server.HTTPServer(('127.0.0.1', 0), Peer) as server:
    root = Path(folder)
    base = f'http://127.0.0.1:{server.server_port}/'
    providers = {name: dict(api='openai-completions', baseUrl=base+name,
                            apiKey='$TEST_'+name, models=[dict(id='shared')])
                 for name in ('first', 'second')}
    providers['third'] = dict(api='anthropic-messages', baseUrl=base+'third',
                              apiKey='$TEST_third', models=[dict(id='shared')])
    providers['fourth'] = dict(api='openai-responses', baseUrl=base+'fourth',
                               apiKey='$TEST_fourth', models=[dict(id='shared', reasoning=True)])
    providers['openai'] = dict(baseUrl=base+'builtin',apiKey='$TEST_builtin',
                                modelOverrides={'gpt-4o': dict(reasoning=True)})
    providers["mistral"] = dict(baseUrl=base+"mistral")
    providers["amazon-bedrock"] = dict(baseUrl=base+"bedrock")
    providers["radius"] = dict(baseUrl=base+"radius")
    providers["google"] = dict(baseUrl=base+"google")
    providers["unconfigured"] = dict(baseUrl=base+"unconfigured",api="openai-completions",models=[dict(id="shared")])
    config = json.dumps(dict(providers=providers))
    env = {k: os.environ[k] for k in ('PATH', 'SystemRoot', 'TEMP', 'TMP') if k in os.environ}
    env.update(AWS_BEARER_TOKEN_BEDROCK="ten",RADIUS_API_KEY="nine",HOME=folder, USERPROFILE=folder, TEST_first='one', TEST_second='two', TEST_third='three', TEST_fourth='four', TEST_builtin='five', GEMINI_API_KEY='six', MISTRAL_API_KEY='seven',
               DEEPSEEK_API_KEY='fixture', PANGU_DEEPSEEK_ENDPOINT=base+'fallback')
    env.update(AZURE_OPENAI_BASE_URL=base+'azure/', AZURE_OPENAI_API_KEY='eight',
               AZURE_OPENAI_API_VERSION='preview', AZURE_OPENAI_RESOURCE_NAME='ignored',
               AZURE_OPENAI_DEPLOYMENT_NAME_MAP='gpt-4o=old, skip, gpt-4o = prod , deepseek-v4-pro=chat')
    server.requests = []
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        if len(sys.argv) == 2:
            args = [sys.argv[1], config, str(root / "virtual.jsonl")]
            if resume:
                args.append("--resume-without-router")
        else:
            agent = root / 'agent'
            agent.mkdir()
            (agent / 'models.json').write_text(config)
            flag = sys.argv[3] if len(sys.argv) > 3 else '--prompt'
            args = [sys.argv[1], 'create', str(root / 'session'), '--cwd', folder,
                    '--agent-dir', str(agent), '--no-tools', '--model', 'first', 'shared',
                    flag, 'test', '--model', 'second', 'shared', flag, 'test']
            args += ['--model', 'third', 'shared', flag, 'third']
            args += ['--model', 'fourth', 'shared', flag, 'fourth']
            args += ['--model', 'openai', 'gpt-4o', flag, 'builtin']
            args += ['--model','google','gemini-2.5-flash',flag,'google']
            args += ['--model','mistral','mistral-large-4',flag,'mistral']
            args += ['--model','azure','gpt-4o',flag,'azure']
            args += ['--model','azure','deepseek-v4-pro',flag,'azure-chat']
            args += ["--model","radius","balanced",flag,"radius"]
            args += ["--model","amazon-bedrock","amazon.nova-2-lite-v1:0",flag,"bedrock"]
        if len(sys.argv)>2:
            # Resolve all competing sources through the real app and resource plugin.
            server.auth_calls=0
            auth_dir=root/"anthropic"
            auth_dir.mkdir()
            (auth_dir/"models.json").write_text(json.dumps(dict(providers={
                "anthropic":dict(baseUrl=base+"auth")})))
            for i,(stored,bearer,oauth) in enumerate([(True,True,True),(False,True,True),
                                                      (False,False,True),(False,False,False)]):
                (auth_dir/"auth.json").write_text(json.dumps({"anthropic":dict(type="api_key",key="stored-fixture")}
                                                            if stored else {}))
                auth_env=dict(env,ANTHROPIC_API_KEY="key-fixture",
                              ANTHROPIC_AUTH_TOKEN="auth-fixture" if bearer else "",
                              ANTHROPIC_OAUTH_TOKEN="sk-ant-oat-fixture" if oauth else "")
                server.oauth=oauth and not bearer and not stored
                server.expected_bearer=[] if stored or not (oauth or bearer) else [
                    "Bearer auth-fixture" if bearer else "Bearer sk-ant-oat-fixture"]
                server.expected_key=[] if server.expected_bearer else ["stored-fixture" if stored else "key-fixture"]
                reply=subprocess.run([sys.argv[1],"create",str(root/f"auth-{i}"),"--cwd",folder,
                    "--agent-dir",str(auth_dir),"--no-tools","--model","anthropic","claude-fable-5",
                    flag,"test"],env=auth_env,timeout=10,capture_output=True)
                assert reply.returncode==0 and server.auth_calls==i+1, (i,reply.returncode)
                assert b"-fixture" not in reply.stdout+reply.stderr
            assertion=root/"projected"
            assertion.write_text("projected-fixture\n")
            fed=dict(env,ANTHROPIC_IDENTITY_TOKEN_FILE=str(assertion),ANTHROPIC_FEDERATION_RULE_ID="rule",
                     ANTHROPIC_ORGANIZATION_ID="org",ANTHROPIC_SERVICE_ACCOUNT_ID="service",
                     ANTHROPIC_WORKSPACE_ID="default")
            for case,ttl,expected in [("cached",3600,1),("expired",10,2),("denied",3600,1),
                                      ("header",3600,0),("too-large",3600,0)]:
                server.exchanges=server.auth_calls=0
                server.ttl=ttl
                server.deny=case=="denied"
                server.oauth=False
                server.expected_key=[]
                server.expected_bearer=["Bearer header-fixture" if case=="header" else "Bearer federated-fixture"]
                params=dict(baseUrl=base+"auth")
                if case=="header":
                    params["headers"]={"Authorization":"Bearer header-fixture"}
                if case=="too-large":
                    assertion.write_text("x"*16385)
                (auth_dir/"models.json").write_text(json.dumps(dict(providers={"anthropic":params})))
                fail=case in ("denied","too-large")
                reply=subprocess.run([sys.argv[1],"create",str(root/case),"--cwd",folder,
                    "--agent-dir",str(auth_dir),"--no-tools","--model","anthropic","claude-fable-5"]+
                    [flag,"test"]*(1 if fail else 2),env=fed,timeout=10,capture_output=True)
                assert (reply.returncode!=0)==fail and server.exchanges==expected, (case,reply.returncode,server.exchanges)
                assert server.auth_calls==(0 if fail else 2)
                assert b"-fixture" not in reply.stdout+reply.stderr
                assert json.loads((auth_dir/"auth.json").read_text())=={}
        result = subprocess.run(args, env=env, timeout=15)
    finally:
        server.shutdown()
        thread.join()
    print('observed routes', [(path, model) for path, model, _ in server.requests])
    result.check_returncode()
    expected = [('/first/chat/completions', 'shared', 'Bearer one'),
                ('/second/chat/completions', 'shared', 'Bearer two')]
    if len(sys.argv) > 2:
        expected.append(('/third/v1/messages', 'shared', 'three'))
        expected.append(('/fourth/responses', 'shared', 'Bearer four'))
        expected.append(('/builtin/responses', 'gpt-4o', 'Bearer five'))
        expected.append(('/google/models/gemini-2.5-flash:streamGenerateContent?alt=sse',None,'six'))
        expected.append(('/mistral/v1/chat/completions','mistral-large-4','Bearer seven'))
        expected.append(('/azure/responses?api-version=preview','prod','eight'))
        expected.append(('/azure/chat/completions','chat','Bearer eight'))
        expected.append(("/radius/messages","balanced","Bearer nine"))
        expected.append(("/bedrock/model/amazon.nova-2-lite-v1%3A0/converse-stream",None,"Bearer ten"))
    else:
        expected += [expected[0],expected[1],expected[0]]
        if resume:
            expected.append(expected[1])
    assert server.requests == expected
