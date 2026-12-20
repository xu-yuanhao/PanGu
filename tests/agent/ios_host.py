"""Run the native embedded check on a disposable iPhone simulator."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid

BUNDLE = "org.pangu.sessioncheck"


def simctl(*args, env=None, timeout=60, capture=False):
    start = time.monotonic()
    print(f"simctl {args[0]} (limit {timeout}s)", flush=True)
    try:
        result = subprocess.run(
            ["xcrun", "simctl", *args], env=env, check=True, text=True,
            stdout=subprocess.PIPE if capture else None, timeout=timeout,
        )
        if capture:
            return result.stdout.strip()
    finally:
        print(f"simctl {args[0]} elapsed {time.monotonic() - start:.1f}s", flush=True)


def ready(device):
    # Boot completion alone does not exercise the app registry used by install.
    simctl("bootstatus", device, "-b", timeout=300)
    for attempt in range(3):
        try:
            simctl("listapps", device, timeout=30, capture=True)
            return
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            if attempt == 2:
                raise
            print("Waiting for simulator app registry", flush=True)
            time.sleep(2)


def cleanup(device):
    # Always try deletion, even if boot or shutdown failed. Keep the initial
    # exception visible on failure and fail a successful run if deletion fails.
    failed = sys.exc_info()[0] is not None
    for operation in ("shutdown", "delete"):
        try:
            simctl(operation, device, timeout=30)
        except (OSError, subprocess.SubprocessError) as exc:
            print(f"Simulator {device} cleanup: {exc}", file=sys.stderr)
            if operation == "delete" and not failed:
                raise


def check_result(path, timeout=60):
    deadline = time.monotonic() + timeout
    while not path.is_file():
        if time.monotonic() >= deadline:
            raise TimeoutError("iOS host did not report both session checks")
        time.sleep(0.2)
    result = path.read_text(encoding="utf-8")
    if result != "PASS JSONL SQLite":
        raise RuntimeError(f"iOS session check failed: {result!r}")
    print(result)


def run(app):
    if not (app / "PanGuSessionCheck").is_file():
        raise FileNotFoundError(app)
    runtimes = json.loads(simctl("list", "runtimes", "--json", capture=True))["runtimes"]
    ios = [r for r in runtimes if r["isAvailable"] and ".iOS-" in r["identifier"]]
    if not ios:
        raise RuntimeError("Install an iOS simulator runtime in Xcode")
    runtime = max(ios, key=lambda r: tuple(map(int, r["version"].split("."))))
    phones = [t for t in runtime["supportedDeviceTypes"] if t["name"].startswith("iPhone")]
    if not phones:
        raise RuntimeError("No supported iPhone simulator type")
    token = str(uuid.uuid4())
    device = str(uuid.UUID(simctl("create", "PanGu-" + token, phones[0]["identifier"],
                                  runtime["identifier"], capture=True)))
    try:
        print(f"Simulator {device} {runtime['identifier']} {phones[0]['name']}", flush=True)
        ready(device)
        try:
            simctl("install", device, str(app.resolve()), timeout=180)
        except subprocess.TimeoutExpired:
            # A fresh simulator has no previous copy. Require a real data
            # container before proceeding if the client missed the reply.
            print("Install timed out, checking installed bundle", flush=True)
        container = Path(simctl("get_app_container", device, BUNDLE, "data", capture=True))
        if not container.is_absolute() or not container.is_dir():
            raise RuntimeError("Simulator app has no data container")
        receipt = container / "tmp" / token
        if receipt.exists():
            raise RuntimeError("Unexpected pre-launch receipt")
        try:
            simctl("launch", device, BUNDLE, timeout=180,
                   env=dict(os.environ, SIMCTL_CHILD_PANGU_CHECK_ID=token))
        except subprocess.TimeoutExpired:
            print("Launch timed out, checking this launch's receipt", flush=True)
        check_result(receipt)
    finally:
        cleanup(device)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    run(parser.parse_args().app)
