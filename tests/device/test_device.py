"""Host tests for per-board provisioning, health separation, and secret redaction."""

from pathlib import Path
import os
import plistlib
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
COMPONENT = ROOT / "firmware" / "components" / "device"
TEST_CPP = Path(__file__).with_name("device_test.cpp")
SOURCES = [COMPONENT / "device.cpp", TEST_CPP]
INCLUDE = COMPONENT / "include"

PRIVATE_MARKERS = (
    "synthetic-mqtt-secret",
    "synthetic-wifi-secret",
    "SYNTHETIC-TEST-CA",
    "SYNTHETIC-TEST-CERT",
    "SYNTHETIC-TEST-KEY",
    "lab-ssid",
    "device-user",
)


def compile_host(output, extra=None):
    command = [
        os.environ.get("CXX", "clang++"),
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{INCLUDE}",
        str(COMPONENT / "device.cpp"),
        str(TEST_CPP),
        "-o",
        str(output),
    ]
    if extra:
        command[1:1] = extra
    subprocess.run(command, check=True, timeout=30)


class DeviceHostTests(unittest.TestCase):
    def test_native_provisioning_and_health(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "device_test"
            compile_host(executable)
            subprocess.run([str(executable)], check=True, timeout=5)

    def test_clang_analyzer_has_no_diagnostics(self):
        with tempfile.TemporaryDirectory() as directory:
            plist = Path(directory) / "analysis.plist"
            for source, name in ((TEST_CPP, "test.plist"), (COMPONENT / "device.cpp", "device.plist")):
                plist = Path(directory) / name
                subprocess.run(
                    [
                        os.environ.get("CXX", "clang++"),
                        "--analyze",
                        "-std=c++17",
                        f"-I{INCLUDE}",
                        str(source),
                        "-o",
                        str(plist),
                    ],
                    check=True,
                    timeout=30,
                )
                with plist.open("rb") as handle:
                    diagnostics = plistlib.load(handle)["diagnostics"]
                self.assertEqual(diagnostics, [])

    def test_sources_have_no_compiled_private_defaults(self):
        forbidden = (
            "BEGIN PRIVATE KEY",
            "BEGIN RSA PRIVATE KEY",
            "BEGIN CERTIFICATE",
            "MQTT_PASSWORD=",
            "BLE_BINDKEY=",
        )
        for path in COMPONENT.rglob("*"):
            if not path.is_file():
                continue
            text = path.read_text(encoding="utf-8")
            for marker in forbidden:
                self.assertNotIn(marker, text, f"{path} contains {marker}")
            for marker in PRIVATE_MARKERS:
                self.assertNotIn(marker, text, f"{path} contains test secret {marker}")

    def test_formatted_output_omits_injected_secrets(self):
        with tempfile.TemporaryDirectory() as directory:
            executable = Path(directory) / "device_test"
            compile_host(executable)
            # The native test already asserts redaction; also scan a rebuilt binary's
            # source-independent runtime by re-running and checking process output.
            completed = subprocess.run(
                [str(executable)], check=True, timeout=5, capture_output=True, text=True
            )
            blob = completed.stdout + completed.stderr
            for marker in PRIVATE_MARKERS:
                self.assertNotIn(marker, blob)


if __name__ == "__main__":
    unittest.main()
