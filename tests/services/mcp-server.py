"""Deterministic MCP stdio peer: protocol assertions run in a real child."""
import json
import os
import pathlib
import signal
import subprocess
import sys
import time

mode, directory = sys.argv[1:]
root = pathlib.Path(directory)
if mode == 'normal':
    assert pathlib.Path.cwd().samefile(root)
    assert os.environ['PANGU_MCP_FIXTURE'] == 'controlled'
    assert 'PANGU_MCP_INHERITED' not in os.environ
log = root / (mode + '.jsonl')
(root / (mode + '.pid')).write_text(str(os.getpid()))
if mode == 'stubborn':
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    child = subprocess.Popen([sys.executable, '-c',
        'import signal,time,pathlib,sys;signal.signal(signal.SIGTERM,signal.SIG_IGN);'
        'time.sleep(1.5);pathlib.Path(sys.argv[1]).write_text("leaked");time.sleep(30)',
        str(root / 'escaped')], stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    (root / 'grandchild.pid').write_text(str(child.pid))

def send(value):
    data = (json.dumps(value, ensure_ascii=False) + '\r\n').encode()
    # Force fragmented UTF-8 and NDJSON across transport reads.
    for i in range(0, len(data), 7):
        os.write(1, data[i:i + 7])

def reply(mid, value):
    send({'jsonrpc': '2.0', 'id': mid, 'result': value})

names = ['echo', 'wait', 'rpc_error', 'tool_error', 'structured', 'bad_result', 'drop', 'image']
initialized = False
for line in sys.stdin:
    message = json.loads(line)
    with log.open('a') as f:
        f.write(json.dumps(message) + '\n')
    method, mid = message.get('method'), message.get('id')
    if method == 'initialize':
        assert message['params']['clientInfo']['name'] == 'PanGu'
        capabilities = message['params']['capabilities']
        assert capabilities in ({}, {'roots': {}})
        assert message['params']['protocolVersion'] == '2025-11-25'
        if mode == 'init-timeout':
            continue
        if mode == 'init-invalid':
            reply(mid, {'protocolVersion': '2025-11-25'})
            continue
        version = '1999-01-01' if mode == 'bad-version' else '2024-11-05'
        reply(mid, {'protocolVersion': version, 'capabilities': {'tools': {}, 'resources': {}},
                    'serverInfo': {'name': 'fixture', 'version': '1'},
                    'instructions': 'fixture only'})
        os.write(2, b'fixture stderr not protocol\n' * 10000)
    elif method == 'notifications/initialized':
        initialized = True
        if 'roots' in capabilities:
            send({'jsonrpc': '2.0', 'id': 'roots', 'method': 'roots/list'})
            send({'jsonrpc': '2.0', 'method': 'notifications/tools/list_changed'})
    elif mid == 'roots':
        assert message['result'] == {'roots': [{'uri': 'file:///workspace', 'name': 'workspace'}]}
    elif method == 'resources/list':
        cursor = message['params'].get('cursor')
        if cursor == 'bad':
            reply(mid, {'resources': [{'name': 'missing uri'}]})
        elif cursor == '2':
            reply(mid, {'resources': [{'uri': 'file:///b'}], 'nextCursor': None})
        else:
            reply(mid, {'resources': [{'uri': 'file:///a', 'name': 'a'}], 'nextCursor': '2'})
    elif method == 'resources/templates/list':
        reply(mid, {'resourceTemplates': [{'uriTemplate': 'repo://{owner}/{repo}'}], 'nextCursor': 'repeat'})
    elif method == 'resources/read':
        uri = message['params']['uri']
        item = {'uri': uri}
        if uri == 'file:///a':
            item['text'] = 'hello'
        reply(mid, {'contents': [item]})
    elif method == 'tools/list':
        assert initialized
        if mode == 'list-invalid':
            reply(mid, {'tools': [{'name': 'missing schema'}]})
            continue
        cursor = message.get('params', {}).get('cursor')
        if mode == 'repeat-cursor':
            reply(mid, {'tools': [], 'nextCursor': 'same'})
            continue
        if mode == 'duplicate':
            reply(mid, {'tools': [{'name': 'echo', 'inputSchema': {}}] * 2})
            continue
        selected = names[:4] if cursor is None else names[4:]
        assert cursor is None or cursor == '第二页'
        tools = [{'name': name, 'description': 'MCP 测试 ' + name,
                  'inputSchema': {'type': 'object', 'properties': {'text': {'type': 'string'}},
                                  'additionalProperties': False}} for name in selected]
        if cursor is not None:
            tools[0].update(outputSchema={'type': 'object'}, annotations={'readOnlyHint': True},
                            _meta={'example/id': '元数据'})
        reply(mid, {'tools': tools, 'nextCursor': '第二页' if cursor is None else ''})
    elif method == 'tools/call':
        assert initialized
        name = message['params']['name']
        if name == 'echo' and message['params']['arguments'].get('text') == 'progress':
            assert message['params']['_meta']['progressToken'] == mid
            for token, value in [(mid-1, 1), (mid, 'bad'), (mid, 1), (mid, 2)]:
                if token == mid and isinstance(value, int):
                    time.sleep(0.6)
                send({'jsonrpc': '2.0', 'method': 'notifications/progress',
                      'params': {'progressToken': token, 'progress': value}})
            time.sleep(0.6)
        if name == 'wait':
            continue
        if name == 'drop':
            os._exit(0)
        if name == 'rpc_error':
            send({'jsonrpc': '2.0', 'id': mid,
                  'error': {'code': 1234, 'message': 'fixture RPC error', 'data': {'retryable': False}}})
        elif name == 'tool_error':
            reply(mid, {'content': [{'type': 'text', 'text': 'fixture tool error'}], 'isError': True})
        elif name == 'structured':
            reply(mid, {'structuredContent': [1, None, '结构化']})
        elif name == 'bad_result':
            reply(mid, {'content': 'not an array'})
        elif name == 'image':
            reply(mid, {'content': [{'type': 'image', 'mimeType': 'image/png', 'data': 'aGVsbG8='},
                                   {'type': 'resource', 'resource': {'uri': 'fixture://text', 'text': 'resource text'}},
                                   {'type': 'audio', 'mimeType': 'audio/wav', 'data': 'YXVk'},
                                   {'type': 'resource_link', 'name': 'a.txt', 'uri': 'file:///a.txt'},
                                   {'type': 'resource', 'resource': {'uri': 'file:///b.png', 'mimeType': 'image/png', 'blob': 'Yw=='}},
                                   {'type': 'resource', 'resource': {'uri': 'file:///d.bin', 'blob': 'ZA=='}},
                                   {'type': 'unknown'}]})
        else:
            assert name == 'echo'
            # Ignore malformed lines/unknown responses/notifications; still accept real response.
            os.write(1, b'not json\n' + b'x' * 9000 + b'\n\n')
            send({'jsonrpc': '2.0', 'id': 999999, 'result': {}})
            send({'jsonrpc': '2.0', 'method': 'notifications/progress', 'params': {'progress': 1}})
            reply(mid, {'content': [{'type': 'text', 'text': message['params']['arguments'].get('text', '你好 MCP')}],
                        'structuredContent': {'ok': True}})
    elif method == 'notifications/cancelled':
        # Late reply must not become the next request's result.
        reply(message['params']['requestId'], {'content': [{'type': 'text', 'text': 'late cancelled reply'}]})
if mode == 'stubborn':
    while True:
        time.sleep(1)
