"""Run the native embedded check on a disposable iPhone simulator."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import time
import uuid

BUNDLE = "org.pangu.sessioncheck"


def simctl(*args, env=None, timeout=90):
    return subprocess.run(
        ["xcrun", "simctl", *args], env=env, check=True, text=True,
        stdout=subprocess.PIPE, timeout=timeout,
    ).stdout.strip()


def check_result(path, timeout=30):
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
    runtimes = json.loads(simctl("list", "runtimes", "--json"))["runtimes"]
    ios = [r for r in runtimes if r["isAvailable"] and ".iOS-" in r["identifier"]]
    if not ios:
        raise RuntimeError("Install an iOS simulator runtime in Xcode")
    runtime = max(ios, key=lambda r: tuple(map(int, r["version"].split("."))))
    phones = [t for t in runtime["supportedDeviceTypes"] if t["name"].startswith("iPhone")]
    if not phones:
        raise RuntimeError("No supported iPhone simulator type")
    token = str(uuid.uuid4())
    device = str(uuid.UUID(simctl("create", "PanGu-" + token, phones[0]["identifier"],
                                  runtime["identifier"])))
    try:
        simctl("boot", device)
        simctl("bootstatus", device, "-b", timeout=300)
        simctl("install", device, str(app.resolve()))
        simctl("launch", device, BUNDLE, env=dict(os.environ, SIMCTL_CHILD_PANGU_CHECK_ID=token))
        container = Path(simctl("get_app_container", device, BUNDLE, "data"))
        check_result(container / "tmp" / token)
    finally:
        try:
            simctl("shutdown", device)
        finally:
            simctl("delete", device)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    run(parser.parse_args().app)
