"""Host fake-flash tests for the bounded durable observation outbox."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class OutboxHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        include = ROOT / "firmware" / "components" / "outbox" / "include"
        sources = [
            ROOT / "firmware" / "components" / "outbox" / "outbox.cpp",
            ROOT / "tests" / "outbox" / "fake_flash.cpp",
            ROOT / "tests" / "outbox" / "outbox_test.cpp",
        ]
        cls.binary = Path(cls.temp.name) / "outbox_test"
        subprocess.check_call([
            "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
            f"-I{include}", f"-I{ROOT / 'tests' / 'outbox'}",
            *[str(source) for source in sources],
            "-o", str(cls.binary),
        ])

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_fake_flash_outbox_suite(self):
        completed = subprocess.run([str(self.binary)], check=False, capture_output=True, text=True)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
