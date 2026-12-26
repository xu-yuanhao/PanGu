"""Run from WSL. Each matrix cell owns one disposable disk across three boots."""
import argparse
import http.server
import json
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import tempfile
import threading
import time

ROOT = Path.home() / 'embedded'
LOG = Path(__file__).resolve().parents[3] / 'build/p1delta/boots'
ARCH = {'arm64': 'aarch64', 'arm32': 'armv7l'}
RAM = [256, 128, 64, 32]


class Sample(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b'board-sample\n')

    def log_message(self, *args):
        pass


def command(arch, ram, disk):
    images = ROOT / ('output-' + arch) / 'images'
    if arch == 'arm64':
        dev = '/dev/vda'
        args = ['qemu-system-aarch64', '-M', 'virt', '-cpu', 'cortex-a53',
                '-kernel', images / 'Image', '-netdev', 'user,id=n0',
                '-device', 'virtio-net-device,netdev=n0',
                '-drive', f'file={disk},format=raw,if=none,id=d0',
                '-device', 'virtio-blk-device,drive=d0']
    else:
        dev = '/dev/mmcblk0'
        args = ['qemu-system-arm', '-audio', 'none', '-M', 'vexpress-a9', '-cpu', 'cortex-a9',
                '-kernel', images / 'zImage', '-dtb', images / 'vexpress-v2p-ca9.dtb',
                '-drive', f'file={disk},format=raw,if=sd',
                '-net', 'nic,model=lan9118', '-net', 'user']
    return args + ['-accel', 'tcg', '-smp', '1', '-m', f'{ram}M', '-nographic',
                   '-monitor', 'none', '-no-reboot', '-append',
                   f'root={dev} rootwait console=ttyAMA0,115200 rw panic=1']


def boot(arch, ram, disk, trial, port):
    name = f'{arch}-{ram}-{trial}'
    row = dict(arch=arch, ram_mib=ram, trial=trial, boot=False, passed=False)
    start = time.monotonic()
    with (LOG / (name + '.log')).open('wb') as log, subprocess.Popen(
            command(arch, ram, disk), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, env=dict(os.environ, QEMU_AUDIO_DRV='none')) as vm:
        buf = bytearray()

        def expect(pattern):
            while True:
                match = re.search(pattern, buf, re.M)
                if match:
                    return match
                timeout = start + 180 - time.monotonic()
                if timeout <= 0 or not select.select([vm.stdout], [], [], timeout)[0]:
                    raise TimeoutError(pattern)
                block = os.read(vm.stdout.fileno(), 8192)
                if not block:
                    raise EOFError(pattern)
                log.write(block)
                log.flush()
                buf.extend(block)

        def send(line):
            vm.stdin.write((line + '\n').encode())
            vm.stdin.flush()

        try:
            expect(rb'login: ')
            send('root')
            expect(rb'^# ')
            row['seconds'] = round(time.monotonic() - start, 3)
            send("uname -m; grep -E 'MemTotal|SwapTotal' /proc/meminfo; echo CHECKED")
            expect(rb'^CHECKED\r?$')
            row['machine'] = expect(rb'^(armv7l|aarch64)\r?$')[1].decode()
            row['usable_kib'] = int(expect(rb'^MemTotal:\s+(\d+)')[1])
            row['swap_kib'] = int(expect(rb'^SwapTotal:\s+(\d+)')[1])
            mem = re.search(rb'Memory: \d+K/(\d+)K available', buf)
            row['physical_kib'] = int(mem[1]) if mem else None
            row['boot'] = (row['machine'] == ARCH[arch] and row['swap_kib'] == 0
                           and row['physical_kib'] == ram * 1024 and row['seconds'] <= 180)
            prior = 'test ! -e /root/mark' if trial == 1 else (
                f'test "$(cat /root/mark)" = {trial - 1} && '
                f'cmp /root/run{trial-1}/session-0 /root/previous && cmp /root/run{trial-1}/session-0.journal /root/previous.journal')
            send(f'({prior}) && echo DISK_OK || echo DISK_FAIL')
            send(f'curl -fsS --max-time 8 http://10.0.2.2:{port}/ || echo HTTP_FAIL')
            action = 'create' if trial == 1 else 'open'
            send(f'pangu {action} /root/demo --demo trial{trial} && echo CLI_OK || echo CLI_FAIL')
            send(f'mkdir /root/run{trial} && printf "\\n\\n" | board-agent jsonl '
                 f'/root/run{trial} 1 3 16 64 && cp /root/run{trial}/session-0 /root/previous && cp /root/run{trial}/session-0.journal /root/previous.journal '
                 f'&& echo {trial} >/root/mark && echo APP_OK || echo APP_FAIL')
            send('sync; echo SYNCED')
            expect(rb'^SYNCED\r?$')
            lines = buf.splitlines()
            row['disk'] = b'DISK_OK' in lines
            row['network'] = b'board-sample' in lines
            row['cli'] = b'CLI_OK' in lines and all(
                f'user: trial{i}'.encode() in lines for i in range(1, trial + 1))
            row['agent'] = (b'APP_OK' in lines and
                            b'{"messages":6,"bytes":3093,"events":69}' in lines)
            row['passed'] = all(row[k] for k in ('boot', 'network', 'disk', 'agent', 'cli'))
            send('reboot -f')
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                row['passed'] = False
                row['error'] = 'reboot timeout'
        except (TimeoutError, EOFError, BrokenPipeError) as exc:
            row['error'] = str(exc)
        finally:
            if vm.poll() is None:
                vm.kill()
            vm.wait()
    print(json.dumps(row), flush=True)
    return row


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--arch', choices=ARCH)
    parser.add_argument('--ram', type=int, choices=RAM)
    parser.add_argument('--interactive', action='store_true')
    parser.add_argument('--disk', type=Path, help='persistent interactive disk (created once)')
    args = parser.parse_args()
    if args.disk:
        if not args.interactive or not args.arch or not args.ram:
            parser.error('--disk requires --interactive, --arch and --ram')
        if not args.disk.exists():
            base = ROOT / ('output-' + args.arch) / 'images/rootfs.ext2'
            with base.open('rb') as source, args.disk.open('xb') as dest:
                shutil.copyfileobj(source, dest)
        return subprocess.call(command(args.arch, args.ram, args.disk.resolve()),
                               env=dict(os.environ, QEMU_AUDIO_DRV='none'))
    LOG.mkdir(parents=True, exist_ok=True)
    results = []
    with http.server.HTTPServer(('127.0.0.1', 0), Sample) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        for arch in ([args.arch] if args.arch else ARCH):
            for ram in ([args.ram] if args.ram else RAM):
                with tempfile.TemporaryDirectory(dir=LOG) as d:
                    disk = Path(d) / 'root.img'
                    shutil.copyfile(ROOT / ('output-' + arch) / 'images/rootfs.ext2', disk)
                    if args.interactive:
                        return subprocess.call(command(arch, ram, disk),
                                               env=dict(os.environ, QEMU_AUDIO_DRV='none'))
                    for trial in range(1, 4):
                        results.append(boot(arch, ram, disk, trial, server.server_port))
        server.shutdown()
    return int(not all(row['passed'] for row in results))


if __name__ == '__main__':
    raise SystemExit(main())
