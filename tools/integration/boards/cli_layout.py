"""Collect a linker order from an unstripped Linux PIE and a local chat.

Only the link layout changes. The profile uses a Markdown document followed
by a short question, independent of the scored file and history workloads.
"""
import bisect
import http.server
import json
import os
import pty
from pathlib import Path
import re
import select
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from claw_load import Handler
from claw import setup


class Conversation:
    calls = 0
    error = None

    def next(self, messages):
        self.calls += 1
        if self.calls == 1:
            call = dict(index=0, id='document', type='function',
                        function=dict(name='read', arguments=json.dumps({'path': 'notes.md'})))
            return [{'tool_calls': [call]}], 'tool_calls'
        if self.calls == 2 and '# Notes' in str(messages[-1]):
            return [{'content': 'Found a heading.'}], 'stop'
        if self.calls == 3 and 'Found a heading.' in str(messages):
            return [{'content': 'Markdown.'}], 'stop'
        raise ValueError('unexpected conversation')


def trace(cli, sysroot, directory, emulator, libraries):
    with http.server.HTTPServer(('127.0.0.1', 0), Handler) as server:
        server.state = Conversation()
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            env, args = setup('pangu', directory, f'http://127.0.0.1:{server.server_port}/v1')
            env.pop('LD_LIBRARY_PATH', None)
            args[-1] = 'Summarize the structure of notes.md.'
            args.extend(['--prompt', 'What format is it?'])
            (directory/'notes.md').write_text('# Notes')
            log = directory/'trace'
            result = subprocess.run([
                emulator, '-L', sysroot, '-E', f'LD_LIBRARY_PATH={libraries}',
                '-d', 'in_asm', '-D', log, cli, *args
            ], cwd=directory, env=env, capture_output=True, timeout=60)
            if result.returncode or server.state.error or server.state.calls != 3 or b'Markdown.' not in result.stdout:
                raise RuntimeError('layout profile failed', server.state.error, result.stdout[-300:], result.stderr[-300:])
            return log.read_text()
        finally:
            server.shutdown()


def trace_editor(cli, sysroot, directory, emulator, libraries):
    # Exercise a local draft without submitting it or contacting a provider.
    env, _ = setup('pangu', directory, 'http://127.0.0.1:1/v1')
    env.pop('LD_LIBRARY_PATH', None)
    env['TERM'] = 'xterm-256color'
    log = directory / 'editor.trace'
    master, slave = pty.openpty()
    try:
        args = [emulator, '-L', sysroot, '-E', f'LD_LIBRARY_PATH={libraries}',
                '-d', 'in_asm', '-D', log, cli, 'create', 'notebook',
                '--agent-dir', 'profile', '--tui-demo']
        with subprocess.Popen(args, cwd=directory, env=env, stdin=slave,
                              stdout=slave, stderr=slave) as child:
            try:
                deadline = time.monotonic() + 30

                def expect(token):
                    buf = bytearray()
                    while token not in buf:
                        if child.poll() is not None or time.monotonic() > deadline:
                            raise RuntimeError('editor trace failed', child.poll(), buf[-300:])
                        if select.select([master], [], [], .2)[0]:
                            buf.extend(os.read(master, 65536))

                expect(b'Current leaf:')
                draft = 'Notes for café'.encode()
                os.write(master, draft)
                expect(draft)
                os.write(master, b'\x15\x04')
                if child.wait(timeout=10):
                    raise RuntimeError('editor profile exit')
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(master)
        os.close(slave)
    return log.read_text()


def functions(cli):
    # ELF32 ARM records Thumb state in the low bit of STT_FUNC values.
    # QEMU instruction addresses and mapping symbols use byte addresses.
    with cli.open('rb') as stream:
        thumb = stream.read(20)[18:20] == b'\x28\x00'
    symbols = []
    for line in subprocess.check_output(['nm', '-nS', cli], text=True).splitlines():
        fields = line.split()
        if len(fields) == 4 and fields[2] in ('t', 'T'):
            symbols.append((int(fields[0], 16) & ~int(thumb), int(fields[1], 16), fields[3]))
    return sorted(symbols, key=lambda item: item[0])


# The ARMv7 SD controller pays for a separate read-ahead window when
# first input touches this small table after the Unicode data.
INPUT_TABLE = 'pg_tui_symbol_keys'


def verify(cli, order_file):
    # Cold sections between the entry functions indicate an ordinary link.
    # Multiple symbols (including C++ aliases) may share an address.
    expected = set(order_file.read_text().splitlines())
    if INPUT_TABLE in expected:
        expected.remove(INPUT_TABLE)
        listing = subprocess.check_output(['nm', '-nS', cli], text=True)
        match = re.search(r'^([0-9a-fA-F]+) [0-9a-fA-F]+ r ' + INPUT_TABLE + r'$', listing, re.M)
        if not match or int(match[1], 16) >= 65536:
            raise RuntimeError('keyboard table outside initial ARMv7 read window')
    symbols = functions(cli)
    hot = {pc for pc, _, name in symbols if name in expected}
    missing = expected.difference(name for _, _, name in symbols)
    if missing or 'main' not in expected:
        raise RuntimeError('CLI profile does not match installed functions', sorted(missing))
    main = next(pc for pc, _, name in symbols if name == 'main')
    for pc, _, name in symbols:
        if pc >= main:
            break
        if pc not in hot:
            raise RuntimeError('unprofiled function preceding main in installed CLI', name)


def order(cli, data):
    symbols = functions(cli)
    starts = [s[0] for s in symbols]
    main = next(s[0] for s in symbols if s[2] == 'main')
    match = re.search(r'^IN: main\n0x([a-fA-F0-9]+):', data, re.M)
    if not match:
        raise RuntimeError('cannot locate main in QEMU translation log')
    bias = int(match[1], 16) - main
    seen = set()
    for pc in re.findall(r'^0x([a-fA-F0-9]+):', data, re.M):
        address = int(pc, 16) - bias
        i = bisect.bisect_right(starts, address) - 1
        if i >= 0 and address < starts[i] + symbols[i][1]:
            seen.add(symbols[i][2])
    if 'main' not in seen or len(seen) < 2:
        raise RuntimeError('empty CLI profile')
    # Keep original link order within the hot group, independent of thread timing.
    return list(dict.fromkeys(name for _, _, name in symbols if name in seen))


if __name__ == '__main__':
    board = Path(sys.argv[1]).resolve()
    binary = board/'app/src/agent/pangu_agent_cli'
    if sys.argv[2:] == ['--verify']:
        verify(binary, board/'cli.order')
        sys.exit(0)
    if len(sys.argv) == 3:
        emulator, root, libraries = 'qemu-x86_64', Path('/'), Path(sys.argv[2]).resolve()
    else:
        emulator = {'arm32': 'qemu-arm', 'arm64': 'qemu-aarch64'}[board.name]
        root, libraries = board/'sysroot', '/usr/lib:/lib'
    with tempfile.TemporaryDirectory() as tmp:
        names = order(binary, trace(binary, root, Path(tmp), emulator, libraries))
    if board.name == 'arm32' and os.environ.get('PANGU_PROFILE_EDITOR') == '1':
        # Diagnostic only. Keep the original profile until cold echo also improves.
        # Include the window and editor in the first code cluster on SD.
        with tempfile.TemporaryDirectory() as tmp:
            editor = order(binary, trace_editor(binary, root, Path(tmp), emulator, libraries))
        names = list(dict.fromkeys(editor + names))
    print(f'Grouped {len(names)} CLI functions')
    if board.name == 'arm32':
        names.append(INPUT_TABLE)
    (board/'cli.order').write_text('\n'.join(names)+'\n')
