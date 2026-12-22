"""Host tests for the BLE receiver. No radio, device or real frame."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
COMPONENTS = ROOT / "firmware" / "components"
RECEIVER = COMPONENTS / "ble_receiver"
TESTS = ROOT / "tests"
CXX = os.environ.get("CXX", "clang++")
INCLUDES = [
    TESTS / "ble_receiver" / "fake_idf", RECEIVER / "include", RECEIVER,
    COMPONENTS / "observation" / "include", COMPONENTS / "observation",
    COMPONENTS / "door_decoder" / "include", COMPONENTS / "outbox" / "include",
    COMPONENTS / "device" / "include", TESTS / "observation", TESTS / "door_decoder",
]
FLAGS = ["-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic", *(f"-I{p}" for p in INCLUDES)]
SOURCES = [
    RECEIVER / "ble_receiver.cpp",
    COMPONENTS / "observation" / "observation.cpp",
    COMPONENTS / "observation" / "record_json.cpp",
    COMPONENTS / "door_decoder" / "door_decoder.cpp",
    COMPONENTS / "device" / "device.cpp",
    TESTS / "door_decoder" / "host_aes_ccm.cpp",
    TESTS / "ble_receiver" / "ble_receiver_test.cpp",
]


class BleReceiverHostTests(unittest.TestCase):
    def test_receiver_with_fake_nimble(self):
        for name, sanitize in (
            ("plain", []),
            ("sanitized", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                           "-fno-omit-frame-pointer", "-g"]),
        ):
            with self.subTest(build=name), tempfile.TemporaryDirectory() as directory:
                binary = Path(directory) / name
                subprocess.run([CXX, *FLAGS, *sanitize, *map(str, SOURCES), "-o", str(binary)],
                               check=True, timeout=180)
                done = subprocess.run(
                    [str(binary)], capture_output=True, text=True, timeout=120,
                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_unsafe_configurations_do_not_compile(self):
        source = str(RECEIVER / "ble_receiver.cpp")
        for option in ("ROLE_CENTRAL", "ROLE_PERIPHERAL", "ROLE_BROADCASTER", "EXT_ADV",
                       "HOST_QUEUE_CONG_CHECK", "LOG_LEVEL_DEBUG"):
            with self.subTest(option=option):
                done = subprocess.run(
                    [CXX, *FLAGS, f"-DCONFIG_BT_NIMBLE_{option}=1", "-fsyntax-only", source],
                    capture_output=True, text=True, timeout=60)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("#error", done.stderr)

    def test_receiver_logs_nothing(self):
        sources = [p for p in RECEIVER.rglob("*") if p.suffix in (".cpp", ".hpp")]
        self.assertEqual(len(sources), 4)
        for source in sources:
            text = source.read_text()
            for banned in ("ESP_LOG", "esp_log", "printf", "std::cout"):
                self.assertNotIn(banned, text)


if __name__ == "__main__":
    unittest.main()
