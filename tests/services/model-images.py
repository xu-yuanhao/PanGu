"""Exercise file plugin installation, catalog profile, codec and wire conversion."""
import base64
import http.server
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import threading
import zlib


def chunk(tag, body):
    return struct.pack('>I',len(body))+tag+body+struct.pack('>I',zlib.crc32(tag+body))


class Peer(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == '/chat/completions'
        req = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        self.server.turn += 1
        if self.server.turn == 1:
            calls = [dict(id='img'+str(i),index=i,type='function',
                          function=dict(name='read',arguments=json.dumps(dict(path='test.png'))))
                     for i in range(2)]
            choice = dict(delta=dict(tool_calls=calls),finish_reason='tool_calls')
        else:
            results = [m for m in req['messages'] if m['role']=='tool']
            assert [m['tool_call_id'] for m in results] == ['img0','img1']
            if self.server.omit:
                assert all('Image omitted' in m['content'] for m in results)
                assert req['messages'][-1]['role'] == 'tool'
            else:
                assert all('displayed at 60x30' in m['content'] for m in results)
                assert [m['role'] for m in req['messages'][-3:]] == ['tool','tool','user']
                parts = req['messages'][-1]['content']
                assert len(parts) == 3 and parts[0]['text'] == 'Attached image(s) from tool result:'
                for part in parts[1:]:
                    url = part['image_url']['url']
                    assert url.startswith('data:image/png;base64,')
                    data = base64.b64decode(url.split(',')[1],validate=True)
                    assert struct.unpack('>II',data[16:24]) == (60,30)
            choice = dict(delta=dict(content='ok'),finish_reason='stop')
        self.send_response(200)
        self.send_header('Content-Type','text/event-stream')
        self.end_headers()
        self.wfile.write(('data: '+json.dumps(dict(choices=[choice]))+'\n\ndata: [DONE]\n\n').encode())


with tempfile.TemporaryDirectory() as folder, http.server.HTTPServer(('127.0.0.1',0), Peer) as server:
    png = b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>2I5B',240,120,8,2,0,0,0))
    png += chunk(b'IDAT',zlib.compress(bytes(721*120)))+chunk(b'IEND',b'')
    (Path(folder)/'test.png').write_bytes(png)
    thread = threading.Thread(target=server.serve_forever,daemon=True)
    thread.start()
    try:
        for server.omit in (False,True):
            server.turn = 0
            resize = dict(maxWidth=100,maxHeight=30,maxBytes=4 if server.omit else 2048)
            override = dict(inputLimits=dict(images=dict(resize=resize)))
            provider = dict(baseUrl=f'http://127.0.0.1:{server.server_port}',apiKey='fixture',
                            modelOverrides={'deepseek-flash':override})
            config = json.dumps(dict(providers=dict(deepseek=provider)))
            subprocess.run([sys.argv[1],config,'images',folder],check=True,timeout=10)
            assert server.turn == 2
    finally:
        server.shutdown()
        thread.join()
