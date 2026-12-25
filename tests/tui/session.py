"""Real presentation plugin PTY: tree, branch replay, reopen, model summary cancel/reuse."""
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import tempfile
import termios
import time

pi = os.getenv("PG_TEST_PI", "1") == "1"
exe = str(Path(sys.argv[1]).resolve())
from session_pty import Terminal as BaseTerminal

def Terminal(path, mode, extra=()):
    return BaseTerminal(path, mode, extra, executable=exe)

with tempfile.TemporaryDirectory() as d:
    path = Path(d)/'tree.jsonl'
    t = Terminal(path, 'create')
    try:
        t.until(b'Current leaf: 0')
        for text in (b'alpha', b'old-branch'):
            t.send(text+b'\r'); t.until(b'Tokens:')
        t.send(b'/tree\r'); t.until(b'4 message')
        t.send(b'\x03')  # Ctrl+C closes the tree picker modal
        t.send(b'/branch 2\r'); t.until(b'Current leaf: 2')
        replay = t.until(b'Assistant: alpha')
        assert b'old-branch' not in replay
        t.send(b'new-branch\r'); t.until(b'Tokens:')
        t.send(b'/switch 4\r'); t.until(b'Current leaf: 4')
        replay = t.until(b'Assistant: old-branch')
        assert b'new-branch' not in replay
        t.send(b'/switch 6\r'); t.until(b'Current leaf: 6')
        t.until(b'Assistant: new-branch')
        t.send(b'/compact 0\r'); t.until(b'Compacting context')
        if pi:
            # Cancel + immediate input must wait for compaction return, then run.
            t.send(b'\x03after-cancel\r')
            t.until(b'Compaction cancelled; context unchanged')
            t.until(b'Assistant: after-cancel'); t.until(b'Tokens:')
            t.send(b'/compact 0\r'); t.until(b'Compaction complete')
            t.until(b'fixture model summary')
        else:
            t.until(b'Compaction failed; context unchanged')
        t.send(b'slow\r')
        # Provider polls while busy: mutation must be diagnosed, never enqueued.
        time.sleep(.08)
        t.send(b'/switch 0\r')
        t.until(b'Session command requires idle')
        t.send(b'\x03')
        t.send(b'/usage\r')
        t.until(b'Archived usage:')
        t.send(b'/usage\r'); t.until(b'Archived usage:')
        t.send(b'/handoff transfer\r'); t.until(b'You: transfer')
        t.send(b'/reset\r'); t.until(b'Current leaf:')
        t.send(b'/switch 4\r'); t.until(b'Current leaf: 4'); t.until(b'Assistant: old-branch')
        t.close()
    finally:
        t.dispose()
    t = Terminal(path, 'open')
    try:
        t.until(b'Current leaf: 4')
        replay = t.until(b'Assistant: old-branch')
        assert b'new-branch' not in replay and b'fixture model summary' not in replay
        t.send(b'/expand\r'); t.until(b'Details expanded')
        t.send(b'/fold\r'); t.until(b'Details folded')
        t.send(b'/tree\r'); t.until(b'compaction' if pi else b'4 message')
        t.send(b'\x03')
        t.close()
    finally:
        t.dispose()
    # Direct plugin install exercises its own model lease fallback, then
    # missing-provider and shorter ABI1 tables without app pre-resolution.
    for mode in ('direct', 'missing', 'legacy', 'legacy-config', 'oldprefix', 'history-prefix'):
        t = Terminal(path, 'open', (mode,))
        try:
            t.until(b'Assistant: old-branch')
            t.send(b'/compact 0\r')
            if mode in ('direct', 'legacy-config', 'oldprefix', 'history-prefix'):
                if pi:
                    t.until(b'Compaction complete')
                    t.until(b'fixture model summary')
                    t.send(b'/switch 4\r'); t.until(b'Assistant: old-branch')
                else:
                    t.until(b'Compaction failed; context unchanged')
            elif mode == 'missing':
                t.until(b'Compaction requires an available pangu.model provider')
            else:
                t.until(b'Session service does not provide this command capability')
                t.send(b'/tree\r'); t.until(b'Session service does not provide this command capability')
            t.send(b'/reload\r'); t.until(b'Resource reload is unavailable')
            t.close()
        finally:
            t.dispose()
    # Commands are UI operations, never user messages sent to the model.
    saved = path.with_name(path.name + '.journal').read_bytes()
    for cmd in ('/tree', '/switch', '/branch', '/compact', '/usage', '/reset', '/handoff'):
        assert cmd.encode() not in saved, cmd
print('PTY session: tree/switch/branch/reset/handoff/usage, reopen, isolated history, model compact cancel/reuse passed')

# Real session replay and protocol framing. A PTY checks the bytes, not pixels.
import base64
import struct
import zlib

def chunk(kind, data):
    return (struct.pack('>I', len(data)) + kind + data +
            struct.pack('>I', zlib.crc32(kind + data)))

png = (b'\x89PNG\r\n\x1a\n' +
       chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 2, 0, 0, 0)) +
       chunk(b'tEXt', b'Comment\0' + b'x' * 3200) +
       chunk(b'IDAT', zlib.compress(b'\0\xff\0\0')) + chunk(b'IEND', b''))
encoded = base64.b64encode(png)
with tempfile.TemporaryDirectory() as d:
    for program in ('kitty', 'iTerm.app', 'screen', 'invalid'):
        env = dict(PANGU_TUI_ALT_SCREEN='1', TERM_PROGRAM=program,
                   PG_TEST_IMAGE=encoded.decode())
        for key in ('TMUX', 'KITTY_WINDOW_ID', 'WEZTERM_PANE', 'ITERM_SESSION_ID'):
            os.environ.pop(key, None)
        if program == 'screen':
            env['TERM'] = 'screen-256color'
        if program == 'invalid':
            env['PG_TEST_IMAGE'] += 'x=Z!'
        t = BaseTerminal(Path(d)/(program+'.jsonl'), 'create', executable=exe, environment=env)
        try:
            t.until(b'[image png 1x1]')
            t.send(b'/image\r')
            if program == 'kitty':
                t.until(b'\x1b_Ga=T,f=100')
                st = bytes([27, 92])
                t.until(b"m=1;" + encoded[:4096] + st + bytes([27]) + b"_Gm=0;" + encoded[4096:] + st)
                t.send(b'\x03')
                t.until(b'\x1b_Ga=d,d=I,i=')
            elif program == 'iTerm.app':
                t.until(f'\x1b]1337;File=inline=1;size={len(png)};'.encode())
                t.until(b':' + encoded + b'\x07')
                t.send(b'\r')
            else:
                t.until(b'Invalid image data' if program == 'invalid' else b'Image preview requires')
                assert encoded not in t.output
            t.close()
        finally:
            t.dispose()

with tempfile.TemporaryDirectory() as d:
    env = dict(PANGU_TUI_ALT_SCREEN='1',
               PG_TEST_LONG_TOOL=('wide 中 é ' * 4 + '\n') * 1024 + 'last-tool-row')
    t = BaseTerminal(Path(d)/'large.jsonl', 'create', executable=exe, environment=env)
    try:
        t.until(b'965 more lines')
        assert b'last-tool-row' not in t.output
        t.send(b'/expand\r')
        t.until(b'last-tool-row')
        t.until(b'Details expanded')
        t.send(b'\x1b[5~')
        t.until(b'scrolled (End returns)')
        import fcntl
        import signal
        fcntl.ioctl(t.slave, termios.TIOCSWINSZ, struct.pack('HHHH', 14, 48, 0, 0))
        t.proc.send_signal(signal.SIGWINCH)
        t.until(b'scrolled (End returns)')
        t.send(b'\x1b[F')
        t.until(b'last-tool-row')
        t.send(b'/fold\r')
        t.until(b'965 more lines')
        t.until(b'Details folded')
        t.close()
    finally:
        t.dispose()
