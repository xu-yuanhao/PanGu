"""Run the serial probe on Espressif QEMU using a temporary 4 MiB flash."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

from host import run


def audit(build):
    # Check linked objects, including libraries contributed by the board SDK.
    forbidden = re.compile(
        r"lib(?:stdc\+\+|supc\+\+|c\+\+|cxx)\.a|\.(?:cpp|cxx|cc)\.o(?:bj)?\b"
        r"|__cxa_throw|__gxx_personality"
    )
    for path in (build / "firmware.map", build / "bootloader/bootloader.map"):
        with path.open(encoding="utf-8", errors="replace") as lines:
            for line in lines:
                if forbidden.search(line):
                    raise RuntimeError(f"C++ dependency in {path}: {line.strip()}")


def probe(build, real):
    flash = bytearray(b"\xff" * (4 << 20))
    for offset, limit, name in ((0x1000, 0x7000, "bootloader"),
                                (0x8000, 0x1000, "partitions"),
                                (0x10000, 0x140000, "firmware")):
        data = (build / (name + ".bin")).read_bytes()
        if not 0 < len(data) <= limit:
            raise RuntimeError(f"Invalid {name} size: {len(data)}")
        flash[offset:offset + len(data)] = data
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / "flash.bin"
        image.write_bytes(flash)
        with subprocess.Popen(
            ["qemu-system-xtensa", "-machine", "esp32", "-nographic", "-monitor", "none",
             "-serial", "pty", "-drive", f"file={image},if=mtd,format=raw"],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        ) as emulator:
            try:
                for line in emulator.stdout:
                    port = re.search(r"redirected to (/dev/pts/\d+)", line)
                    if port:
                        return run(port[1], real)
                    print(line.rstrip())
                raise RuntimeError("QEMU exited before creating UART0")
            finally:
                emulator.terminate()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path, help="directory containing PlatformIO .bin files")
    parser.add_argument("--real", action="store_true")
    args = parser.parse_args()
    audit(args.build)
    result = probe(args.build, args.real)
    if not args.real and result["heap_start"] != result["heap_end"]:
        raise RuntimeError("Internal heap changed during TEST")
