"""Terminate between nested commit and script settlement, then reopen."""
from pathlib import Path
import subprocess
import sys
import tempfile

failed = []
replay = ["--replay"] if "--replay" in sys.argv[2:] else []
for backend in ("jsonl", "sqlite"):
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "effects"
        cmd = [sys.argv[1], backend, Path(tmp) / "db", log]
        if "--parallel" in sys.argv[2:]:
            for action, code in (("crash", 99), ("resume", 0)):
                result = subprocess.run(cmd + [action, "--parallel"], timeout=8)
                if result.returncode != code or not log.exists() or log.read_bytes() != b"saved\n":
                    failed.append(backend + " " + action)
                    break
            continue
        assert subprocess.run(cmd + ["crash"] + replay, timeout=8).returncode == 99
        assert log.read_bytes() == b"saved\n"
        expected = b"saved\n"
        if replay:
            assert subprocess.run(cmd + ["second"] + replay, timeout=8).returncode == 99
            expected *= 2
            assert log.read_bytes() == expected
        if subprocess.run(cmd + ["resume"] + replay, timeout=8).returncode:
            failed.append(backend)
            assert log.read_bytes() == expected
            continue
        if not replay:
            image, = Path(tmp).glob("effects.image-*.png")
            assert image.read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        subprocess.run(cmd + ["rollback"], timeout=8, check=True)
        if subprocess.run(cmd + ["readback"], timeout=8).returncode:
            failed.append(backend + " store")
        else:
            subprocess.run(cmd + ["deleted"], timeout=8, check=True)
            assert b"x" * 60000 in Path(tmp, "effects.output.txt").read_bytes()
        assert log.read_bytes() == expected

if failed:
    sys.exit("Resume failed for " + ", ".join(failed))
