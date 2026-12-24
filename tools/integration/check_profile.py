"""Check the Linux C11 comparison from raw profile samples, without trusting stored medians."""
import argparse
import json
from pathlib import Path
from statistics import median

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("directory", type=Path, help="Linux C11 profile directory or archived sample JSON")
args = parser.parse_args()
archive = json.loads(args.directory.read_text()) if args.directory.is_file() else None
failed = []


def read(name):
    if archive is not None:
        return archive[name]
    return json.loads((args.directory / (name + ".json")).read_text())


def mid(rows, field, count=3):
    if len(rows) != count:
        raise ValueError(f"{field}: expected {count} samples")
    return median(r[field] for r in rows)


def check(name, actual, limit):
    if actual > limit:
        failed.append(name)
    print(f"{name}: {actual:.3f} <= {limit:.3f}")


base = read("before-agent")["results"]
agent = read("agent")["results"]
for scene, backend in [("memory_history", "memory"), ("history", "jsonl"), ("history", "sqlite")]:
    shape = dict(instances=1, turns=1000 if backend == "memory" else 64, chunks=16, chunk_bytes=64)
    for report in (base, agent):
        if report[scene]["shape"] != shape:
            raise ValueError(f"Wrong history workload for {backend}")
    old, new = [r[scene]["backends"][backend]["samples"] for r in (base, agent)]
    if any(row["outcome"] != dict(messages=2*shape["turns"], bytes=1031*shape["turns"],
                                  events=23*shape["turns"]) for row in old + new):
        raise ValueError(f"Invalid history for {backend}")
    check(backend+" work", mid(new, "work_ms"), mid(old, "work_ms") * (.9 if backend == "memory" else 1.2))
    if backend != "memory":
        check(backend+" peak", mid(new, "peak_rss_kib"), mid(old, "peak_rss_kib") * 1.2)

core = read("core")
for scene in ("small", "many_sessions", "stream_1mib", "history_1", "history_1000", "history_2000"):
    hosts = core["results"][scene]["hosts"]
    for metric in ("startup_ms", "peak_rss_kib"):
        check(scene+" "+metric, mid(hosts["pangu"]["samples"], metric), mid(hosts["pi"]["samples"], metric))

for scene in ("headless", "parallel", "tui", "long"):
    samples = read(scene)["samples"]
    n = 12 if scene == "parallel" else 3
    interactive = scene in ("tui", "long")
    for metric in ("startup_ms" if interactive else "first_request_ms", "peak_rss_kib"):
        check(scene+" "+metric, mid(samples["pangu"], metric, n), mid(samples["pi"], metric, n))
    if interactive:
        check(scene+" idle", mid(samples["pangu"], "idle_cpu_ms"), 10)
probe = read("probe")
for host in ("core", "memory", "jsonl", "sqlite"):
    if any(r["idle_sample_ms"] < 500 for r in probe[host]):
        raise ValueError("Idle sampling window too short")
    check(host+" idle", mid(probe[host], "idle_cpu_ms"), 10)

install, pi = read("install"), read("pi-install")
if pi["commit"] != core["pi_provenance"]["reference_commit"]:
    raise ValueError("Pi product and Core references differ")
check("installation", install["installed_bytes"] + install["unique_shared_dependency_bytes"],
      pi["installed_bytes"] + pi["node_bytes"] + pi["shared_bytes"])
if archive is not None:
    for queued in (0, 1):
        rows = [r for r in archive["fork"]["fork-after"] if r[0] == queued]
        if len(rows) != 3 or any(r[2] > 4096*queued for r in rows):
            raise ValueError("Unexpected payload copy in draft")
        if not any(r[0] == queued and r[1] > 0 for r in archive["fork"]["inject"]):
            raise ValueError("Missing transaction fault injection")
if archive is not None and "session_cost" in archive:
    cost = archive["session_cost"]
    if cost["hosts"]["native"] != read("agent")["native_sha256"]:
        raise ValueError("Session and Agent binaries differ")
    for backend, turns in (("memory", 2000), ("jsonl", 64), ("sqlite", 64)):
        result = cost["results"][backend]
        if result["shape"] != [1, turns, 16, 64]:
            raise ValueError("Session workload changed")
        old, new = (result["samples"][name] for name in ("baseline", "native"))
        expected = dict(messages=2*turns, bytes=1031*turns, events=23*turns)
        if any(r["outcome"] != expected or r["idle_sample_ms"] < 500 for r in old + new):
            raise ValueError("Incomplete session sample")
        if backend == "memory":
            check("2000 rounds", mid(new, "work_ms"), .8 * mid(old, "work_ms"))
        else:
            for field, ratio in (("wchar", .8), ("work_ms", 1.2), ("peak_rss_kib", 1.2)):
                check(backend+" "+field, mid(new, field), ratio * mid(old, field))
    def closure(info):
        libraries = sum(dep["bytes"] for dep in info["shared_dependencies"])
        if libraries != info["unique_shared_dependency_bytes"]:
            raise ValueError("Dependency byte count mismatch")
        return info["installed_bytes"] + libraries
    check("installation vs previous", closure(install), .75 * closure(read("before-install")))
    runs = read("budget")
    if len(runs) != 3:
        raise ValueError("Expected three synchronized trials")
    for backend in ("memory", "jsonl", "sqlite"):
        rows = [run[backend] for run in runs]
        if any(len(r) != 5 or min(r) <= 0 for r in rows):
            raise ValueError("Expected RSS and four owner peaks")
        check(backend+" process high water KiB", max(r[0] for r in rows), 256*1024)
        check(backend+" owner bytes", max(max(r[1:]) for r in rows),
              (16 if backend == "memory" else 64)*1024**2)
if archive is not None and "direct_cost" in archive:
    direct = read("direct_cost")
    if (direct["hosts"]["native"] != read("agent")["native_sha256"] or
            direct["hosts"]["baseline"] != "49e64486bdac66a5168ddedf7f53b0acbfb299c0c64dde6b7fc2cd0cd968a619"):
        raise ValueError("Unexpected direct comparison binaries")
    for backend in ("memory", "jsonl", "sqlite"):
        scene = direct["results"][backend]
        if scene["shape"] != read("session_cost")["results"][backend]["shape"]:
            raise ValueError("Direct comparison shape changed")
        old, new = (scene["samples"][name] for name in ("baseline", "native"))
        turns = scene["shape"][1]
        expected = dict(messages=2*turns, bytes=1031*turns, events=23*turns)
        if any(r["outcome"] != expected or r["idle_sample_ms"] < 500 for r in old + new):
            raise ValueError("Direct comparison incomplete")
        for field in ("work_ms", "peak_rss_kib"):
            check("direct "+backend+" "+field, mid(new, field), 1.2*mid(old, field))
        if backend != "memory":
            check("direct "+backend+" wchar", mid(new, "wchar"), mid(old, "wchar"))
    for labelled in (0, 1):
        def allocation(key):
            rows = [r for r in read("metadata")[key] if r[0] == labelled]
            if len(rows) != 3 or any(r[1] <= 0 or r[2] <= 0 for r in rows):
                raise ValueError("Missing draft allocation samples")
            return median(r[2] for r in rows)
        check(f"draft bytes labelled={labelled}", allocation("native"), .2*allocation("baseline"))
    for backend in ("jsonl", "sqlite"):
        counts = read("snapshot_encoding")[backend]
        if counts != dict(messages=128, nodes=128, input_checks=128):
            raise ValueError(f"Unexpected encoder counts for {backend}: {counts}")
    arm = read("android")["runs"]
    if len(arm) < 3:
        raise ValueError("Expected at least three Android trials")
    for backend in ("memory", "jsonl", "sqlite"):
        rows = [run[backend] for run in arm]
        if any(len(r) != 5 or min(r) <= 0 for r in rows):
            raise ValueError("Incomplete Android trial")
        check(backend+" Android RSS KiB", max(r[0] for r in rows), 256*1024)
        check(backend+" Android owner bytes", max(max(r[1:]) for r in rows),
              (16 if backend == "memory" else 64)*1024**2)
if failed:
    raise SystemExit("Missed thresholds: " + ", ".join(failed))
