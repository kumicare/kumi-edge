"""Host tests for NVS board settings. No device, network or real credentials."""
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[2]
COMPONENTS = ROOT / "firmware" / "components"
SETTINGS = COMPONENTS / "settings"
TESTS = ROOT / "tests" / "settings"
CXX = os.environ.get("CXX", "clang++")
FLAGS = [
    "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic", f"-I{TESTS}",
    f"-I{SETTINGS / 'include'}", f"-I{COMPONENTS / 'device' / 'include'}",
]
SHARED = [SETTINGS / "settings.cpp", COMPONENTS / "device" / "device.cpp"]
MAX_STACK_BYTES = 1024


def encode_image(fields):
    """The encoder a provisioning tool needs, written from the README."""
    payload = b"".join(struct.pack(">BH", tag, len(value)) + value for tag, value in fields)
    covered = struct.pack(">BH", 1, len(payload)) + payload
    return b"\xa5KCF" + covered[:3] + struct.pack(">I", zlib.crc32(covered)) + payload


class SettingsHostTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def build(self, name, sources, extra=()):
        binary = self.temp / name
        subprocess.run(
            [CXX, *FLAGS, *extra, *map(str, [*SHARED, *sources]), "-o", str(binary)],
            check=True, timeout=180)
        return binary

    def build_and_run(self, name, sources, extra=()):
        for suffix, sanitize in (
            ("plain", []),
            ("sanitized", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                           "-fno-omit-frame-pointer", "-g"]),
        ):
            with self.subTest(build=suffix):
                binary = self.build(f"{name}_{suffix}", sources, [*extra, *sanitize])
                done = subprocess.run(
                    [str(binary)], capture_output=True, text=True, timeout=120,
                    env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_core_with_fake_store(self):
        self.build_and_run("settings", [TESTS / "settings_test.cpp"])

    def test_esp_adapter_with_fake_nvs(self):
        self.build_and_run(
            "esp_store", [SETTINGS / "esp_nvs_store.cpp", TESTS / "esp_store_test.cpp"],
            [f"-I{TESTS / 'fake_idf'}"])

    def test_documented_format_matches_an_independent_encoder(self):
        binary = self.build("inspect", [TESTS / "settings_test.cpp"])
        pem = b"-----BEGIN SYNTHETIC-----\nX\n-----END SYNTHETIC-----\n"
        fields = [
            (1, b"board-a"), (2, b"gateway-a"), (3, b"home-1"), (4, b"door-1"), (5, b"\x01"),
            (6, b"\x01"), (7, b"synthetic-ssid"), (8, b"synthetic-wifi"), (9, b"broker.test"),
            (10, struct.pack(">H", 8883)), (11, b"client-a"), (12, b"synthetic-user"),
            (13, b"synthetic-mqtt"), (14, b"\x01"), (15, pem), (18, b"synthetic-key-16"),
        ]

        def inspect(image):
            return subprocess.run([str(binary), "inspect"], input=image, check=True,
                                  capture_output=True, timeout=10).stdout.decode().strip()

        self.assertEqual(inspect(encode_image(fields)), "profile=ok store=ok")
        self.assertEqual(inspect(encode_image(fields[:-1])),
                         "profile=invalid store=ok missing=sensor_bindkey")

    def test_core_is_freestanding_and_small(self):
        obj = self.temp / "settings.o"
        subprocess.run(
            [CXX, *FLAGS, "-fno-exceptions", "-fno-rtti", "-fstack-usage", "-c",
             str(SETTINGS / "settings.cpp"), "-o", str(obj)],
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

    def test_component_neither_logs_nor_erases_nvs(self):
        for path in [*SETTINGS.rglob("*.cpp"), *SETTINGS.rglob("*.hpp")]:
            source = path.read_text()
            for banned in ("ESP_LOG", "printf", "std::cout", "nvs_flash_erase", "nvs_flash_deinit",
                           "nvs_erase_all", "esp_partition"):
                self.assertNotIn(banned, source, path.name)
        adapter = (SETTINGS / "esp_nvs_store.cpp").read_text()
        self.assertEqual(re.findall(r"nvs_open\w*\((\w+)", adapter), ["kNvsNamespace"])


if __name__ == "__main__":
    unittest.main()
