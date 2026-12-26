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
            data = (Path(folder) / "session-0.journal").read_bytes()
            records = []
            pos = 0
            while pos < len(data):
                head = data[pos:pos + 40]
                if len(head) != 40 or not head.startswith(b"#PGJ3 "):
                    raise RuntimeError("Invalid JSONL frame header")
                length = int(head[:-1].split(b" ")[1], 16)
                payload_bytes = data[pos + 40:pos + 40 + length]
                if len(payload_bytes) != length or data[pos + 40 + length:pos + 50 + length] != b"#PGCOMMIT\n":
                    raise RuntimeError("Invalid JSONL frame")
                records.append(payload_bytes)
                raw = pos + 50 + length
                pos = raw + ((512 - raw % 512) % 512)
            payload = int(re.search(r"\bpayload=(\d+)", result.stderr)[1])
            if payload != sum(len(record) for record in records[1:]):
                raise RuntimeError(f"Incorrect {backend} published byte count")
