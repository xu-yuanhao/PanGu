"""Optional Linux desktop test. Run with the product build directory as argv[1].
Requires Kitty with kitten, Xvfb, xclip and Pillow. Never use the desktop clipboard.
"""
import base64
from contextlib import contextmanager
import io
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import sys
import tempfile
import threading
import time

from PIL import Image, ImageChops, ImageGrab
from product import Handler, ThreadingHTTPServer, requests


class Provider(Handler):
    started = threading.Event()

    def do_POST(self):
        if not self.started.is_set():
            self.started.set()
            time.sleep(5)  # first request stays pending until Ctrl+C
            return
        super().do_POST()


@contextmanager
def process(*args, **options):
    with sp.Popen(args, **options) as child:
        try:
            yield child
        finally:
            child.terminate()


def pixels():
    image = ImageGrab.grab(xdisplay=os.environ['DISPLAY']).convert('RGB')
    red, green, _ = image.split()
    return ImageChops.subtract(red, green).point(lambda v: 255 if v > 200 else 0).getbbox()


def rc(*args, data=None):
    return sp.check_output(['kitten', '@', '--to', sock, *args], input=data, timeout=4).decode()


def expect(text):
    for _ in range(50):
        page = rc('get-text')
        if text in page:
            return page
        time.sleep(.08)
    raise AssertionError((text, page[-500:]))


def send(text, expected):
    rc('send-text', '--stdin', data=text.encode())
    return expect(expected)


@contextmanager
def terminal(*args):
    with process('kitty', '-c', 'NONE', '-o', 'allow_remote_control=socket-only',
                 '-o', 'clipboard_control=write-clipboard', '--listen-on', sock,
                 *args) as child:
        for _ in range(100):
            if Path(sock[5:]).exists():
                break
            time.sleep(.05)
        expect('Current leaf:')
        yield child


def preview():
    buf = io.BytesIO()
    Image.new('RGB', (200, 100), 'red').save(buf, format='PNG')
    os.environ['PG_TEST_IMAGE'] = base64.b64encode(buf.getvalue()).decode()
    with terminal(build/'pangu_tui_session_test', root/'image.jsonl', 'create'):
        send('/image\r', 'Image preview')
        time.sleep(.3)
        x, y, right, bottom = pixels()
        print('Kitty preview', right-x, bottom-y, flush=True)
        assert abs((right-x)/(bottom-y) - 2) < .1
        send('\x1b', 'Current leaf:')
        time.sleep(.3)
        assert pixels() is None
    del os.environ['PG_TEST_IMAGE']


def product():
    pkg = root/'trusted/packages/ui-demo'
    pkg.mkdir(parents=True)
    shutil.copyfile(build/'src/services/libpangu_services_ui_demo.so', pkg/'module.bin')
    manifest = dict(name='ui-demo', version='1', entry='module.bin', abi=5,
                    platform='linux', arch=platform.machine().lower())
    (pkg/'pangu.json').write_text(json.dumps(manifest))
    (root/'user').mkdir()
    with terminal(build/'src/agent/pangu_agent_cli', 'create', root/'会话 1.jsonl',
                  '--agent-dir', root/'user', '--extensions-dir', root/'trusted',
                  '--cwd', root, '--tui') as child:
        send('/extensions install ui-demo\r', 'Choose a color')
        send('\x1b[B', '> Blue')
        send('\r', 'Send a message?')
        send('y', 'Enter a message')
        send('中文消息\r', 'Notice ui-demo/: 中文消息')
        send('/ui-demo\r', 'UI demo ready')
        send('/extensions reload\r', 'Choose a color')
        send('\x03', 'Panel ui-demo')
        send('/extensions remove ui-demo\r', '/extensions remove ui-demo')
        time.sleep(.4)
        assert 'Panel ui-demo' not in rc('get-text')
        for width in (44, 110):
            rc('resize-os-window', '--width', str(width), '--height', '25')
            time.sleep(.4)
            assert json.loads(rc('ls'))[0]['tabs'][0]['windows'][0]['columns'] == width
        rc('send-text', '--stdin', data=b'cancel me\r')
        assert Provider.started.wait(4)
        send('\x03', '[cancelled]')
        send('ping\r', 'fixture 中文 ok')
        send('/copy\r', 'Copied to clipboard')
        clip = sp.check_output(['xclip', '-selection', 'clipboard', '-out'], timeout=3)
        assert clip.decode() == 'fixture 中文 ok'
        pasted = '盘古测试🙂\n' + clip.decode()
        with process('xclip', '-selection', 'clipboard', '-in', '-quiet',
                     stdin=sp.PIPE, stderr=sp.DEVNULL) as writer:
            writer.stdin.write(pasted.encode())
            writer.stdin.close()
            time.sleep(.2)
            rc('action', 'paste_from_clipboard')
            expect(pasted)
            assert len(requests) == 1
            rc('send-text', '--stdin', data=b'\r')
            time.sleep(.8)
            assert len(requests) == 2
        rc('send-text', '--stdin', data=b'\x03')
        assert child.wait(timeout=4) == 0


build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory, ThreadingHTTPServer(('127.0.0.1', 0), Provider) as server:
    root = Path(directory)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    os.environ.pop('WAYLAND_DISPLAY', None)
    os.environ.update(DEEPSEEK_API_KEY='fixture-only', LIBGL_ALWAYS_SOFTWARE='1',
                      PANGU_DEEPSEEK_ENDPOINT=f'http://127.0.0.1:{server.server_port}/v1/chat/completions')
    with process('Xvfb', '-displayfd', '1', '-screen', '0', '1200x900x24',
                 '-nolisten', 'tcp', stdout=sp.PIPE) as display:
        os.environ['DISPLAY'] = ':' + str(int(display.stdout.readline()))
        sock = 'unix:' + str(root/'preview')
        preview()
        sock = 'unix:' + str(root/'product')
        product()
    server.shutdown()
print('Kitty X11 preview, extension, resize, cancellation and clipboard passed')
