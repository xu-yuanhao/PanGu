"""Test the private curl's IDNA conversion and public suffix cookie policy and Brotli offline."""
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
import subprocess
import sys
import threading


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        if self.path == '/br':
            # BrotliEncoderCompress(6, 22, GENERIC, b'Brotli response.' * 256)
            self.send_header('Content-Encoding', 'br')
            self.end_headers()
            self.wfile.write(bytes.fromhex('1bff0f00c4636c5d6339c37b4a29295b1eab2153eb6304550f0008'))
            return
        if self.path == '/set':
            self.send_header('Set-Cookie', 'private=1; Domain=co.uk; Path=/')
            self.send_header('Set-Cookie', 'shared=1; Domain=example.co.uk; Path=/')
        self.end_headers()
        self.wfile.write(f"{self.headers['Host']}|{self.headers.get('Cookie', '')}\n".encode())


with HTTPServer(('127.0.0.1', 0), Handler) as server:
    threading.Thread(target=server.serve_forever, daemon=True).start()
    port = server.server_port
    cmd = [sys.argv[1], '-q', '-fsS', '--noproxy', '*', '--cookie', '',
           '--connect-to', f'::127.0.0.1:{port}',
           'http://bücher.example.co.uk/set', 'http://other.example.co.uk/check',
           'http://unrelated.co.uk/check']
    try:
        body = subprocess.check_output([cmd[0], '-q', '-fsS', '--noproxy', '*', '--compressed',
                                        f'http://127.0.0.1:{port}/br'], timeout=15)
        if body != b'Brotli response.' * 256:
            raise RuntimeError('invalid Brotli response')
        data = subprocess.check_output(cmd, env={**os.environ, 'LC_ALL': 'C.UTF-8'}, timeout=15)
    finally:
        server.shutdown()
    if data != (b'xn--bcher-kva.example.co.uk|\nother.example.co.uk|shared=1\n'
                b'unrelated.co.uk|\n'):
        raise RuntimeError('unexpected IDNA or public suffix handling', data)
