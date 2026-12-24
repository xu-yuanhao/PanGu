import os
import pty
import select
import subprocess
import termios
import time

class Terminal:
    def __init__(self, path, mode, extra=(), executable=None, environment=None):
        self.master, self.slave = pty.openpty()
        self.saved = termios.tcgetattr(self.slave)
        self.proc = subprocess.Popen([executable, str(path), mode, *extra], stdin=self.slave,
                                    stdout=self.slave, stderr=self.slave,
                                    env={**os.environ, 'TERM':'xterm-256color',
                                         'PANGU_TUI_ALT_SCREEN':'0', **(environment or {})})
        self.output = bytearray()
        self.cursor = 0
    def send(self, s):
        os.write(self.master, s)
    def until(self, needle):
        deadline = time.monotonic() + 8
        start = self.cursor
        while needle not in self.output[start:]:
            assert time.monotonic() < deadline, (needle, bytes(self.output[-1800:]))
            assert self.proc.poll() is None, (self.proc.returncode, bytes(self.output))
            if select.select([self.master], [], [], .05)[0]:
                self.output.extend(os.read(self.master, 65536))
        self.cursor = self.output.index(needle, start) + len(needle)
        return bytes(self.output[start:self.cursor])
    def close(self):
        # A terminal emulator continues consuming redraws and teardown
        # sequences while waiting for the foreground process to exit.
        self.send(b'/quit\r')
        deadline = time.monotonic() + 5
        while self.proc.poll() is None:
            assert time.monotonic() < deadline, "CLI did not exit after /quit"
            if select.select([self.master], [], [], .05)[0]:
                self.output.extend(os.read(self.master, 65536))
        assert self.proc.returncode == 0, self.proc.returncode
        after = termios.tcgetattr(self.slave)
        names = ('iflag', 'oflag', 'cflag', 'lflag', 'ispeed', 'ospeed', 'cc')
        changes = {k: (a, b) for k, a, b in zip(names, self.saved, after) if a != b}
        assert not changes, changes
    def dispose(self):
        if self.proc.poll() is None:
            self.proc.kill(); self.proc.wait()
        os.close(self.master); os.close(self.slave)


backends = ('jsonl', 'sqlite') if os.getenv('PG_TEST_SQLITE', '1') == '1' else ('jsonl',)
