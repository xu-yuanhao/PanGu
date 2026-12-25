"""Linux C11 paired session costs. Both executables must use the same workload protocol."""
import argparse
import hashlib
import json
from pathlib import Path
from statistics import median
from tempfile import TemporaryDirectory
from resource_sampling import sample

parser = argparse.ArgumentParser(description=__doc__)
for name in ("baseline", "native", "output"):
    parser.add_argument("--" + name, required=True, type=Path)
parser.add_argument("--previous-release", action="store_true",
                    help="Additional comparison to the previous optimized binary. "
                         "Run the original baseline separately as well.")
parser.add_argument("--scratch", type=Path,
                    help="Optional filesystem directory for session files.")
parser.add_argument("--backends", default="memory,sqlite,jsonl",
                    help="Comma-separated backends; default preserves the fixed full load.")
args = parser.parse_args()
if args.previous_release and hashlib.sha256(args.baseline.read_bytes()).hexdigest() != (
        "49e64486bdac66a5168ddedf7f53b0acbfb299c0c64dde6b7fc2cd0cd968a619"):
    parser.error("The direct comparison requires the frozen optimized build")
hosts = {"baseline": args.baseline.resolve(), "native": args.native.resolve()}
report = {"hosts": {k: hashlib.sha256(v.read_bytes()).hexdigest() for k,v in hosts.items()},
          "conditions": "3 alternating samples, 500ms idle. wchar includes result handshake, excludes open and reopen.",
          "results": {}, "failed": []}
for backend in args.backends.split(","):
    shape = (1, 2000 if backend == "memory" else 64, 16, 64)
    rows = {k: [] for k in hosts}
    for i in range(3):
        for k in list(hosts)[::1 if i%2==0 else -1]:
            with TemporaryDirectory(dir=args.scratch) as tmp:
                observation = sample([str(hosts[k]), backend, tmp], shape, idle_seconds=.5, measure_io=True)
                observation["stored_bytes"] = sum(p.stat().st_size for p in Path(tmp).rglob("*") if p.is_file())
                rows[k].append(observation)
    med = {k: {field: median(s[field] for s in data) for field in data[0] if field != "outcome"}
           for k,data in rows.items()}
    report["results"][backend] = dict(shape=shape, samples=rows, median=med)
    print(backend, med, flush=True)
    limits = {"work_ms": .8} if backend=="memory" else {"wchar": .8, "work_ms": 1.2, "peak_rss_kib": 1.2}
    if args.previous_release:
        report["comparison"] = "additional direct comparison, see C11"
        limits = {"work_ms": 1.2, "peak_rss_kib": 1.2}
        if backend != "memory":
            limits["wchar"] = 1
    for key,ratio in limits.items():
        if med["native"][key] > ratio*med["baseline"][key]:
            report["failed"].append(backend+" "+key)
args.output.write_text(json.dumps(report,indent=2)+"\n")
if report["failed"]:
    raise SystemExit("Missed thresholds: "+", ".join(report["failed"]))
