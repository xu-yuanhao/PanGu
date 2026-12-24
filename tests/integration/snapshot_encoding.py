"""Exercise complete append, commit and reopen through the normal profile host."""
import re
from pathlib import Path
import json
import subprocess
import sys
import tempfile

for backend in (["jsonl", "sqlite"] if sys.argv[2].upper() in {"ON", "TRUE", "1"} else ["jsonl"]):
    with tempfile.TemporaryDirectory() as folder:
        result = subprocess.run([sys.argv[1], backend, folder, "1", "64", "16", "64"],
                                input="\n\n", text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        if rows != [{"ready": True}, {"messages": 128, "bytes": 65984, "events": 1472}]:
            raise RuntimeError(f"Unexpected {backend} workload: {rows}")

        if backend.startswith("jsonl"):
            data = (Path(folder) / "session-0").read_bytes()
            payload = int(re.search(r"\bpayload=(\d+)", result.stderr)[1])
            if payload != len(data.partition(b"\n")[2]):
                raise RuntimeError(f"Incorrect {backend} published byte count")
