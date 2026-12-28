"""Exercise the packaged curl and decoder with known and damaged streams."""
import ctypes
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import ssl
import subprocess
import tempfile
import sys
import threading

arch = sys.argv[1]
if arch == 'native':
    cmd = [Path(sys.argv[2]).resolve(strict=True)]
else:
    qemu, loader = {
        'arm64': ('qemu-aarch64', 'ld-musl-aarch64.so.1'),
        'arm32': ('qemu-arm', 'ld-musl-armhf.so.1'),
    }[arch]
    b = Path(__file__).resolve().parents[3] / 'build/p1full' / arch
    sysroot = b / 'sysroot'
    cmd = [qemu, sysroot/'lib'/loader, '--library-path',
           f'{sysroot}/usr/lib:{sysroot}/lib', sysroot/'usr/bin/curl']
payload = bytes(range(256)) * 2048
zstd = ctypes.CDLL('libzstd.so.1')
zstd.ZSTD_compress.restype = ctypes.c_size_t
buf = ctypes.create_string_buffer(len(payload))
size = zstd.ZSTD_compress(buf, len(buf), payload, len(payload), 3)
if not 0 < size < len(buf):
    raise RuntimeError('fixture compression failed')


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        body = buf.raw[:size] if self.path == '/valid' else b'invalid zstd'
        self.send_response(200)
        self.send_header('Content-Encoding', 'zstd')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def check_body(server, scheme, options):
    port = server.server_port
    for case in ('valid', 'invalid'):
        url = f'{scheme}://127.0.0.1:{port}/{case}'
        result = subprocess.run([*cmd, '-q', '-sS', '--noproxy', '*', *options,
                                 '--compressed', url], capture_output=True, timeout=15)
        if case == 'valid':
            if result.returncode:
                print(result.stderr.decode(errors="replace"), file=sys.stderr)
                if result.returncode == 60 and options:
                    subprocess.run(["openssl", "x509", "-in", options[-1], "-noout", "-dates"])
                    subprocess.run(["date", "-u"])
            result.check_returncode()
            if result.stdout != payload:
                raise RuntimeError('decoded body differs')
        elif result.returncode != 61:
            raise RuntimeError(f'expected bad encoding, got {result.returncode}')


with tempfile.TemporaryDirectory() as temp:
    cert, key = Path(temp)/'cert.pem', Path(temp)/'key.pem'
    subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                    '-keyout', key, '-out', cert, '-days', '1', '-subj', '/CN=localhost',
                    '-addext', 'subjectAltName=IP:127.0.0.1'], check=True, capture_output=True)
    for scheme in ('http', 'https'):
        with HTTPServer(('127.0.0.1', 0), Handler) as server:
            options = []
            if scheme == 'https':
                ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
                ctx.load_cert_chain(cert, key)
                server.socket = ctx.wrap_socket(server.socket, server_side=True)
                options = ['--cacert', cert]
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                check_body(server, scheme, options)
                if scheme == 'https':
                    port = server.server_port
                    for host, trust in [('localhost', cert),
                                        ('127.0.0.1', '/etc/ssl/certs/ca-certificates.crt')]:
                        result = subprocess.run([
                            *cmd, '-q', '--noproxy', '*', '--cacert', trust,
                            '--resolve', f'localhost:{port}:127.0.0.1',
                            f'https://{host}:{port}/valid'], capture_output=True, timeout=15)
                        if result.returncode != 60:
                            raise RuntimeError(f'expected certificate rejection, got {result.returncode}')
            finally:
                server.shutdown()
print(arch, 'HTTP(S) Zstd decode, corrupt response and TLS rejection passed')
