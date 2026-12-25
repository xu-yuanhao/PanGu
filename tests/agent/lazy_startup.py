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
if "usage:" not in run.stdout.lower():
    raise SystemExit("help output missing")
