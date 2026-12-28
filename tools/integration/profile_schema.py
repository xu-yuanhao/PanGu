"""Alternate the two Linux profile-schema.c executables, verifying each run."""
import argparse
import json
import statistics
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("baseline", type=Path)
parser.add_argument("candidate", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
report = {}
for case in ("valid", "invalid", "pattern", "recursive"):
    hosts = [("baseline", args.baseline), ("candidate", args.candidate)]
    rows = {label: [] for label, _ in hosts}
    for index in range(11):
        for label, exe in hosts:
            rows[label].append(json.loads(subprocess.check_output([exe, case], timeout=30)))
        hosts.reverse()
    report[case] = {"samples": rows, "median": {
        label: {key: statistics.median(row[key] for row in samples) for key in samples[0]}
        for label, samples in rows.items()}}
    print(case, report[case]["median"], flush=True)
args.output.write_text(json.dumps(report, indent=2) + "\n")
