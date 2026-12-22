"""Host tests for the Wi-Fi and SNTP adapters. No network, device or credentials."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
COMPONENTS = ROOT / "firmware" / "components"
NETWORK = COMPONENTS / "network"
TESTS = ROOT / "tests" / "network"
CXX = os.environ.get("CXX", "clang++")
FLAGS = [
    "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
    f"-I{TESTS / 'fake_idf'}", f"-I{NETWORK / 'include'}", f"-I{NETWORK}",
    f"-I{COMPONENTS / 'connectivity'}",
]
SOURCES = sorted(NETWORK.glob("*.cpp"))


class NetworkHostTests(unittest.TestCase):
    def test_adapters_with_fake_idf(self):
        for name, sanitize in (
            ("plain", []),
            ("sanitized", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                           "-fno-omit-frame-pointer", "-g"]),
        ):
            with self.subTest(build=name), tempfile.TemporaryDirectory() as directory:
                binary = Path(directory) / name
                subprocess.run(
                    [CXX, *FLAGS, *sanitize, *map(str, SOURCES), str(TESTS / "network_test.cpp"),
                     "-o", str(binary)],
                    check=True, timeout=180)
                done = subprocess.run(
                    [str(binary)], capture_output=True, text=True, timeout=60,
                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_unsafe_configurations_do_not_compile(self):
        source = str(NETWORK / "esp_wifi_adapter.cpp")
        for option in ("CONFIG_LOG_TAG_LEVEL_IMPL_NONE", "CONFIG_ESP_WIFI_DEBUG_PRINT",
                       "CONFIG_ESP_WIFI_ENABLE_ROAMING_APP"):
            with self.subTest(option=option):
                done = subprocess.run([CXX, *FLAGS, f"-D{option}=1", "-fsyntax-only", source],
                                      capture_output=True, text=True, timeout=60)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("#error", done.stderr)

    def test_adapters_log_nothing(self):
        self.assertEqual(len(SOURCES), 3)
        for source in SOURCES:
            text = source.read_text()
            for banned in ("ESP_LOG_LEVEL", "ESP_LOGE", "ESP_LOGW", "ESP_LOGI", "ESP_LOGD",
                           "ESP_LOGV", "esp_log_write", "printf", "std::cout"):
                self.assertNotIn(banned, text)


if __name__ == "__main__":
    unittest.main()
