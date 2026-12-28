"""Run offline Draft-7 fixtures against the public strict validator.
Pass tests/draft7 from JSON-Schema-Test-Suite legacy 245a45abc90190c0bff04d97e6d2b541b4bb9f12.
Fixtures requiring a remote resource must return PANGU_INVALID even for valid data.
"""
import json
from pathlib import Path
import subprocess
import sys

binary, directory = sys.argv[1:]
counts = [0, 0]
failures = []
for file in sorted(Path(directory).glob("*.json")):
    for group in json.loads(file.read_text(encoding="utf8")):
        remote = file.stem in ("refRemote", "definitions") or (
            group["description"] == "remote ref, containing refs itself")
        for case in group["tests"]:
            expected = 2 if remote else int(not case["valid"])
            result = subprocess.run([binary, "--check", json.dumps(group["schema"]),
                                     json.dumps(case["data"])], timeout=5)
            counts[int(remote)] += 1
            if result.returncode != expected:
                failures.append((file.name, group["description"], case["description"],
                                 expected, result.returncode))
print(f"Draft-7 offline {counts[0]}, remote rejection {counts[1]}, failures {len(failures)}")
if counts != [900, 27] or failures:
    raise SystemExit(f"Check fixture revision and failures: {failures}")
