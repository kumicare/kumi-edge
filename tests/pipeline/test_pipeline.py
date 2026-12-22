"""Host tests for the owner pipeline: the merged components with a simulated board."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from Crypto.Cipher import AES

ROOT = Path(__file__).resolve().parents[2]
COMPONENTS = ROOT / "firmware" / "components"
PIPELINE = COMPONENTS / "pipeline"
TESTS = ROOT / "tests"
CXX = os.environ.get("CXX", "clang++")
PARTS = ("pipeline", "device", "door_decoder", "observation", "outbox", "publisher", "settings")
FLAGS = [
    "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
    f"-I{COMPONENTS / 'connectivity'}", *(f"-I{COMPONENTS / name / 'include'}" for name in PARTS),
]
FAKES = [f"-I{TESTS / name}"
         for name in ("outbox", "publisher", "settings", "observation", "door_decoder")]
SOURCES = [
    PIPELINE / "pipeline.cpp",
    COMPONENTS / "device" / "device.cpp",
    COMPONENTS / "door_decoder" / "door_decoder.cpp",
    COMPONENTS / "observation" / "observation.cpp",
    COMPONENTS / "observation" / "record_json.cpp",
    COMPONENTS / "outbox" / "outbox.cpp",
    COMPONENTS / "publisher" / "publisher.cpp",
    COMPONENTS / "settings" / "settings.cpp",
    TESTS / "door_decoder" / "host_aes_ccm.cpp",
    TESTS / "outbox" / "fake_flash.cpp",
    TESTS / "pipeline" / "pipeline_test.cpp",
]
SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer", "-g"]
RUN_ENV = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}
MAX_STACK_BYTES = 1024

# Synthetic key and MAC. Never used by a device and not a household secret.
KEY = bytes(range(16))
MAC = bytes.fromhex("a1b2c3d4e5f6")
FRAME_COUNT = 60


def door_frame(index):
    """OPEN and CLOSED in turn, with a 32-bit little-endian counter."""
    counter = (250 + index).to_bytes(4, "little")
    header = b"\x58\x58\x8b\x09" + counter[:1] + MAC
    cipher = AES.new(KEY, AES.MODE_CCM, nonce=MAC + header[2:5] + counter[1:], mac_len=4)
    cipher.update(b"\x11")
    encrypted, tag = cipher.encrypt_and_digest(bytes([0x19, 0x10, 1, index % 2]))
    return header + encrypted + counter[1:] + tag


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


contract = load_module("kumi_pipeline_contract", TESTS / "observations" / "support.py")
reference = load_module("kumi_pipeline_reference", TESTS / "observations" / "reconcile.py")


class PipelineHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.temp = Path(temp.name)
        cls.frames = [door_frame(i) for i in range(FRAME_COUNT)]
        rows = ",\n".join("{" + ",".join(map(str, frame)) + "}" for frame in cls.frames)
        (cls.temp / "frames.hpp").write_text(
            "#pragma once\n#include <cstdint>\n"
            f"constexpr std::uint8_t kKey[16] = {{{','.join(map(str, KEY))}}};\n"
            f"constexpr int kFrameCount = {FRAME_COUNT};\n"
            f"constexpr int kFrameLen = {len(cls.frames[0])};\n"
            f"constexpr std::uint8_t kFrames[kFrameCount][kFrameLen] = {{\n{rows}}};\n")

    def build(self, name, extra):
        binary = self.temp / name
        subprocess.run([CXX, *FLAGS, *FAKES, f"-I{self.temp}", *extra, *map(str, SOURCES),
                        "-o", str(binary)], check=True, timeout=300)
        return binary

    def run_binary(self, binary, *args):
        done = subprocess.run([str(binary), *args], capture_output=True, text=True, timeout=300,
                              env=RUN_ENV)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        return done.stdout

    def test_scenarios(self):
        for name, extra in (("plain", ["-O1"]), ("sanitized", ["-O1", *SANITIZE])):
            with self.subTest(build=name):
                self.run_binary(self.build(name, extra))

    def test_two_gateways_hear_the_same_frames(self):
        lines = self.run_binary(self.build("gateways", []), "two-gateways").splitlines()
        self.assertEqual(len(lines), 12)
        schema = contract.observation_validator()
        records = []
        for line in lines:
            topic, payload = line.split(" ", 1)
            record = json.loads(payload)
            schema.validate(record)
            self.assertEqual(topic, "care/observation/v1/home/home-one/gateway/"
                             f"{record['gatewayId']}/device/{record['deviceId']}")
            self.assertEqual(record["source"], "XIAOMI_BLE")
            records.append(record)
        first, second = records[:6], records[6:]
        self.assertEqual({r["gatewayId"] for r in first}, {"gateway-one"})
        self.assertEqual({r["gatewayId"] for r in second}, {"gateway-two"})
        digests = [hashlib.sha256(frame).hexdigest() for frame in self.frames[:6]]
        for side in (first, second):
            self.assertEqual([r["frameEvidence"]["digest"] for r in side], digests)
        self.assertEqual(len({r["observationId"] for r in records}), 12)
        self.assertEqual(len({r["bootId"] for r in records}), 2)
        result = reference.reconcile(records)
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED"] * 3)

    def test_core_has_no_heap_and_small_frames(self):
        obj = self.temp / "pipeline.o"
        subprocess.run(
            [CXX, *FLAGS, "-fno-exceptions", "-fno-rtti", "-fstack-usage", "-c",
             str(PIPELINE / "pipeline.cpp"), "-o", str(obj)], check=True, timeout=120)
        frames = obj.with_suffix(".su").read_text().splitlines()
        self.assertTrue(frames)
        for line in frames:
            self.assertLessEqual(int(line.split("\t")[1]), MAX_STACK_BYTES, line)
        symbols = subprocess.run(["nm", "-u", str(obj)], check=True, capture_output=True,
                                 text=True).stdout.split()
        for banned in ("malloc", "calloc", "realloc", "printf", "puts"):
            self.assertNotIn(banned, [symbol.lstrip("_") for symbol in symbols])
        self.assertFalse([s for s in symbols if s.lstrip("_").startswith(("Znw", "Zna"))])

    def test_component_logs_nothing(self):
        for source in PIPELINE.rglob("*.[ch]pp"):
            for banned in ("ESP_LOG", " printf", "std::cout", "std::printf"):
                self.assertNotIn(banned, source.read_text(), source.name)


if __name__ == "__main__":
    unittest.main()
