"""Offline protocol consumer: no external requests or real credentials."""
import base64
from codex_fixture import decode_request
import hashlib
import hmac
from bedrock_fixture import frame
import http.server
import json
import os
import subprocess
import sys
import tempfile
import threading
import time

def verify_signature(headers, path, raw):
    auth = headers['Authorization']
    assert auth.startswith('AWS4-HMAC-SHA256 Credential=fixture/')
    assert headers['X-Amz-Security-Token']=='temporary'
    date = headers['X-Amz-Date']
    scope = date[:8] + '/eu-west-1/bedrock/aws4_request'
    assert scope in auth
    names = auth.split('SignedHeaders=')[1].split(',')[0]
    canonical = ''.join(k+':'+headers[k].strip()+'\n' for k in names.split(';'))
    request = '\n'.join(['POST',path,'',canonical,names,hashlib.sha256(raw).hexdigest()])
    text = '\n'.join(['AWS4-HMAC-SHA256',date,scope,hashlib.sha256(request.encode()).hexdigest()])
    key = b'AWS4fixture-secret'
    for segment in scope.split('/'):
        key = hmac.digest(key,segment.encode(),'sha256')
    assert auth.endswith('Signature='+hmac.digest(key,text.encode(),'sha256').hex())


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    def handle_error(self, *args):
        if not isinstance(sys.exc_info()[1], (BrokenPipeError, ConnectionResetError)):
            super().handle_error(*args)

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass
    def messages(self, payload):
        if self.path.startswith('/copilot/'):
            assert self.headers['Authorization']=='Bearer fixture' and not self.headers.get('x-api-key')
            assert self.headers['Copilot-Vision-Request']=='true'
            assert self.headers['X-Initiator']==('agent' if len(payload['messages'])>1 else 'user')
            assert self.headers['Copilot-Integration-Id']=='vscode-chat'
            assert self.headers['anthropic-dangerous-direct-browser-access']=='true'
        else:
            assert self.headers['x-api-key'] == 'fixture'
            assert not self.headers.get('Authorization')
        assert self.headers['anthropic-version'] == '2023-06-01'
        assert payload['max_tokens'] == 4096 and 'temperature' not in payload
        assert payload['thinking'] == dict(type='enabled',budget_tokens=1536)
        assert payload['tools'][0]['input_schema']['required'] == ['value']
        messages = payload['messages']
        assert messages[0]['content'][1]['source'] == dict(type='base64', media_type='image/png',data='AQID')
        second = len(messages) > 1
        if second:
            assert messages[-2]['content'] == [
                dict(type='thinking',thinking='work',signature='signed'),
                dict(type='redacted_thinking',data='opaque'),
                dict(type='tool_use',id='call_1',name='echo',input=dict(value='ping'))]
            assert messages[-1]['content'] == [
                dict(type='tool_result',tool_use_id='call_1',is_error=False,
                     content=[dict(type='text',text='pong')])]
        usage = dict(input_tokens=7,cache_read_input_tokens=4,cache_creation_input_tokens=5,
                     cache_creation=dict(ephemeral_1h_input_tokens=3),output_tokens=1)
        events = [dict(type='message_start',message=dict(id='msg1',model='actual',usage=usage))]
        def block(i, content, *deltas):
            events.append(dict(type='content_block_start',index=i,content_block=content))
            for delta in deltas:
                events.append(dict(type='content_block_delta',index=i,delta=delta))
            events.append(dict(type='content_block_stop',index=i))
        if second or 'cancel' in self.path:
            for i in range(2):
                block(i,dict(type='text',text=''),dict(type='text_delta',text='answer'))
        else:
            block(0,dict(type='thinking',thinking=''),dict(type='thinking_delta',thinking='work'),
                  dict(type='signature_delta',signature='sig'),dict(type='signature_delta',signature='ned'))
            block(1,dict(type='redacted_thinking',data='opaque'))
            block(2,dict(type='tool_use',name='echo',id='call:1',input={}),
                  dict(type='input_json_delta',partial_json='{"value":'),
                  dict(type='input_json_delta',partial_json='"ping"}'))
        if 'truncated' not in self.path:
            events.append(dict(type='message_delta',delta=dict(stop_reason='end_turn' if second else 'tool_use'),
                               usage=dict(output_tokens=4,output_tokens_details=dict(thinking_tokens=1))))
            events.append(dict(type='message_stop'))
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for item in events:
            self.wfile.write(('event: '+item['type']+'\ndata: '+json.dumps(item)+'\n\n').encode())

    def send_responses_stream(self, payload):
        codex = '/codex/responses' in self.path
        if codex:
            mode=self.path.split('/')[1]
            self.server.codex[mode]=self.server.codex.get(mode,0)+1
            if mode=='codex-cancel':
                self.send_response(200)
                self.send_header('Content-Type','text/event-stream')
                self.end_headers()
                self.wfile.write(b'data: {"type":"response.output_item.added","output_index":0,"item":{"type":"message","id":"msg_1"}}\n\n'
                                 b'data: {"type":"response.output_text.delta","output_index":0,"delta":"partial"}\n\n')
                time.sleep(5)
                return
            if mode=='codex-timeout':
                time.sleep(.25)
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'data: {"type":"response.completed","response":{"status":"completed"}}\n\n')
                return
            if mode in ('codex-quota','codex-delay') or (mode=='codex' and self.server.codex[mode]==1):
                self.send_response(429)
                self.send_header('Retry-After-Ms','1000' if mode=='codex-delay' else '1')
                self.end_headers()
                self.wfile.write(b'{"code":"insufficient_quota"}' if mode=='codex-quota' else b'overloaded')
                return
            assert self.headers['chatgpt-account-id']=='fixture' and self.headers['Accept']=='text/event-stream'
            assert payload['parallel_tool_calls'] and payload['tools'][0]['strict'] is None
            assert payload['text']==dict(verbosity='low') and 'max_output_tokens' not in payload
            assert payload['instructions']=='You are a helpful assistant.'
            if 'none' in self.path:
                assert 'prompt_cache_key' not in payload and payload['tool_choice']=='auto'
                assert not self.headers.get('session-id') and not self.headers.get('x-client-request-id')
            else:
                session=payload['prompt_cache_key']
                assert len(session)==64 and self.headers['session-id']==self.headers['x-client-request-id']==session
                assert payload['tool_choice']=='required'
        elif self.path.startswith('/azure/'):
            assert self.path in ('/azure/responses?api-version=override','/azure/compat/responses?api-version=override')
            assert self.headers['api-key'] == 'fixture' and not self.headers.get('Authorization')
            assert payload['model'] == 'explicit' and len(payload['prompt_cache_key']) == 64
            if payload['prompt_cache_key'].startswith('中'):
                assert payload['prompt_cache_key']=='中'+'a'*62+'😀'
            if 'compat' in self.path:
                assert 'strict' not in payload['tools'][0]
            else:
                assert payload['tools'][0]['strict'] and not payload['tools'][0]['parameters']['additionalProperties']
        else:
            assert self.headers['Authorization'] == 'Bearer fixture'
        assert payload['store'] is False and (codex or payload['max_output_tokens'] == 16)
        assert payload['reasoning'] == dict(effort='high', summary='auto')
        assert payload['include'] == ['reasoning.encrypted_content']
        assert payload['tools'][0]['name'] == 'echo'
        spec=payload['tools'][0]
        grammar='grammar' in self.path and 'disabled' not in self.path
        if grammar:
            syntax='regex' if 'regex' in self.path else 'lark'
            assert spec['type']=='custom' and 'parameters' not in spec
            assert spec['format']==dict(type='grammar',syntax=syntax,
                definition='[a-z]+' if syntax=='regex' else 'start: /[a-z]+/')
        elif 'responses-grammar-disabled' in self.path:
            assert spec['type']=='function' and 'format' not in spec
        elif 'responses-prefer-union' in self.path:
            assert not spec['strict'] and spec['parameters']['properties']['x']['anyOf'][0]['type']==['array','null']
        elif 'responses-prefer' in self.path:
            assert not spec['strict'] and spec['parameters']['additionalProperties'] is True
        elif 'responses-require' in self.path:
            assert spec['strict'] and spec['parameters']['additionalProperties'] is False
        assert payload['input'][0]['content'][1]['image_url'] == 'data:image/png;base64,AQID'
        events = []
        def emit(name, **kw):
            events.append(dict(type='response.'+name, **kw))
        emit('created', response=dict(id='resp_1'))
        status = 'completed'
        result = dict(id='resp_1',usage=dict(input_tokens=10,output_tokens=4,total_tokens=14,
                      input_tokens_details=dict(cached_tokens=1,cache_write_tokens=2),
                      output_tokens_details=dict(reasoning_tokens=2)))
        if 'length' in self.path or 'filtered' in self.path:
            status = 'incomplete'
            result['incomplete_details'] = dict(reason='max_output_tokens' if 'length' in self.path else 'content_filter')
        elif len(payload['input']) > 1:
            items = payload['input'][1:]
            assert items[0]['encrypted_content'] == 'opaque'
            if grammar:
                calls=[(t['id'],t['call_id'],t['input']) for t in items if t['type']=='custom_tool_call']
                assert calls==[('ctc_a','a','ping'),('ctc_b','b','ping')]
                outputs=[(t['call_id'],t['output']) for t in items if t['type']=='custom_tool_call_output']
            else:
                calls = [(item['id'],item['call_id'],json.loads(item['arguments'])['value'])
                         for item in items if item['type']=='function_call']
                assert calls == [('fc_a','a','ping'),('fc_b','b','ping')]
                outputs = [(item['call_id'],item['output']) for item in items if item['type']=='function_call_output']
            assert outputs == [('a','pong'),('b','pong')]
            item = dict(type='message',id='msg_1',phase='final_answer')
            emit('output_item.added',output_index=0,item=item)
            emit('output_text.delta',output_index=0,delta='done')
            emit('output_item.done',output_index=0,item=dict(item,content=[dict(type='output_text',text='done')]))
        else:
            reasoning = dict(type='reasoning',id='rs_1',summary=[dict(type='summary_text',text='work')])
            emit('output_item.added',output_index=0,item=reasoning)
            emit('reasoning_summary_text.delta',output_index=0,delta='work')
            emit('output_item.done',output_index=0,item=reasoning)
            result['output'] = [dict(reasoning,encrypted_content='opaque')]
            if grammar:
                calls=[dict(type='custom_tool_call',call_id=k,id='ctc_'+k,name='echo',input='p') for k in 'ab']
                for i, call in enumerate(calls,1):
                    emit('output_item.added',output_index=i,item=call)
                for i in (2,1):
                    emit('custom_tool_call_input.delta',output_index=i,delta='in')
                    final='wrong' if 'conflict' in self.path else 'ping'
                    if i==1:
                        emit('custom_tool_call_input.done',output_index=i,input=final)
                    emit('output_item.done',output_index=i,item=dict(calls[i-1],input=final))
            else:
                calls = [dict(type='function_call',call_id=k,id='fc_'+k,name='echo') for k in 'ab']
                for i, call in enumerate(calls,1):
                    emit('output_item.added',output_index=i,item=call)
                for i in (2,1):
                    emit('function_call_arguments.delta',output_index=i,delta='{"incomplete":')
                    emit('output_item.done',output_index=i,item=dict(calls[i-1],arguments='{"value":"ping"}'))
        if codex:
            result.update(end_turn=len(payload['input'])>1,service_tier='default')
        emit('done' if codex and status=='completed' else status, response=dict(result,status=status))
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for item in events:
            self.wfile.write(('data: '+json.dumps(item)+'\n\n').encode())

        if codex:
            time.sleep(5)  # An open body must not delay the terminal event.

    def gemini(self, payload):
        assert self.headers['x-goog-api-key'] == 'fixture' and not self.headers.get('Authorization')
        assert 'model' not in payload and 'stream' not in payload
        assert payload['generationConfig']['thinkingConfig']['thinkingBudget'] == 1536
        schema = payload['tools'][0]['functionDeclarations'][0]['parametersJsonSchema']
        assert schema['properties'] == {'value': {'enum':['ping']}, 'const': {'type':'number'}}
        messages = payload['contents']
        assert messages[0]['parts'][1]['inlineData'] == dict(mimeType='image/png', data='AQID')
        call = dict(functionCall=dict(name='echo',args=dict(value='ping')), thoughtSignature='c2ln')
        thought = dict(thought=True,text='work',thoughtSignature='YWJj')
        if 'blocked' in self.path:
            events = [dict(promptFeedback=dict(blockReason='SAFETY'))]
        else:
            if len(messages)>1:
                assert messages[-2] == dict(role='model',parts=[thought,call])
                assert messages[-1]['parts'] == [dict(functionResponse=dict(name='echo',response=dict(output='pong')))]
                parts = [dict(text='ans'),dict(text='wer',thoughtSignature='dGV4')]
            else:
                parts = [thought,call]
            events = [dict(candidates=[dict(content=dict(parts=[p]))]) for p in parts]
            events[-1]['candidates'][0]['finishReason'] = 'STOP'
            events.append(dict(usageMetadata=dict(promptTokenCount=10,cachedContentTokenCount=3,
                               candidatesTokenCount=3,thoughtsTokenCount=2,totalTokenCount=15)))
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for item in events:
            self.wfile.write(('data: '+json.dumps(item)+'\n\n').encode())

    def mistral(self, payload):
        assert self.headers['Authorization'] == 'Bearer fixture'
        assert self.headers['x-affinity'] == payload['prompt_cache_key'] == 'fixture-1'
        assert self.headers['Accept'] == 'text/event-stream'
        assert payload['max_tokens'] == 123 and 'stream_options' not in payload
        assert payload['prompt_mode'] == 'reasoning'
        fn = payload['tools'][0]['function']
        assert fn['strict'] and fn['parameters']['additionalProperties'] is False
        assert fn['parameters']['required'] == ['value','note']
        assert fn['parameters']['properties']['note']['anyOf'] == [dict(type='string'),dict(type='null')]
        if 'timeout' in self.path:
            time.sleep(.55)
        messages = payload['messages']
        assert messages[0]['content'][1]['image_url'] == 'data:image/png;base64,AQID'
        thought = dict(type='thinking',thinking=[dict(type='text',text='work')])
        events = []
        def emit(reason=None, **delta):
            events.append(dict(choices=[dict(delta=delta,finish_reason=reason)]))
        if 'timeout' in self.path:
            emit('stop',content='too late')
        elif 'length' in self.path:
            emit('model_length',content='partial')
        elif 'error' in self.path:
            emit('error')
        elif len(messages)==1:
            emit(content=[thought,''])
            emit(tool_calls=[dict(index=0,id='abc-123456',function=dict(name='echo',arguments='{"value":'))])
            emit('tool_calls',tool_calls=[
                dict(index=0,id='null',function=dict(arguments='"ping"}')),
                dict(index=1,id='abc_123456',function=dict(name='echo',arguments=dict(value='ping')))])
        else:
            assert messages[1]['content'] == [thought] and messages[1]['prefix'] is False
            ids = [c['id'] for c in messages[1]['tool_calls']]
            assert ids[0]=='abc123456' and ids[1]!=ids[0] and len(ids[1])==9
            assert [m['tool_call_id'] for m in messages[2:]] == ids
            assert all(m['content']==[dict(type='text',text='pong')] for m in messages[2:])
            emit(content=['one',thought,dict(type='text',text='two')])
            emit('stop')
            events.append(dict(choices=[],usage=dict(prompt_tokens=10,num_cached_tokens=3,completion_tokens=2)))
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        for event in events:
            self.wfile.write(('data: '+json.dumps(event)+'\r\r').encode())
            if len(messages)>1:
                time.sleep(.23)
        self.wfile.write(b'data: [DONE]\n\n')

    def matrix(self, payload):
        name,model,api = self.server.cases[len(self.server.observed)]
        path = self.path.removeprefix('/matrix/'+name)
        self.server.observed.append((name,model,api))
        h=self.headers
        assert h.get_all("X-Verify")==["request"] and h["User-Agent"]=="PanGu", (name,h.get("User-Agent"))
        if name=="openrouter":
            assert h["HTTP-Referer"]=="https://example.org" and h["X-OpenRouter-Title"]=="sample"
        elif name=="nvidia":
            assert h["X-BILLING-INVOKE-ORIGIN"]=="Sample"
        elif name.startswith("opencode"):
            assert h["x-opencode-client"]=="sample"
        if api=="google-generative-ai":
            assert h["x-goog-api-key"]=="fixture" and "contents" in payload
            assert path==f"/models/{model}:streamGenerateContent?alt=sse"
            events=[dict(candidates=[dict(content=dict(parts=[dict(text="ok")]),finishReason="STOP")])]
        elif api=="anthropic-messages":
            if name=="openrouter":
                assert h["x-session-id"]=="batch-1" and not h.get("x-session-affinity")
            assert h["x-api-key"]=="fixture" and path=="/v1/messages" and payload["model"]==model
            events=[dict(type="message_start",message=dict(id="m",model=model,usage={})),
                    dict(type="content_block_start",index=0,content_block=dict(type="text",text="")),
                    dict(type="content_block_delta",index=0,delta=dict(type="text_delta",text="ok")),
                    dict(type="content_block_stop",index=0),
                    dict(type="message_delta",delta=dict(stop_reason="end_turn"),usage=dict(output_tokens=1)),
                    dict(type="message_stop")]
        else:
            assert h["Authorization"]=="Bearer fixture" and payload["model"]==model
            if api=="openai-responses":
                assert path=="/responses" and "input" in payload and h["x-client-request-id"]=="batch-1"
                if name in ("opencode","opencode-go"):
                    assert not h.get("session_id")
                events=[dict(type="response.output_item.done",output_index=0,item=dict(type="message",id="msg",
                         content=[dict(type="output_text",text="ok")])),
                        dict(type="response.completed",response=dict(id="resp",status="completed"))]
            else:
                assert api=="openai-completions" and path=="/chat/completions" and "messages" in payload
                if name=="openrouter":
                    assert h["x-session-id"]=="batch-1" and not h.get("session_id")
                if name in ("baseten","fireworks"):
                    assert h["session_id"]==h["x-session-affinity"]==h["x-client-request-id"]=="batch-1"
                events=[dict(choices=[dict(delta=dict(content="ok"),finish_reason="stop")])]
        self.send_response(200)
        self.send_header("Content-Type","text/event-stream")
        self.end_headers()
        for item in events:
            self.wfile.write(("data: "+json.dumps(item)+"\n\n").encode())

    def do_POST(self):
        raw = self.rfile.read(int(self.headers['Content-Length']))
        if '/codex/responses' in self.path:
            raw=decode_request(self.headers,raw,sys.argv[2:])
        else:
            assert not self.headers.get('Content-Encoding')
        payload = json.loads(raw)
        if self.path.startswith("http://fixture.invalid/"):
            assert self.headers["Host"]=="fixture.invalid"
            self.server.proxied+=1
            self.path=self.path.removeprefix("http://fixture.invalid")
        family=self.path.split('/')[1]
        if family=='matrix': return self.matrix(payload)
        if family=='responses-grammar-chat':
            spec=payload['tools'][0]
            assert spec['type']=='custom'
            assert spec['custom']['format']==dict(type='grammar',grammar=dict(syntax='lark',definition='start: /[a-z]+/'))
            msgs=payload['messages']
            if msgs[-1]['role']=='tool':
                assert msgs[-1]['content']=='pong' and msgs[-1]['tool_call_id']=='t'
                assert msgs[-2]['tool_calls']==[dict(type='custom',id='t',custom=dict(name='echo',input='a"b\n文'))]
                parts=[dict(delta=dict(content='done'),finish_reason='stop')]
            else:
                start=dict(index=0,id='t',type='custom',custom=dict(name='echo',input='a"'))
                end=dict(index=0,custom=dict(input='b\n文'))
                parts=[dict(delta=dict(tool_calls=[start])),dict(delta=dict(tool_calls=[end]),finish_reason='tool_calls')]
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
            self.end_headers()
            for part in parts:
                self.wfile.write(('data: '+json.dumps(dict(choices=[part]))+'\n\n').encode())
            self.wfile.write(b'data: [DONE]\n\n')
            return
        if family in ('anthropic','responses','gemini'):
            attempts=self.server.replays.setdefault(family,[])
            attempts.append(raw)
            if len(attempts)==1:
                self.send_response(503)
                self.send_header('Retry-After-Ms','1')
                self.end_headers()
                return
        if self.path.startswith('/retry-'):
            mode=self.path[1:]
            self.server.attempts.append(raw)
            assert self.headers['Authorization']=='Bearer fixture-one'
            if mode=='retry-partial':
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'data: {"choices":[{"delta":{"content":"partial"}}]}\n\n')
            elif len(self.server.attempts)==1 or mode=='retry-exhaust':
                self.send_response({'retry-force':400,'retry-conflict':409,'retry-timeout':408,
                                    'retry-exhaust':507}.get(mode,429))
                if mode in ('retry-deny','retry-force'):
                    self.send_header('X-Should-Retry','false' if mode=='retry-deny' else 'true')
                if mode!='retry-cap':
                    self.send_header('Retry-After-Ms','5000' if mode=='retry-cancel' else '1')
                self.send_header('Retry-After','99')
                self.end_headers()
                if mode=='retry-cancel':
                    threading.Timer(.15,lambda: open(self.server.marker,'wb').close()).start()
            else:
                self.send_response(200)
                self.end_headers()
                self.wfile.write(b'data: {"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]}\n\n'
                                 b'data: [DONE]\n\n')
            return
        if self.path=='/hooks/systemone':
            assert payload['state']=='after' and self.headers['Authorization']=='Bearer fixture'
            self.server.hooks+=1
            self.send_response(429 if self.server.hooks==1 else 200)
            self.send_header('retry-after-ms','1')
            self.send_header('Content-Type','application/json')
            self.end_headers()
            self.wfile.write(b'{"answers":{}}')
            return
        if self.path.startswith('/br-'):
            mode=self.path.split('/')[1]
            assert self.path.endswith('/model/anthropic.claude-sonnet-4-6/converse-stream')
            assert self.headers['X-Test']=='ok' and self.headers.get('x-amz-date')!='ignored'
            if mode=='br-sign':
                verify_signature(self.headers,self.path,raw)
            else:
                assert self.headers['Authorization']=='Bearer fixture'
            assert self.headers['Accept']=='application/vnd.amazon.eventstream'
            assert payload['inferenceConfig']==dict(maxTokens=1234)
            assert payload['additionalModelRequestFields']==dict(thinking=dict(type='adaptive',display='summarized'),
                                                                  output_config=dict(effort='high'))
            assert payload['toolConfig']['toolChoice']=={'any':{}}
            assert payload['toolConfig']['tools'][0]['toolSpec']['inputSchema']['json']['type']=='object'
            msgs=payload['messages']
            assert msgs[0]['content'][1]==dict(image=dict(format='png',source=dict(bytes='AQID')))
            assert msgs[-1]['content'][-1]==dict(cachePoint=dict(type='default',ttl='1h'))
            spec=payload['toolConfig']['tools'][0]['toolSpec']
            if mode=='br-truncated':
                self.server.br_partial+=1
            if mode=='br-retry':
                assert spec['strict'] is True
                assert spec['inputSchema']['json']['additionalProperties'] is False
                self.server.br_calls+=1
                if self.server.br_calls<=2:
                    self.send_response(503 if self.server.br_calls==1 else 400)
                    self.send_header('Retry-After-Ms','1')
                    self.end_headers()
                    self.wfile.write(b'{"__type":"aws#ThrottlingException"}')
                    return
                mode='br-ok'
            if mode in ('br-http','br-secret','br-retention'):
                self.send_response(400)
                self.send_header('x-amzn-requestid','x'*201 if mode=='br-secret' else 'req-test')
                if mode=='br-http':
                    self.send_header('x-amzn-errortype','ValidationException:extra')
                self.end_headers()
                message={'br-http':'Input is too long for requested model.',
                         'br-secret':'Bearer fixture','br-retention':'Data retention mode unavailable'}[mode]
                self.wfile.write(json.dumps(dict(message=message, __type='aws#ValidationException'
                    if mode!='br-secret' else 'Unknown')).encode())
                return
            events=[frame('messageStart',dict(role='assistant'))]
            def delta(i, **fields):
                events.append(frame('contentBlockDelta',dict(contentBlockIndex=i,delta=fields)))
            def stop(i):
                events.append(frame('contentBlockStop',dict(contentBlockIndex=i)))
            reason='end_turn'
            if mode in ('br-padding','br-space','br-nul'):
                delta(4,reasoningContent=dict(redactedContent={
                    'br-padding':'A=AA','br-space':' AQ='+'A'*32,'br-nul':'A'*33+'\x00=='}[mode]))
                stop(4)
            elif mode in ('br-ok','br-sign','br-bulk') and len(msgs)==1:
                delta(4,reasoningContent=dict(redactedContent='AQ=='))
                delta(4,reasoningContent=dict(redactedContent='AgM='))
                if mode=='br-bulk':
                    delta(4,reasoningContent=dict(redactedContent=base64.b64encode(bytes(range(256))).decode()))
                stop(4)
                events.append(frame('contentBlockStart',dict(contentBlockIndex=8,
                              start=dict(toolUse=dict(toolUseId='call_1',name='echo')))))
                delta(8,toolUse=dict(input='{"value":'))
                delta(8,toolUse=dict(input='"ping"}'))
                stop(8)
                reason='tool_use'
            else:
                if mode in ('br-ok','br-sign','br-bulk'):
                    expected='AQID'
                    if mode=='br-bulk':
                        expected+=base64.b64encode(bytes(range(256))).decode()
                    assert msgs[-2]['content'][0]==dict(reasoningContent=dict(redactedContent=expected))
                    assert msgs[-2]['content'][1]['toolUse']['input']==dict(value='ping')
                    assert msgs[-1]['content'][0]['toolResult']==dict(toolUseId='call_1',status='success',
                                                                       content=[dict(text='pong')])
                delta(2,text='hello')
                stop(2)
            if mode=='br-stop':
                reason='content_filtered'
            if mode=='br-length':
                reason='model_context_window_exceeded'
            if mode!='br-missing':
                events.append(frame('messageStop',dict(stopReason=reason)))
            events.append(frame('metadata',dict(usage=dict(inputTokens=5,outputTokens=4,cacheWriteInputTokens=3,
                                                            cacheDetails=[dict(ttl='1h',inputTokens=2)]))))
            if mode=='br-modeled':
                events=events[:1]+[frame('throttlingException',dict(message='Slow down.'),'exception')]
            if mode=='br-unmodeled':
                events=events[:1]+[frame('ModelStreamErrorException',dict(message='Interrupted.'),'error')]
            data=bytearray(b''.join(events))
            if mode=='br-crc':
                data[-1]^=1
            if mode=='br-prelude':
                data[10]^=1
            if mode=='br-truncated':
                data.pop()
            self.send_response(200)
            self.send_header('x-amzn-requestid','req-test')
            self.send_header('Content-Type','application/vnd.amazon.eventstream')
            self.end_headers()
            for i in range(0,len(data),13):
                self.wfile.write(data[i:i+13])
            return
        if self.path.startswith('/pi-'):
            mode=self.path.split('/')[1]
            assert self.path.endswith('/messages?debug=1')
            assert self.headers['Authorization']=='Bearer fixture' and self.headers['Accept']=='text/event-stream'
            assert payload['model']=='balanced' and set(payload)=={'model','context','options'}
            assert payload['options']==dict(sessionId='demo',toolChoice='auto',cacheRetention='long',reasoning='high')
            if mode in ('pi-http','pi-secret'):
                self.send_response(401)
                self.end_headers()
                message='Token expired' if mode=='pi-http' else 'Bearer fixture'
                self.wfile.write(json.dumps(dict(error=dict(message=message,code='unauthorized'))).encode())
                return
            msgs=payload['context']['messages']
            events=[dict(type='start')]
            reason='stop'
            if mode=='pi-ok' and msgs[-1]['role']=='user':
                events += [dict(type='thinking_start',contentIndex=0),
                           dict(type='thinking_delta',contentIndex=0,delta='draft'),
                           dict(type='thinking_end',contentIndex=0,content='final',redacted=True,contentSignature='sig'),
                           dict(type='toolcall_start',contentIndex=1,id='c1',toolName='echo'),
                           dict(type='toolcall_delta',contentIndex=1,delta='{"value":'),
                           dict(type='toolcall_end',contentIndex=1,toolCall=dict(type='toolCall',id='c1',name='echo',
                                arguments=dict(value='ping')))]
                reason='toolUse'
            else:
                if mode=='pi-ok':
                    assert msgs[-1]['role']=='toolResult'
                    thought=msgs[-2]['content'][0]
                    assert thought['thinking']=='final' and thought['redacted'] and thought['thinkingSignature']=='sig'
                events += [dict(type='text_start',contentIndex=0),dict(type='text_delta',contentIndex=0,delta='hi'),
                           dict(type='text_end',contentIndex=0,content='hello')]
            if mode!='pi-truncated':
                terminal=dict(type='done',reason=reason,usage=dict(input=5,cost=dict(total=.75)),
                              responseId='abc',responseModel='actual',providerThinkingLevel='high',rewrite=dict(changed=True))
                if mode=='pi-error':
                    terminal.update(type='error',reason='error',errorMessage='denied')
                events.append(terminal)
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
            self.end_headers()
            self.wfile.write(b'data: [DONE]\r\n\r\n'+b'\r\n\r\n'.join(b'data:'+json.dumps(e).encode() for e in events))
            return
        if self.path.endswith('/models/test:streamGenerateContent?alt=sse'):
            return self.gemini(payload)
        if self.path == '/azure/chat/completions':
            assert self.headers['Authorization']=='Bearer fixture' and not self.headers.get('api-key')
            assert payload['model']=='explicit' and payload['reasoning_effort']=='high'
            assert 'thinking' not in payload and 'prompt_cache_key' not in payload
            if payload['messages'][-1]['role']=='user':
                call=dict(index=0,id='one',type='function',function=dict(name='echo',arguments='{"value":"ping"}'))
                choice=dict(delta=dict(reasoning_content='work',tool_calls=[call]),finish_reason='tool_calls')
            else:
                assert next(m for m in payload['messages'] if m['role']=='assistant')['reasoning_content']=='work'
                assert payload['messages'][-1]['content']=='pong'
                choice=dict(delta=dict(content='done'),finish_reason='stop')
            self.send_response(200)
            self.send_header('Content-Type','text/event-stream')
            self.end_headers()
            self.wfile.write(('data: '+json.dumps(dict(choices=[choice]))+'\n\n').encode())
            return
        if self.path.startswith('/mistral') and self.path.endswith('/v1/chat/completions'):
            return self.mistral(payload)
        if self.path.split('?')[0].endswith('/responses'):
            return self.send_responses_stream(payload)
        if self.path.endswith('/v1/messages'):
            return self.messages(payload)
        if self.path.endswith('/chat/completions'):
            local = self.path == '/local/chat/completions'
            assert local or self.path == '/deepseek/chat/completions'
            assert self.headers['Authorization'] == ('Bearer override' if local else 'Bearer fixture')
            assert payload['model'] == 'shared' and ('thinking' in payload) != local
            if local:
                assert payload['messages'][-1]['content'] == [
                    {'type':'text','text':'before'},
                    {'type':'image_url','image_url':{'url':'data:image/png;base64,AQID'}},
                    {'type':'text','text':'after'}]
            else:
                assert payload['messages'][-1]['content']=='before(image omitted: model does not support images)after'
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.end_headers()
            part = dict(choices=[dict(delta=dict(content='ok'),finish_reason='stop')],
                        usage=dict(prompt_tokens=10, completion_tokens=2,
                                   prompt_tokens_details=dict(cached_tokens=3)))
            self.wfile.write(('data: '+json.dumps(part)+'\n\ndata: [DONE]\n\n').encode())
            return
        assert payload['hooked'] is True
        assert payload['model'] == 'deepseek-chat'
        assert payload['thinking']['type'] == 'enabled'
        second = any(m['role'] == 'tool' for m in payload['messages'])
        if self.path == '/history':
            msgs=payload['messages']
            assert [m['role'] for m in msgs]==['assistant','tool','tool','system','user'], msgs
            assert [t['id'] for t in msgs[0]['tool_calls']]==['call_18sufagk','call_item_two']
            assert [(m['tool_call_id'],m['content']) for m in msgs[1:3]]==[
                ('call_item_two','real\n(tool image omitted: model does not support images)'),('call_18sufagk','No result provided')]
            assert msgs[3]['content']=='held' and 'reasoning_content' not in msgs[0]
            second=False
        if self.path == '/empty' or (self.path == '/replace' and second):
            assert 'tools' not in payload or payload['tools'] == []
        else:
            names = [t['function']['name'] for t in payload['tools']]
            assert names == (['runtime_echo'] if self.path == '/replace' else ['echo'])
        assert self.headers['Authorization'] == ('Bearer fixture-two' if second else 'Bearer fixture-one')
        if second:
            assert any(m.get('tool_calls') for m in payload['messages'])
            assert next(m for m in payload['messages'] if m['role']=='tool')['content'] == 'pong'
        status = {'/error': 429, '/too-large': 413, '/bad-request': 400}.get(self.path, 200)
        error = status != 200
        self.send_response(status)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('x-request-id', 'redacted-fixture')
        self.end_headers()
        if error:
            self.wfile.write(b'{"error":{"message":"fixture-one secret prompt context_overflow 413"}}')
            return
        chunks = ([{'choices':[{'delta':{'content':'done'},'finish_reason':'stop'}]}, {'choices':[], 'usage':{'prompt_tokens':10,'prompt_cache_hit_tokens':3,'completion_tokens':2,'total_tokens':12,'completion_tokens_details':{'reasoning_tokens':0}}}] if second else [
            {'choices':[{'delta':{'reasoning_content':'think'}}]},
            {'choices':[{'delta':{'content':'checking'}}]},
            {'choices':[{'delta':{'tool_calls':[{'index':0,'id':'call-1','function':{'name':'echo','arguments':'{"value":'}}]}}]},
            {'choices':[{'delta':{'tool_calls':[{'index':0,'function':{'arguments':'"ping"}'}}]},'finish_reason':'tool_calls'}]},
        ])
        if self.path == '/replace' and not second:
            chunks[2]['choices'][0]['delta']['tool_calls'][0]['function']['name'] = 'runtime_echo'
        if self.path in ('/empty','/history'):
            chunks = [{'choices':[{'delta':{'content':'no tools'},'finish_reason':'stop'}]}]
        if self.path in ('/metadata', '/metadata-cancel', '/metadata-error', '/metadata-default'):
            reason = 'content_filter' if self.path == '/metadata-error' else 'length'
            chunks = [
                {'id':'', 'model':'deepseek-chat', 'choices':[]},
                {'id':'response-首', 'model':'', 'choices':[]},
                {'id':'response-later', 'model':'served-模型', 'choices':[{'delta':{'content':'metadata'}}]},
                {'id':'response-last', 'model':'served-later', 'choices':[{'delta':{}, 'finish_reason':reason}]},
                {'choices':[], 'usage':{'prompt_tokens':1,'completion_tokens':1,'total_tokens':2}},
            ]
            if self.path == '/metadata-default':
                chunks = [{'model':'deepseek-chat','choices':[{'delta':{'content':'default'},'finish_reason':'stop'}]}]
        if self.path == '/truncated':
            chunks = chunks[:1]
        for c in chunks:
            data = ('data: '+json.dumps(c)+'\r\n\r\n').encode()
            # Fragment across CRLF, UTF-8 and JSON token boundaries.
            for i in range(0,len(data),7):
                self.wfile.write(data[i:i+7])
                self.wfile.flush()
        self.wfile.write(b'data: [DONE]\n\n')

server = Server(('127.0.0.1',0),Handler)
threading.Thread(target=server.serve_forever,daemon=True).start()
try:
    base = f'http://127.0.0.1:{server.server_port}/'
    # Pi d5b3de22. One real model per ordinary provider/protocol pair.
    # Dedicated fixtures below and in catalog-session.py, vertex.py and radius.py
    # cover signed, composite-credential and provider-specific routes.
    server.cases=[
        ('ant-ling', 'Ling-2.6-1T', 'openai-completions'),
        ('anthropic', 'claude-fable-5', 'anthropic-messages'),
        ('baseten', 'deepseek-ai/DeepSeek-V4-Flash-0731', 'openai-completions'),
        ('cerebras', 'gpt-oss-120b', 'openai-completions'),
        ('deepseek', 'deepseek-flash', 'openai-completions'),
        ('fireworks', 'accounts/fireworks/models/deepseek-v4p1-flash', 'anthropic-messages'),
        ('fireworks', 'accounts/fireworks/models/glm-5p3', 'openai-completions'),
        ('google', 'deep-research-max-preview-04-2026', 'google-generative-ai'),
        ('groq', 'llama-3.1-8b-instant', 'openai-completions'),
        ('huggingface', 'deepseek-ai/DeepSeek-R1', 'openai-completions'),
        ('kimi-coding', 'k3', 'openai-completions'),
        ('meta', 'muse-ember-1.0', 'openai-responses'),
        ('minimax-cn', 'MiniMax-M2.7', 'anthropic-messages'),
        ('minimax', 'MiniMax-M2.7', 'anthropic-messages'),
        ('moonshotai-cn', 'kimi-k2.6', 'openai-completions'),
        ('moonshotai', 'kimi-k2.6', 'openai-completions'),
        ('nvidia', 'google/gemma-3-12b-it', 'openai-completions'),
        ('openai', 'gpt-4', 'openai-responses'),
        ('opencode-go', 'claude-haiku-5-5', 'anthropic-messages'),
        ('opencode-go', 'gemini-4-argon', 'google-generative-ai'),
        ('opencode-go', 'beam-free', 'openai-completions'),
        ('opencode-go', 'gpt-5.6-luna', 'openai-responses'),
        ('opencode', 'claude-fable-5', 'anthropic-messages'),
        ('opencode', 'gemini-3.5-flash', 'google-generative-ai'),
        ('opencode', 'beam-free', 'openai-completions'),
        ('opencode', 'gpt-5', 'openai-responses'),
        ('openrouter', 'anthropic/claude-fable-5', 'anthropic-messages'),
        ('openrouter', '~anthropic/claude-fable-latest', 'openai-completions'),
        ('qwen-token-plan-cn', 'deepseek-v3.2', 'openai-completions'),
        ('qwen-token-plan-individual', 'deepseek-v4-flash-0731', 'openai-completions'),
        ('qwen-token-plan', 'deepseek-v3.2', 'openai-completions'),
        ('together', 'deepseek-ai/DeepSeek-V4-Pro-0813', 'openai-completions'),
        ('vercel-ai-gateway', 'alibaba/qwen-3-14b', 'anthropic-messages'),
        ('xai', 'grok-4.3', 'openai-responses'),
        ('xiaomi-token-plan-ams', 'mimo-v2.6-flash', 'openai-completions'),
        ('xiaomi-token-plan-cn', 'mimo-v2.6-flash', 'openai-completions'),
        ('xiaomi-token-plan-sgp', 'mimo-v2.6-flash', 'openai-completions'),
        ('xiaomi', 'mimo-v2.6-flash', 'openai-completions'),
        ('zai-coding-cn', 'glm-4.6v', 'openai-completions'),
        ('zai', 'glm-4.7', 'openai-completions'),
    ]
    server.observed=[]
    matrix={name:dict(baseUrl=base+"matrix/"+name,headers={"x-verify":"provider"})
            for name,_,_ in server.cases}
    subprocess.run([sys.argv[1],json.dumps(dict(providers=matrix,cases=server.cases)),"matrix"],
                   check=True,timeout=30,env=dict(os.environ,NO_PROXY="*",no_proxy="*"))
    assert server.observed==server.cases
    with tempfile.TemporaryDirectory() as tmp:
        server.marker=os.path.join(tmp,'cancel')
        for case in ('force','conflict','timeout','deny','cap','partial','exhaust','cancel'):
            server.attempts=[]
            mode='retry-'+case
            env=dict(os.environ)
            env.pop('PANGU_LIVE_KEY',None)
            if case=='cancel':
                env['PG_TEST_BACKOFF_CANCEL']=server.marker
            subprocess.run([sys.argv[1],base+mode,mode],check=True,env=env,timeout=3)
            assert len(server.attempts)==(1 if case in ('deny','cap','partial','cancel') else 2),case
            assert len(set(server.attempts))==1
    server.replays={}
    server.hooks=0
    config=dict(providers=dict(typesafe=dict(baseUrl=base+'hooks')))
    subprocess.run([sys.argv[1],json.dumps(config),'inference-hooks'],check=True,timeout=8)
    assert server.hooks==2
    server.br_partial=0
    server.br_calls=0
    for mode in ('br-ok','br-retry','br-sign','br-bulk','br-padding','br-space','br-nul','br-crc','br-prelude','br-truncated','br-missing','br-length','br-stop','br-cancel','br-http','br-secret','br-retention','br-modeled','br-unmodeled'):
        env={k:v for k,v in os.environ.items() if not k.startswith('AWS_')}
        if mode=='br-sign':
            env.update(AWS_ACCESS_KEY_ID='fixture',AWS_SECRET_ACCESS_KEY='fixture-secret',AWS_SESSION_TOKEN='temporary')
        else:
            env.update(AWS_BEARER_TOKEN_BEDROCK='fixture')
        config=dict(providers={'amazon-bedrock':dict(baseUrl=base+mode,
            env=dict(HTTP_PROXY="http://127.0.0.1:1",NO_PROXY="127.0.0.1:"+str(server.server_port)))})
        subprocess.run([sys.argv[1],json.dumps(config),mode],check=True,timeout=10,env=env)
    assert server.br_partial==1  # never replay a broken event stream
    assert server.br_calls==4  # two retries, then tool use and final answer
    # Scoped provider env wins over ambient values for the same setting.
    for mode in ("br-sign","br-ok"):
        env={k:v for k,v in os.environ.items() if not k.startswith("AWS_")}
        local=dict(AWS_REGION="us-west-2")
        if mode=="br-sign":
            local.update(AWS_ACCESS_KEY_ID="fixture", AWS_SECRET_ACCESS_KEY="fixture-secret",
                         AWS_SESSION_TOKEN="temporary")
            env.update(AWS_ACCESS_KEY_ID="ambient",AWS_SECRET_ACCESS_KEY="wrong",AWS_SESSION_TOKEN="other")
        else:
            local.update(AWS_BEARER_TOKEN_BEDROCK="fixture")
            env.update(AWS_BEARER_TOKEN_BEDROCK="wrong")
        config=dict(providers={"amazon-bedrock":dict(baseUrl=base+mode,env=local)})
        subprocess.run([sys.argv[1],json.dumps(config),mode],check=True,timeout=10,env=env)
    for mode in ('pi-ok','pi-error','pi-truncated','pi-cancel','pi-http','pi-secret'):
        config=dict(providers=dict(radius=dict(baseUrl=base+mode+'///',apiKey='fixture')))
        subprocess.run([sys.argv[1],json.dumps(config),mode],check=True,timeout=10,
                       env=dict(os.environ,PI_CACHE_RETENTION='long'))
    claim = {'https://api.openai.com/auth':dict(chatgpt_account_id='fixture')}
    token = 'header.'+base64.urlsafe_b64encode(json.dumps(claim).encode()).decode()+'.signature'
    server.codex={}
    server.proxied=0
    for mode in ('codex','codex-none','codex-invalid','codex-quota','codex-delay','codex-timeout','codex-length','codex-cancel'):
        model=dict(id='test',reasoning=True,input=['text','image'],cost=dict(input=1,output=2))
        provider=dict(baseUrl=base+mode+('/codex/responses/' if mode=='codex-none' else '/codex'),
                      api='openai-codex-responses',models=[model],apiKey=token if mode!='codex-invalid' else 'bad')
        if mode=="codex-none":
            provider.update(baseUrl="http://fixture.invalid/codex-none/codex/responses/",
                            env=dict(HTTP_PROXY=base,NO_PROXY="fixture.invalid:81"))
        subprocess.run([sys.argv[1],json.dumps(dict(providers={'openai-codex':provider})),mode],
                       check=True,timeout=8)
    assert server.proxied==2
    assert server.codex=={'codex':3,'codex-none':2,'codex-quota':1,'codex-delay':1,'codex-timeout':1,'codex-length':1,'codex-cancel':1}
    for mode in ('responses','responses-length','responses-filtered','responses-grammar',
                 'responses-grammar-chat','responses-grammar-regex','responses-grammar-disabled','responses-grammar-conflict',
                 'responses-prefer','responses-prefer-union','responses-require','responses-require-disabled'):
        model = dict(id='test',reasoning=True,input=['text','image'])
        model['compat']=dict(supportsOpenAIGrammarTools='disabled' not in mode,
                             supportsStrictMode=mode!='responses-require-disabled')
        api='openai-completions' if mode=='responses-grammar-chat' else 'openai-responses'
        provider = dict(baseUrl=base+mode+'/v1',api=api,models=[model],apiKey='fixture')
        subprocess.run([sys.argv[1],json.dumps(dict(providers=dict(openai=provider))),mode],
                       check=True,timeout=10)
    azure_env = {k:v for k,v in os.environ.items() if not k.startswith('AZURE_OPENAI_')}
    azure_env['AZURE_OPENAI_API_KEY'] = 'fixture'
    subprocess.run([sys.argv[1],'{}','azure-missing'],env=azure_env,check=True,timeout=10)
    azure_env.update(AZURE_OPENAI_BASE_URL=base+'azure/', AZURE_OPENAI_DEPLOYMENT_NAME_MAP='gpt-5=ignored',
                     AZURE_OPENAI_API_VERSION='ignored')
    subprocess.run([sys.argv[1],'{}','azure'],env=azure_env,check=True,timeout=10)
    subprocess.run([sys.argv[1],'{}','azure-unicode'],env=azure_env,check=True,timeout=10)
    subprocess.run([sys.argv[1],'{}','azure-chat'],env=azure_env,check=True,timeout=10)
    override = dict(azure=dict(modelOverrides={'gpt-5':dict(compat=dict(supportsStrictMode=False))}))
    subprocess.run([sys.argv[1],json.dumps(dict(providers=override)),'azure-compat'],
                   env=dict(azure_env,AZURE_OPENAI_BASE_URL=base+'azure/compat'),check=True,timeout=10)
    for mode in ('mistral','mistral-length','mistral-error','mistral-timeout'):
        model = dict(id='test',reasoning=True,input=['text','image'])
        provider = dict(baseUrl=base+mode,api='mistral-conversations',models=[model],apiKey='fixture')
        subprocess.run([sys.argv[1],json.dumps(dict(providers=dict(mistral=provider))),mode],
                       check=True,timeout=10)
    for mode in ('gemini','gemini-blocked'):
        model = dict(id='test',reasoning=True,input=['text','image'])
        provider = dict(baseUrl=base+mode,api='google-generative-ai',models=[model],apiKey='fixture')
        subprocess.run([sys.argv[1],json.dumps(dict(providers=dict(google=provider))),mode],
                       check=True,timeout=10)
    for mode in ('copilot','anthropic','anthropic-cancel','anthropic-truncated'):
        rates = dict(input=1,output=3,cacheRead=0.5,cacheWrite=2)
        model = dict(id='test',reasoning=True,maxTokens=4096,input=['text','image'],cost=rates)
        provider = dict(baseUrl=base+mode+'/v1',api='anthropic-messages',models=[model],apiKey='fixture')
        subprocess.run([sys.argv[1],json.dumps(dict(providers={'github-copilot' if mode=='copilot' else 'anthropic':provider})),mode],
                       check=True,timeout=10)
    assert set(server.replays)=={'anthropic','responses','gemini'}
    for requests in server.replays.values():
        assert len(requests)==3 and requests[0]==requests[1] and requests[2]!=requests[1]
    providers = {}
    for name in ('deepseek', 'local'):
        cost = dict(input=1, output=1, cacheRead=1, cacheWrite=0,
                    tiers=[dict(inputTokensAbove=9 if name == 'local' else 10,
                                input=2, output=2, cacheRead=1, cacheWrite=0)])
        model = dict(id='shared', input=['text','image'] if name=='local' else ['text'],
                     contextWindow=8192, maxTokens=512, cost=cost)
        if name == 'local':
            model['baseUrl'] = base + name + '/'
        providers[name] = dict(baseUrl=base+'deepseek', api='openai-completions',
                               apiKey='$PANGU_CATALOG_TEST', models=[model])
    subprocess.run([sys.argv[1],json.dumps(dict(providers=providers)),'catalog'],
                   env=dict(os.environ,PANGU_CATALOG_TEST='fixture'),check=True,timeout=10)
    for case in ['ok','history','cancel','deny','error','truncated','replace','empty','too-large','bad-request','metadata','metadata-default','metadata-cancel','metadata-error']:
        url = f'http://127.0.0.1:{server.server_port}/'+case
        subprocess.run([sys.argv[1],url,case],check=True,timeout=10)
finally:
    server.shutdown()
