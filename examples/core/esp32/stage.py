"""Create a dedicated PlatformIO project outside the source tree."""
from pathlib import Path
from shutil import copy2, copytree
import sys

here = Path(__file__).resolve().parent
root = here.parents[2]
dest = Path(sys.argv[1]).resolve()
src = dest / "src"
src.mkdir(parents=True, exist_ok=True)
copytree(root / "include/pangu/core", dest / "include/pangu/core", dirs_exist_ok=True)
for name in ("core.c fork.c loop.c state.c provider.c transcript.c internal.h sampling.h "
             "streaming_json.h streaming_json.c proxy.c proxy_request.c").split():
    copy2(root / "src/core" / name, src)
for name in ("yyjson.c", "yyjson.h"):
    copy2(root / "deps/yyjson" / name, src)
for name in ("probe.c", "main.cpp"):
    copy2(here / name, src)
for name in ("platformio.ini", "flags.py"):
    copy2(here / name, dest)
