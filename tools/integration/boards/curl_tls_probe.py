"""Validate the patched ARM libcurl against a local TLS server with a test CA."""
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
    parser.add_argument('arch', choices=('arm32', 'arm64'))
    args = parser.parse_args()
    probe(args.arch)
