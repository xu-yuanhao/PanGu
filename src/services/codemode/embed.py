"""Embed JS as bytes. Builds need no Node or reference checkout."""
from pathlib import Path
import sys
import hashlib

here = Path(__file__).parent
data = b"(function(){\n" + (here/"pi.js").read_bytes() + b"\n" + (here/"host.js").read_bytes() + b"\n})()"
# Refuse to replay across changes to the engine or the embedded semantics.
fingerprint = hashlib.sha256(data + Path(sys.argv[2]).read_bytes()).hexdigest()
data = data.replace(b"__PANGU_VM_SHA256__", fingerprint.encode())
with Path(sys.argv[1]).open("w") as out:
    for start in range(0,len(data),24):
        out.write(",".join(map(str,data[start:start+24]))+",\n")
    out.write("0\n")
