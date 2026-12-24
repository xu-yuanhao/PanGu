"""Check all three complete guest runs before publishing any medians."""
import hashlib
import json
import subprocess
import re
import os
from pathlib import Path
from statistics import median

from full import CASES, ROOT, ARCH

BASE = ROOT / "build/p1full"
PROFILES = {"memory", "jsonl", "sqlite"}


def require(value, label):
    if not value:
        raise ValueError(label)


def check(arch):
    root = BASE / arch
    size = json.loads((root / "size.json").read_text())
    with (root / "full.ext2").open("rb") as disk:
        require(hashlib.file_digest(disk, "sha256").hexdigest() == size["disk_sha256"], arch)
    libs = size["libraries"]
    require(sum(v["bytes"] for v in libs.values()) == size["shared_bytes"], arch)
    require(size["runtime_with_ca_bytes"] == size["stripped_cli_bytes"] +
            size["shared_bytes"] + size["ca_bytes"], arch)
    # Verify bytes in the shipped disk, including already installed Buildroot libraries.
    for name, info in {**libs, "/usr/bin/pangu": {"sha256": size["cli_sha256"]}}.items():
        data = subprocess.check_output(["/usr/sbin/debugfs", "-R", "cat " + name,
                                        root / "full.ext2"], stderr=subprocess.DEVNULL)
        require(hashlib.sha256(data).hexdigest() == info["sha256"], name)
    ca = subprocess.check_output(["/usr/sbin/debugfs", "-R",
                                  "cat /etc/ssl/certs/ca-certificates.crt", root / "full.ext2"],
                                 stderr=subprocess.DEVNULL)
    require(len(ca) == size["ca_bytes"], arch)
    size["ca_sha256"] = hashlib.sha256(ca).hexdigest()
    size["sdk_with_shared_and_ca_bytes"] = size["sdk_with_shared_bytes"] + len(ca)
    runs = []
    for trial in range(1, 4):
        path = BASE / f"audit{trial}{arch}.jsonl"
        rows = [json.loads(s) for s in path.read_text().splitlines()]
        require(all("failure" not in r for r in rows), path)
        require([r["case"] for r in rows] == ["boot", "loader", *CASES], path)
        boot, loader = rows[:2]
        require(boot["machine"] == ARCH[arch] and boot["physical_kib"] == 262144
                and boot["seconds"] <= 180 and boot["swap_kib"] == 0, path)
        matched = set()
        for soname in loader["files"]:
            target = soname
            seen = set()
            while target not in libs:
                require(target not in seen, soname)
                seen.add(target)
                meta = subprocess.check_output(
                    ["/usr/sbin/debugfs", "-R", "stat " + target, root / "full.ext2"],
                    stderr=subprocess.DEVNULL, text=True)
                link = re.search(r'^Fast link dest: "([^"]+)"', meta, re.M)
                require(link, target)
                target = os.path.normpath(Path(target).parent / link[1])
            matched.add(target)
        require(matched == set(libs), path)
        for r in rows:
            case = r["case"]
            require(r.pop("arch") == arch and r.pop("trial") == trial and "failure" not in r, case)
            if case in ("boot", "loader"):
                continue
            require(r["peak_kib"] > 0 and r["elapsed_ms"] > 0, case)
            if case not in PROFILES | {"startup-cli"}:
                require(r["reopen_kib"] > 0, case)
            if "tui" in case:
                require(r["startup_ms"] > 0 and r["idle_rss_kib"] > 0, case)
            for k in list(r):
                if not r[k] and k not in ("output_bytes",) and not (
                        k == "idle_cpu_ms" and "tui" in case):
                    del r[k]
        runs.append({r.pop("case"): r for r in rows})
    stats = {"boot": {"seconds": median(run["boot"]["seconds"] for run in runs),
                      "max_seconds": max(run["boot"]["seconds"] for run in runs)}}
    for case in CASES:
        stats[case] = {k: median(run[case][k] for run in runs) for k in runs[0][case]}
        stats[case]["max_peak_kib"] = max(run[case]["peak_kib"] for run in runs)
        if "reopen_kib" in stats[case]:
            stats[case]["max_reopen_kib"] = max(run[case]["reopen_kib"] for run in runs)
    return dict(size=size, trials=runs, medians_and_maxima=stats,
                idle_median_within_10ms={c: stats[c]["idle_cpu_ms"] <= 10
                                        for c in CASES if "tui" in c})


if __name__ == "__main__":
    result = dict(
        platform="WSL2 / QEMU 8.2.2 TCG, 1 vCPU, 256 MiB, no swap, Buildroot 2025.02.21 Linux 6.12.27 musl",
        build="GCC 13.3 Release -O2 -g0 -DNDEBUG default product + profiles, libgit2 0060d9cf, curl 8.23.0 OpenSSL 3.5.10",
        conditions="Three staggered pairs of guests, overlapping host regression. Guest monotonic clock. No hardware inference.",
        timing="tui after guest drop_caches, warm-tui next. fork to Current leaf, 100x32 PTY. CPU ticks over next 500ms. startup-cli is fork to empty create exit.",
        peak="Guest wait4 ru_maxrss KiB. CLI open measured separately. Profile includes internal validation. Maxima across three trials.",
        live="deepseek-flash over HTTPS, defaultTools=[read], fresh random guest file, read result and final answer verified on reopen. No private data recorded.",
        load="memory 2000 turns, jsonl/sqlite 64. long-* 64 via deterministic SSE, 16 x 64 B, sql means SQLite, otherwise JSONL.",
        limits="C11 open. No same-board Pi or original-version comparison. Hardware, external utilities and optional plugins excluded.",
        boards={arch: check(arch) for arch in ("arm32", "arm64")})
    path = ROOT / "docs/measurements/p1-full-qemu-linux.json"
    path.write_text(json.dumps(result, indent=2) + "\n")
