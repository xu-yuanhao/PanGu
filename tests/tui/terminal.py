"""Real PTY regression: Core streaming/tool result, cancellation, editing,
fragmented paste, SIGWINCH, signal/normal shutdown and terminal restoration."""
import errno
import fcntl
import struct
import os
import pty
import select
import signal
import subprocess
import sys
import termios
import time

exe = os.path.abspath(sys.argv[1])

class Terminal:
    def __init__(self, alt=False):
        self.master, self.slave = pty.openpty()
        self.saved = termios.tcgetattr(self.slave)
        self.alt = alt
        self.proc = subprocess.Popen([exe], stdin=self.slave, stdout=self.slave,
                                     stderr=self.slave, env={**os.environ, 'TERM': 'xterm-256color', 'PANGU_TUI_ALT_SCREEN': '1' if alt else '0'})
        self.output = bytearray()
        self.cursor = 0
    def send(self, data):
        os.write(self.master, data)
    def until(self, needle, timeout=8):
        deadline = time.monotonic() + timeout
        start = self.cursor
        while needle not in self.output[start:]:
            if time.monotonic() > deadline:
                raise AssertionError(f'terminal did not emit {needle!r}; tail={bytes(self.output[-1200:])!r}')
            ready, _, _ = select.select([self.master], [], [], .05)
            if ready:
                try:
                    data = os.read(self.master, 65536)
                except OSError as e:
                    if e.errno != errno.EIO:
                        raise
                    data = b''
                if not data:
                    raise AssertionError(f'early terminal EOF, rc={self.proc.poll()}')
                self.output.extend(data)
        self.cursor = self.output.index(needle, start) + len(needle)
    def close(self, sig=None):
        if sig:
            self.proc.send_signal(sig)
        else:
            self.send(b'\x04')
        self.until(b'\x1b[?2004l')
        if self.alt:
            self.until(b'\x1b[?1006l')
            self.until(b'\x1b[?1049l')
        self.proc.wait(timeout=5)
        assert self.proc.returncode == 0, self.proc.returncode
        assert termios.tcgetattr(self.slave) == self.saved, 'raw mode leaked'
        os.close(self.master)
        os.close(self.slave)
    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()

term = Terminal()
try:
    term.until(b'Deterministic demo')
    term.send(b'/theme dark\r')
    term.until(b'\x1b[96m> ')
    term.send(b'/theme default\r')
    term.until(b'Terminal theme:')
    # Fragmented paste marker and payload: a single submission including CJK.
    term.send(b'\x1b[20')
    term.send(b'0~' + '中文é\nsecond'.encode())
    term.send(b'\x1b[20')
    term.send(b'1~\r')
    term.until(b'Assistant:')
    term.send(b'\x03')
    term.until(b'[cancelled]')
    # Cancel must settle and allow another model-tool-model roundtrip.
    term.send(b'/tool\r')
    term.until(b'Tool finished: read_readme')
    term.until(b'Tool result:')
    term.until(b'Tokens:')
    # Busy Enter and Alt+Enter must traverse the real Core queues, not only
    # the UI mailbox. Each of three assistant turns commits one usage line.
    term.send(b'queue test\r')
    term.until(b'Assistant:')
    term.send(b'steering message\r')
    term.send(b'follow-up message\x1b\r')
    term.until(b'Tokens:')
    term.until(b'Tokens:')
    term.until(b'Tokens:')
    term.proc.send_signal(signal.SIGWINCH)
    term.close()
finally:
    term.kill()
for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    term = Terminal(alt=True)
    try:
        term.until(b'Deterministic demo')
        # No stdin traffic may be needed to wake the idle reader on resize.
        for _ in range(32):
            if not select.select([term.master], [], [], .1)[0]:
                break
            term.output.extend(os.read(term.master, 65536))
        term.cursor = len(term.output)
        fcntl.ioctl(term.slave, termios.TIOCSWINSZ, struct.pack("HHHH", 37, 97, 0, 0))
        term.proc.send_signal(signal.SIGWINCH)
        term.until(b"\x1b[H\x1b[2J")
        term.close(sig)
    finally:
        term.kill()
result = subprocess.run([exe], stdin=subprocess.DEVNULL, capture_output=True)
assert result.returncode == 2
assert b'interactive terminal required' in result.stderr
assert b'\x1b' not in result.stdout, 'redirected output polluted by restore sequences'
print('PTY: stream, tool, cancel/continue, split paste, resize, EOF, 3 signals, restore, redirection passed')

# Exercise the normal viewport, not only scrollback mode. An overlong query
# must stay clipped and a following search must still select the right text.
term = Terminal(alt=True)
try:
    term.until(b'\x1b[?1049h')
    term.until(b'Deterministic demo')
    # A burst may share a paint, but each key must still undo separately.
    term.send(b'z')
    term.until(b'> z')
    term.send(b'AB !9')
    term.until(b'> zAB !9')
    term.send(b'\x1aX')
    term.until(b'> zAB !X')
    term.send(b'\x15')
    term.send(b'\x1b[102;6u')
    term.until(b'Transcript search:')
    term.send(b'x' * 112 + b'\x15demo')
    term.until(b'Transcript search: demo (1/')
    term.send(b'\x1b[102;6u')
    term.send(b'/help\r')
    term.until(b'Keys: Enter')
    term.send(b'\x1b[<0;6;1M\x1b[<32;')
    time.sleep(.08)
    term.send(b'4;1M')
    term.until(b'\x1b[7m')
    term.send(b'\x1b[<32;1;1M')
    term.until(b'\x1b[7m')
    term.send(b'\x1b[<0;1;1m')
    term.until(b'\x1b]52;')
    term.until(b'Copied selection')
    term.close()
finally:
    term.kill()

for reason in ('input', 'output', 'dumb'):
    master, slave = pty.openpty()
    try:
        before = termios.tcgetattr(slave)
        z = subprocess.run([exe], stdin=subprocess.DEVNULL if reason == 'input' else slave,
                           stdout=subprocess.PIPE if reason == 'output' else slave,
                           stderr=subprocess.PIPE, timeout=5,
                           env={**os.environ, 'TERM': 'dumb' if reason == 'dumb' else 'xterm'})
        assert z.returncode == 2 and b'interactive terminal required' in z.stderr
        assert not z.stdout and before == termios.tcgetattr(slave)
    finally:
        os.close(master)
        os.close(slave)
