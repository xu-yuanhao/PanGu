"""Run the shared serial consumer against a fresh bare-metal VM each trial."""
import os
from pathlib import Path
import subprocess
import sys
import tty

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "esp32"))
import host

def run(real):
    master, slave = os.openpty()
    try:
        tty.setraw(slave)
        cmd = ["qemu-system-arm", "-M", "mps2-an386", "-display", "none",
               "-monitor", "none", "-serial", "stdio",
               "-semihosting-config", "enable=on,target=native",
               "-kernel", str(here.parents[2] / "build/p2m/mcu/firmware.elf")]
        with subprocess.Popen(cmd, stdin=master, stdout=master,
                              env={"PATH": os.environ["PATH"]}) as vm:
            try:
                result = host.run(os.ttyname(slave), real)
                if (result["heap_start"] != result["heap_end"] or
                        not 0 < int(result["stack_unused"]) < 24576 or
                        not 0 < int(result["peak"]) <= 98304):
                    raise RuntimeError("board resource check failed")
            finally:
                vm.terminate()
    finally:
        os.close(master)
        os.close(slave)

if __name__ == "__main__":
    if sys.argv[1:] == ["--real"]:
        run(True)
    elif len(sys.argv) == 1:
        for _ in range(3):
            run(False)
    else:
        sys.exit("usage: run.py [--real]")
