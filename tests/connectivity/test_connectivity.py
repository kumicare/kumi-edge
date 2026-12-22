"""Build and run connectivity tests using host-only adapters."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class ConnectivityTest(unittest.TestCase):
    def test_native_state_machine(self):
        source = Path(__file__).with_name("connectivity_test.cpp").resolve()
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "connectivity_test"
            subprocess.run(
                [
                    os.environ.get("CXX", "c++"),
                    "-std=c++17",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pedantic",
                    str(source),
                    "-o",
                    str(executable),
                ],
                check=True,
                timeout=30,
            )
            subprocess.run([str(executable)], check=True, timeout=5)
