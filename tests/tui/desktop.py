"""U07 interactive desktop check. Requires only Python 3 and a product test build."""
import argparse
import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import platform
import shutil
import struct
import subprocess
import tempfile
import threading
import zlib


def image():
    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data))

    header = struct.pack('>IIBBBBB', 200, 100, 8, 2, 0, 0, 0)
    row = b'\0' + b'\xff\x30\x10' * 100 + b'\x10\x60\xff' * 100
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', zlib.compress(row*100)) + chunk(b'IEND', b'')
    return base64.b64encode(png).decode()


class LocalReply(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        with self.server.lock:
            self.server.calls += 1
            number = self.server.calls
        if number == 2 and not self.server.input_only:
            self.server.done.wait(45)
            return
        text = '盘古复制 OK' if number == 1 else '恢复成功 OK'
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.end_headers()
        for part in (text, ''):
            chunk = dict(id='local', model=request['model'], choices=[
                dict(index=0, delta={'content': part}, finish_reason=None if part else 'stop')])
            self.wfile.write(('data: ' + json.dumps(chunk) + '\n\n').encode())
        self.wfile.write(b'data: [DONE]\n\n')


def run(build, root, check, input_only):
    windows = os.name == 'nt'
    cli = build/'src/agent'/('pangu_agent_cli.exe' if windows else 'pangu_agent_cli')
    service = build/'src/services'
    demo = next((p for p in service.glob('*pangu_services_ui_demo.*')
                 if p.suffix in ('.so', '.dylib', '.dll')), None)
    session = build/'pangu_tui_session_test'
    if not cli.is_file() or (not input_only and (not demo or (not windows and not session.is_file()))):
        raise SystemExit(f'Missing CLI, ui-demo or session test in {build}')
    env = dict(os.environ, PANGU_TUI_ALT_SCREEN='1', DEEPSEEK_API_KEY='local-only',
               PANGU_MODEL='', NO_PROXY='127.0.0.1', no_proxy='127.0.0.1')
    if windows:
        env['PATH'] = r'C:\msys64\ucrt64\bin;' + env['PATH']
    arch = platform.machine().lower()
    trusted = root/'trusted'
    trusted.mkdir()
    catalog = trusted/'extensions.json'
    if not input_only:
        pkg = trusted/'packages/ui-demo'
        pkg.mkdir(parents=True)
        shutil.copyfile(demo, pkg/'module.bin')
        manifest = dict(name='ui-demo', version='1', entry='module.bin', abi=5,
                        platform=platform.system().lower(),
                        arch={'amd64': 'x86_64', 'arm64': 'aarch64'}.get(arch, arch))
        (pkg/'pangu.json').write_text(json.dumps(manifest))
        catalog.write_text(json.dumps([dict(name='ui-demo', enabled=True, builtin=False)]))
    user = root/'user'
    user.mkdir()
    print(platform.system(), platform.release(), arch, env.get('TERM_PROGRAM', env.get('TERM', '')))
    args = [cli, 'create', root/'desktop.jsonl', '--agent-dir', user,
            '--cwd', root, '--extensions-dir', trusted]
    with ThreadingHTTPServer(('127.0.0.1', 0), LocalReply) as server:
        server.input_only = input_only
        server.calls = 0
        server.lock = threading.Lock()
        server.done = threading.Event()
        env['PANGU_DEEPSEEK_ENDPOINT'] = f'http://127.0.0.1:{server.server_port}/v1/chat/completions'
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            if check:
                subprocess.run(args, cwd=root, env=env, check=True, stdout=subprocess.DEVNULL)
                print('CLI and extension package prepared. Desktop interaction not tested.')
                return
            subprocess.run([*args, '--tui'], cwd=root, env=env, check=True)
        finally:
            server.done.set()
            server.shutdown()
        if input_only:
            print('Local requests:', server.calls, '(expected 1 after one explicit Enter)')
            return
        print('Local requests:', server.calls, '(expected 3). Extension removed:',
              json.loads(catalog.read_text()) == [], flush=True)
    if not windows:
        env['PG_TEST_IMAGE'] = image()
        subprocess.run([session, root/'image.jsonl', 'create'], cwd=root, env=env, check=True)
    print('Desktop session exited. Verify shell echo and cursor.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--check', action='store_true', help='non-interactive startup only')
    parser.add_argument('--input-only', action='store_true', help='skip extension and image checks')
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='pangu-u07-') as folder:
        run(options.build.resolve(), Path(folder).resolve(), options.check, options.input_only)
