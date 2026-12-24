"""Guest power loss with a volatile disk cache. No host block device is used."""
from pathlib import Path
import socket
import struct
import subprocess
import threading
import os


ROOT = Path('/tmp/guest')
KERNEL = next(Path('/kernel/boot').glob('vmlinuz-*'))
INIT = """#!/bin/sh
set -e
/bin/busybox --install -s /bin
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t ext4 /dev/vda /mnt
cd /mnt
cli() { /cli "$1" /mnt/log --storage-plugin /store.so "$2" "$3"; }
if [ "$mode" = verify ]; then
  /cli open /mnt/log --storage-plugin /store.so --queues
  /cli open /mnt/log --storage-plugin /store.so --demo reused
  echo VERIFIED
else
  cli create --demo initial
  sync
  export PANGU_TEST_STORAGE_PAUSE="$mode"
  cli open --steer pending
fi
"""
# Old-style NBD. Only acknowledged FLUSH and FUA writes survive a reset.
def serve(listener, disk, stats):
    conn, _ = listener.accept()
    with conn, conn.makefile("rb") as stream:
        cache = disk.copy()
        conn.sendall(struct.pack(">8sQQI124x", b"NBDMAGIC", 0x420281861253,
                                 len(disk), 1 | 4 | 8))
        while True:
            head = stream.read(28)
            if not head:
                return
            magic, flags, op, tag, start, size = struct.unpack(">IHHQQI", head)
            if op == 2:
                return
            end = start + size
            if magic != 0x25609513 or end > len(disk) or op not in (0, 1, 3):
                raise RuntimeError("Invalid disk request")
            result = b""
            if op == 1:
                payload = stream.read(size)
                if len(payload) != size:
                    return
                cache[start:end] = payload
                if flags & 1:
                    disk[start:end] = payload
                    stats.append("FUA")
            elif op == 3:
                disk[:] = cache
                stats.append("flush")
            else:
                result = cache[start:end]
            conn.sendall(struct.pack(">IIQ", 0x67446698, 0, tag) + result)

def boot(mode, disk):
    marker = 'VERIFIED' if mode == 'verify' else 'CUT:' + mode
    with socket.socket(socket.AF_UNIX) as listener:
        path = Path('/tmp/drive')
        path.unlink(missing_ok=True)
        listener.bind(str(path))
        listener.listen()
        stats, errors = [], []
        def worker():
            try:
                serve(listener, disk, stats)
            except (BrokenPipeError, ConnectionResetError):
                pass
            except Exception as error:
                errors.append(error)
        thread = threading.Thread(target=worker, daemon=True)
        thread.start()
        args = ['qemu-system-x86_64', '-machine', 'accel=tcg', '-cpu', 'max',
                '-m', '384', '-nodefaults', '-no-reboot', '-display', 'none',
                '-serial', 'stdio', '-kernel', KERNEL, '-initrd', '/tmp/root.cpio',
                '-append', 'console=ttyS0 quiet panic=-1 random.trust_cpu=on mode=' + mode,
                '-drive', 'file=nbd:unix:/tmp/drive,format=raw,if=virtio,cache=writeback']
        with subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True) as proc:
            timer = threading.Timer(90, proc.kill)
            timer.start()
            lines = []
            try:
                for line in proc.stdout:
                    lines.append(line.strip())
                    if lines[-1] == marker:
                        break
                else:
                    raise RuntimeError((mode, lines[-30:], errors))
            finally:
                timer.cancel()
                if proc.poll() is None:
                    proc.kill()
                proc.wait()
        thread.join(3)
        if thread.is_alive() or errors or not stats:
            raise RuntimeError((mode, errors, stats))
        print(mode, 'barriers', len(stats), lines[-9:], flush=True)
        return lines

def main():
    subprocess.run(['cp', '-r', '/input', ROOT], check=True)
    for name in ['bin', 'dev', 'proc', 'mnt', 'tmp']:
        (ROOT/name).mkdir()
    subprocess.run(['cp', '/usr/bin/busybox', ROOT/'bin/busybox'], check=True)
    os.symlink('busybox', ROOT/'bin/sh')
    (ROOT/'init').write_text(INIT)
    (ROOT/'init').chmod(0o755)
    subprocess.run('find . | cpio -o -H newc >/tmp/root.cpio', shell=True, cwd=ROOT, check=True)
    image = Path('/tmp/ext4')
    with image.open('wb') as f:
        f.truncate(48 << 20)
    subprocess.run(['mkfs.ext4', '-q', '-F', image], check=True)
    for stage in ['partial', 'prepared', 'published', 'synced']:
        disk = bytearray(image.read_bytes())
        boot(stage, disk)
        lines = boot('verify', disk)
        queues = [line for line in lines if line.startswith("Queues:")]
        allowed = [0, 1] if stage == 'published' else [int(stage == 'synced')]
        if len(queues) != 1 or queues[0] not in [
                f'Queues: steering={n} follow-up=0' for n in allowed]:
            raise RuntimeError((stage, queues))
        if (lines.count('user: initial') != 2 or lines.count('user: reused') != 1 or
                lines.count('user: pending') != int('steering=1' in queues[0])):
            raise RuntimeError((stage, lines))
    print('PASS guest power loss')

if __name__ == '__main__':
    main()
