import os
import subprocess
import sys

cli = sys.argv[1]
env = dict(os.environ)
env["LD_DEBUG"] = "libs"
run = subprocess.run([cli, "--help"], env=env, text=True,
                     stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                     timeout=15)
if run.returncode != 0:
    raise SystemExit(run.stderr[-2000:])
loaded = [line for line in run.stderr.splitlines()
          if "calling init:" in line and
          ("libcurl.so" in line or "libcrypto.so" in line)]
if loaded:
    raise SystemExit("network providers loaded by CLI help:\n" + "\n".join(loaded))
if len(sys.argv) > 2 and sys.argv[2] == "--static-system":
    linked = subprocess.run(["ldd", cli], text=True, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, timeout=15)
    if linked.returncode != 0:
        raise SystemExit(linked.stderr[-2000:])
    startup_shared = [line for line in linked.stdout.splitlines()
                      if any(name in line for name in
                             ("libuv.so", "libutf8proc.so", "libyaml-0.so",
                              "libexpat.so", "libgcc_s.so", "libm.so"))]
    if startup_shared:
        raise SystemExit("static-system CLI keeps startup shared objects:\n" +
                         "\n".join(startup_shared))
if "usage:" not in run.stdout.lower():
    raise SystemExit("help output missing")
