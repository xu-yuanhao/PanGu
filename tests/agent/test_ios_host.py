"""Exercise simctl failure paths without claiming simulator acceptance."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import uuid

import ios_host


class SimulatorTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root / "PanGuSessionCheck").touch()
        (self.root / "tmp").mkdir()
        self.device = str(uuid.uuid4())
        self.calls = []
        self.result = "PASS JSONL SQLite"
        self.fail = set()
        fake = patch.object(ios_host, "simctl", self.command)
        fake.start()
        self.addCleanup(fake.stop)

    def command(self, op, *args, **options):
        self.calls.append(op)
        if op == "list":
            return json.dumps({"runtimes": [dict(isAvailable=True, version="18.0",
                identifier="test.iOS-18", supportedDeviceTypes=[
                    dict(name="iPhone", identifier="test.phone")])]})
        if op == "create":
            return self.device
        self.assertEqual(args[0], self.device)
        if op == "launch" and self.result:
            token = options["env"]["SIMCTL_CHILD_PANGU_CHECK_ID"]
            (self.root / "tmp" / token).write_text(self.result)
        if op in self.fail:
            self.fail.remove(op)
            raise subprocess.TimeoutExpired(op, options.get("timeout", 60))
        if op == "get_app_container":
            return str(self.root)

    @patch.object(ios_host.time, "sleep")
    def test_slow_registry_and_lost_replies(self, sleep):
        self.fail = {"listapps", "install", "launch", "shutdown"}
        ios_host.run(self.root)
        self.assertEqual(self.calls[2:], ["bootstatus", "listapps", "listapps",
            "install", "get_app_container", "launch", "shutdown", "delete"])

    def test_cleanup_cannot_mask_storage_failure(self):
        self.result = "FAIL session.sqlite embedded.c 83"
        self.fail = {"shutdown", "delete"}
        with self.assertRaisesRegex(RuntimeError, "FAIL session.sqlite"):
            ios_host.run(self.root)
        self.assertEqual(self.calls[-2:], ["shutdown", "delete"])

    def test_stale_receipt_does_not_pass(self):
        (self.root / "tmp" / str(uuid.uuid4())).write_text(self.result)
        self.result = None
        self.fail = {"launch"}
        with patch.object(ios_host.time, "monotonic", side_effect=[0, 61]):
            with self.assertRaisesRegex(TimeoutError, "did not report"):
                ios_host.run(self.root)
        self.assertEqual(self.calls[-2:], ["shutdown", "delete"])

    def test_install_requires_container(self):
        self.fail = {"install", "get_app_container"}
        with self.assertRaises(subprocess.TimeoutExpired):
            ios_host.run(self.root)
        self.assertNotIn("launch", self.calls)
        self.assertEqual(self.calls[-2:], ["shutdown", "delete"])


if __name__ == "__main__":
    unittest.main()
