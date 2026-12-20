"""Host tests for the M1 opaque-page and idempotent-event contract."""

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class M1DeviceCoreTest(unittest.TestCase):
    def test_host_contract(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            binary = Path(directory) / (
                "m1_device_core_test.exe" if os.name == "nt" else "m1_device_core_test"
            )
            command = [
                *compiler,
                "-std=c++20",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                "-I",
                str(ROOT / "main"),
                str(ROOT / "main/study/m1_device_core.cc"),
                str(ROOT / "scripts/tests/m1_device_core_test.cc"),
                "-o",
                str(binary),
            ]
            completed = subprocess.run(command, capture_output=True, text=True, check=False)
            self.assertEqual(completed.returncode, 0, completed.stderr)
            completed = subprocess.run(
                [str(binary)], capture_output=True, text=True, check=False
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertIn("passed", completed.stdout)


if __name__ == "__main__":
    unittest.main()
