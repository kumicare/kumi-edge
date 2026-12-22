"""Host tests for the MQTT publisher. No network, broker, device or credentials."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
COMPONENTS = ROOT / "firmware" / "components"
PUBLISHER = COMPONENTS / "publisher"
TESTS = ROOT / "tests"
CXX = os.environ.get("CXX", "clang++")
FLAGS = [
    "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
    f"-I{PUBLISHER / 'include'}", f"-I{COMPONENTS / 'outbox' / 'include'}",
]
SHARED = [
    PUBLISHER / "publisher.cpp",
    COMPONENTS / "outbox" / "outbox.cpp",
    TESTS / "outbox" / "fake_flash.cpp",
]
FAKE_IDF = TESTS / "publisher" / "fake_idf"
MAX_STACK_BYTES = 1024


class PublisherHostTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def build_and_run(self, name, sources, extra):
        for suffix, sanitize in (
            ("plain", []),
            ("sanitized", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                           "-fno-omit-frame-pointer", "-g"]),
        ):
            with self.subTest(build=suffix):
                binary = self.temp / f"{name}_{suffix}"
                subprocess.run(
                    [CXX, *FLAGS, *extra, *sanitize, f"-I{TESTS / 'outbox'}",
                     *map(str, [*SHARED, *sources]), "-o", str(binary)],
                    check=True, timeout=180)
                done = subprocess.run(
                    [str(binary)], capture_output=True, text=True, timeout=60,
                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_state_machine_with_fake_broker(self):
        self.build_and_run("publisher", [TESTS / "publisher" / "publisher_test.cpp"], [])

    def test_esp_adapter_with_fake_idf(self):
        self.build_and_run(
            "esp_transport",
            [PUBLISHER / "esp_mqtt_transport.cpp", TESTS / "publisher" / "esp_transport_test.cpp"],
            [f"-I{FAKE_IDF}"])

    def test_state_machine_is_freestanding_and_small(self):
        obj = self.temp / "publisher.o"
        subprocess.run(
            [CXX, *FLAGS, "-fno-exceptions", "-fno-rtti", "-fstack-usage", "-c",
             str(PUBLISHER / "publisher.cpp"), "-o", str(obj)],
            check=True, timeout=60)
        frames = obj.with_suffix(".su").read_text().splitlines()
        self.assertTrue(frames)
        for line in frames:
            self.assertLessEqual(int(line.split("\t")[1]), MAX_STACK_BYTES, line)
        # Neither heap calls nor any output function may be referenced.
        symbols = subprocess.run(["nm", "-u", str(obj)], check=True, capture_output=True,
                                 text=True).stdout
        for banned in ("malloc", "calloc", "_Znw", "_Zna", "printf", "puts"):
            self.assertNotIn(banned, symbols)

    def test_adapter_logs_nothing(self):
        source = (PUBLISHER / "esp_mqtt_transport.cpp").read_text()
        for banned in ("ESP_LOG", "printf", "std::cout"):
            self.assertNotIn(banned, source)


if __name__ == "__main__":
    unittest.main()
