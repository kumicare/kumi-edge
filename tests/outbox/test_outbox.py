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
        cls.sanitized = Path(cls.temp.name) / "outbox_test_asan"
        common = [
            "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
            f"-I{include}", f"-I{ROOT / 'tests' / 'outbox'}",
            *[str(source) for source in sources],
        ]
        subprocess.check_call(common + ["-o", str(cls.binary)])
        subprocess.check_call(common + [
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-o", str(cls.sanitized),
        ])
        usage_dir = Path(cls.temp.name) / "su"
        usage_dir.mkdir()
        subprocess.check_call([
            "clang++", "-std=c++17", "-fstack-usage",
            f"-I{include}",
            str(ROOT / "firmware" / "components" / "outbox" / "outbox.cpp"),
            "-c", "-o", str(usage_dir / "outbox.o"),
        ])
        su_files = list(usage_dir.glob("*.su"))
        if not su_files:
            raise AssertionError("missing -fstack-usage output")
        for line in su_files[0].read_text().splitlines():
            parts = line.split("\t")
            if len(parts) < 2:
                continue
            used = int(parts[1])
            if used > 1024:
                raise AssertionError(f"stack usage {used} exceeds 1024: {line}")

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def test_fake_flash_outbox_suite(self):
        completed = subprocess.run([str(self.binary)], check=False, capture_output=True, text=True)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)

    def test_sanitized_fake_flash_outbox_suite(self):
        completed = subprocess.run(
            [str(self.sanitized)], check=False, capture_output=True, text=True,
            env={**dict(**__import__("os").environ), "ASAN_OPTIONS": "detect_leaks=0"},
        )
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
