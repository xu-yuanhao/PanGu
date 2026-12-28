"""Validate the packaged Linux libcurl against a local TLS server with a test CA."""
import argparse
from contextlib import ExitStack
import http.server
import json
import os
from pathlib import Path
import re
import select
import ssl
import subprocess as sp
import sys
import tempfile
import threading
import time

from run import command

ROOT = Path(__file__).resolve().parents[3]


def openssl(*args, cwd):
    sp.run(['openssl', *args], cwd=cwd, check=True, stdout=sp.DEVNULL,
           stderr=sp.DEVNULL)


def tls_server(tmp):
    openssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
            '-subj', '/CN=PanGu TLS probe CA', '-keyout', 'ca.key',
            '-out', 'ca.pem', '-addext', 'basicConstraints=critical,CA:TRUE',
            cwd=tmp)
    openssl('req', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=10.0.2.2',
            '-keyout', 'server.key', '-out', 'server.csr',
            '-addext', 'subjectAltName=IP:10.0.2.2', cwd=tmp)
    openssl('x509', '-req', '-in', 'server.csr', '-CA', 'ca.pem', '-CAkey',
            'ca.key', '-CAcreateserial', '-out', 'server.pem', '-days', '1',
            '-copy_extensions', 'copy', cwd=tmp)

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            body = b'pangu-tls-probe\n'
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, fmt, *args):
            pass

    server = http.server.HTTPServer(('127.0.0.1', 0), Handler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(tmp/'server.pem', tmp/'server.key')
    server.socket = context.wrap_socket(server.socket, server_side=True)
    thread = threading.Thread(target=server.serve_forever, args=(0.05,), daemon=True)
    thread.start()
    return server


def native_probe(binary):
    """Check the actual packaged transport, including OpenSSL config loading."""
    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        server = tls_server(tmp)
        stack.callback(server.server_close)
        stack.callback(server.shutdown)
        conf = tmp / 'openssl.cnf'
        # TLS 1.2 with an ECDSA-only policy cannot use the RSA test identity.
        conf.write_text('openssl_conf=init\n[init]\nssl_conf=policy\n[policy]\n'
                        'system_default=limits\n[limits]\n'
                        'CipherString=ECDHE-ECDSA-AES256-GCM-SHA384\n')
        results = {}
        for case, code in [('trusted', 0), ('untrusted', 60), ('host-mismatch', 60),
                           ('tls12', 0), ('config', 35)]:
            host = '10.0.2.3' if case == 'host-mismatch' else '10.0.2.2'
            args = [binary, '-q', '-sS', '--noproxy', '*', '--max-time', '10',
                    '--connect-to', f'{host}:443:127.0.0.1:{server.server_port}',
                    f'https://{host}/']
            if case != 'untrusted':
                args.extend(['--cacert', tmp / 'ca.pem'])
            if case in ('tls12', 'config'):
                args.extend(['--tls-max', '1.2'])
            env = dict(PATH=os.environ['PATH'], HOME=str(tmp),
                       LD_LIBRARY_PATH=str(binary.parent.parent / 'lib'))
            if case == 'config':
                env['OPENSSL_CONF'] = str(conf)
            result = sp.run(args, env=env, capture_output=True, timeout=12)
            if result.returncode != code or (not code and result.stdout != b'pangu-tls-probe\n'):
                raise RuntimeError(case, result.returncode, result.stderr)
            results[case] = result.returncode
        print(json.dumps(results))


def probe(arch):
    if arch not in ('arm32', 'arm64'):
        raise ValueError(arch)
    with ExitStack() as stack:
        tmp = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        server = tls_server(tmp)
        stack.callback(server.shutdown)
        disk = tmp/'guest.img'
        sp.run(['cp', '--sparse=always', ROOT/'build/p1full'/arch/'full.ext2', disk],
               check=True)
        result = sp.run(['/usr/sbin/debugfs', '-w', '-f', '-', disk],
                        input=f'write "{tmp}/ca.pem" /root/tls-ca.pem\n',
                        text=True, capture_output=True, check=True)
        if len(result.stderr.splitlines()) > 1:
            raise RuntimeError(result.stderr)
        vm = sp.Popen(command(arch, 256, disk), stdin=sp.PIPE, stdout=sp.PIPE,
                      stderr=sp.STDOUT)
        stack.callback(vm.wait)
        stack.callback(vm.kill)
        buf = bytearray()

        def send(s):
            vm.stdin.write((s+'\n').encode())
            vm.stdin.flush()

        def expect(pattern, deadline):
            while True:
                m = re.search(pattern, bytes(buf), re.M)
                if m:
                    del buf[:m.end()]
                    return m
                left = deadline-time.monotonic()
                if left <= 0 or not select.select([vm.stdout], [], [], left)[0]:
                    raise TimeoutError(pattern, bytes(buf[-500:]))
                block = os.read(vm.stdout.fileno(), 8192)
                if not block:
                    raise EOFError(pattern)
                buf.extend(block)

        start = time.monotonic()
        limit = start+180
        expect(rb'Memory: \d+K/262144K available', limit)
        expect(rb'login: ', limit)
        send('root')
        expect(rb'^# ', limit)
        url = f'https://10.0.2.2:{server.server_port}/probe'
        send(f'/usr/bin/curl -fsS --max-time 20 --cacert /root/tls-ca.pem "{url}" -o /tmp/tls.out; echo TLS-$?; cat /tmp/tls.out')
        trusted = expect(rb'^TLS-(\d+)\r?$', time.monotonic()+35)[1]
        if trusted != b'0':
            raise ValueError('trusted TLS probe failed', trusted)
        expect(rb'^pangu-tls-probe\r?$', time.monotonic()+5)
        send(f'/usr/bin/curl -fsS --max-time 20 "{url}" -o /tmp/tls-untrusted.out; echo UNTRUSTED-$?')
        untrusted = expect(rb'^UNTRUSTED-(\d+)\r?$', time.monotonic()+35)[1]
        if untrusted == b'0':
            raise ValueError('untrusted TLS probe unexpectedly succeeded')
        row = dict(arch=arch, boot_seconds=time.monotonic()-start,
                   trusted_status=int(trusted), untrusted_status=int(untrusted),
                   verification='local CA trusted; untrusted default CA rejected')
        print(json.dumps(row), flush=True)
        send('sync; reboot -f')
        vm.wait(timeout=5)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('arch', choices=('arm32', 'arm64', 'native'))
    parser.add_argument('--curl', type=Path)
    args = parser.parse_args()
    if args.arch == 'native':
        if not args.curl:
            parser.error('native requires --curl')
        native_probe(args.curl.resolve(strict=True))
    else:
        probe(args.arch)
