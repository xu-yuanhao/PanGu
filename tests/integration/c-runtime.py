"""Audit the built Linux product including shared library dependencies."""
import re
import subprocess
import sys
from pathlib import Path

cli = Path(sys.argv[1])
dynamic = subprocess.check_output(["readelf", "-d", cli], text=True)
dependencies = subprocess.check_output(["ldd", cli], text=True) if "(NEEDED)" in dynamic else ""
if "not found" in dependencies:
    raise SystemExit(dependencies)
symbols = subprocess.check_output(["nm", "-g", cli], text=True)
if re.search(r"lib(?:std)?c\+\+|__cxa_throw|__gxx_personality", dependencies + symbols):
    raise SystemExit(f"C++ runtime detected in {cli}\n{dependencies}")
if "pg_schema_check" not in symbols and "libpangu_services_schema" not in dependencies:
    raise SystemExit("Validator is missing from the full CLI")
print("Linux CLI has a validator and no C++ runtime")
