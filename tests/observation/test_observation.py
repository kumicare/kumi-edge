"""Host tests for the observation-v1 writer. Synthetic frames only, no device."""
from datetime import datetime, timedelta, timezone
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
OBSERVATION = COMPONENTS / "observation"
DECODER = COMPONENTS / "door_decoder"
TESTS = ROOT / "tests"
CXX = os.environ.get("CXX", "clang++")
FLAGS = [
    "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pedantic",
    f"-I{OBSERVATION / 'include'}", f"-I{OBSERVATION}", f"-I{DECODER / 'include'}",
    f"-I{COMPONENTS / 'outbox' / 'include'}", f"-I{TESTS / 'door_decoder'}",
]
CORE = [OBSERVATION / "observation.cpp", OBSERVATION / "record_json.cpp"]
SHARED = [*CORE, DECODER / "door_decoder.cpp", TESTS / "door_decoder" / "host_aes_ccm.cpp"]
SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-fno-omit-frame-pointer", "-g"]
RUN_ENV = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}
MAX_STACK_BYTES = 1024
OUTBOX_MAX_PAYLOAD = 960

# Synthetic key and MAC. Never used by a device and not a household secret.
KEY = bytes(range(16))
MAC = bytes.fromhex("a1b2c3d4e5f6")
STATES = {"OPEN": 0, "CLOSED": 1, "LEFT_OPEN": 2}
EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


def load_module(name, path):
    # By file path, so tests/observations never enters sys.path.
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


contract = load_module("kumi_observation_contract", TESTS / "observations" / "support.py")
reference = load_module("kumi_observation_reference", TESTS / "observations" / "reconcile.py")


def door_frame(event, combined):
    """Encrypt a door frame whose 32-bit little-endian counter is `combined`."""
    counter = combined.to_bytes(4, "little")
    header = b"\x58\x58\x8b\x09" + counter[:1] + MAC
    cipher = AES.new(KEY, AES.MODE_CCM, nonce=MAC + header[2:5] + counter[1:], mac_len=4)
    cipher.update(b"\x11")
    encrypted, tag = cipher.encrypt_and_digest(bytes([0x19, 0x10, 1, STATES[event]]))
    return header + encrypted + counter[1:] + tag


def unix_ms(text):
    return (datetime.fromisoformat(text.upper().replace("Z", "+00:00")) - EPOCH) // timedelta(
        milliseconds=1)


def reception(frame, rssi=-61, monotonic=5000, clock=None, source="synthetic"):
    """`clock` is (unix_ms, anchor_ms, valid_until_ms) or None."""
    synced, (wall, anchor, until) = int(clock is not None), clock or (0, 0, 0)
    return f"{frame.hex()} {rssi} {monotonic} {synced} {wall} {anchor} {until} {source}"


class ObservationHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temp.cleanup)
        cls.temp = Path(temp.name)
        cls.cli = cls.compile("record_cli", "record_cli.cpp", SANITIZE)
        cls.schema = contract.observation_validator()

    @classmethod
    def compile(cls, name, source, extra):
        binary = cls.temp / name
        subprocess.run(
            [CXX, *FLAGS, *extra, *map(str, [*SHARED, TESTS / "observation" / source]),
             "-o", str(binary)],
            check=True, timeout=180)
        return binary

    def run_cli(self, receptions, device="front-door", gateway="gateway-a", boot=1, sequence=1,
                random_start=0):
        config = f"{device} {gateway} {boot} {sequence} {random_start} {KEY.hex()}"
        done = subprocess.run([str(self.cli)], input="\n".join([config, *receptions]) + "\n",
                              capture_output=True, text=True, timeout=60, env=RUN_ENV)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        lines = done.stdout.splitlines()
        self.assertEqual(len(lines), len(receptions))
        return lines

    def records(self, receptions, **config):
        out = []
        for line in self.run_cli(receptions, **config):
            status, _, observation_id, payload = line.split(" ", 3)
            self.assertEqual(status, "OK")
            self.assertLessEqual(len(payload.encode()), OUTBOX_MAX_PAYLOAD)
            record = json.loads(payload)
            self.schema.validate(record)
            self.assertEqual(json.dumps(record, separators=(",", ":")), payload)
            self.assertEqual(record["observationId"], observation_id)
            out.append(record)
        return out

    def test_unit_tests(self):
        for name, extra in (("plain", []), ("sanitized", SANITIZE)):
            with self.subTest(build=name):
                binary = self.compile(f"unit_{name}", "observation_test.cpp", extra)
                done = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60,
                                      env=RUN_ENV)
                self.assertEqual(done.returncode, 0, done.stdout + done.stderr)

    def test_outbox_limit_matches(self):
        header = (COMPONENTS / "outbox" / "include" / "outbox.hpp").read_text()
        self.assertIn(f"kMaxPayloadLen = {OUTBOX_MAX_PAYLOAD};", header)

    def test_reproduces_every_contract_fixture(self):
        seen = 0
        for _, fixture in contract.iter_fixtures():
            for want in fixture["observations"]:
                evidence = want["frameEvidence"]
                if not evidence["authenticated"]:
                    continue  # the writer cannot produce these
                clock = None
                if want["clockQuality"] == "SYNCED":
                    # Synchronized 200 ms before the reception.
                    self.assertGreaterEqual(want["monotonicMs"], 200)
                    clock = (unix_ms(want["observedAt"]) - 200, want["monotonicMs"] - 200,
                             want["monotonicMs"])
                frame = door_frame(want["eventType"], reference.combined_counter(evidence))
                with self.subTest(fixture=fixture["name"], id=want["observationId"]):
                    got, = self.records(
                        [reception(frame, want["rssi"], want["monotonicMs"], clock)],
                        device=want["deviceId"], gateway=want["gatewayId"],
                        boot=want["bootCounter"], sequence=want["sequence"])
                    self.assertEqual(list(got), list(want))
                    if clock:
                        self.assertEqual(unix_ms(got["observedAt"]), unix_ms(want["observedAt"]))
                        got["observedAt"] = want["observedAt"]
                    self.assertEqual(evidence.keys(), got["frameEvidence"].keys())
                    self.assertEqual(got["frameEvidence"].pop("digest"),
                                     hashlib.sha256(frame).hexdigest())
                    minted = {"observationId", "bootId", "frameEvidence"}
                    if want["clockQuality"] == "UNKNOWN":
                        # The writer states UNSYNCED whenever it has no valid clock.
                        want = {**want, "clockQuality": "UNSYNCED"}
                    self.assertEqual({k: v for k, v in got.items() if k not in minted},
                                     {k: v for k, v in want.items() if k not in minted})
                    self.assertEqual(got["frameEvidence"],
                                     {k: v for k, v in evidence.items() if k != "digest"})
                    seen += 1
        self.assertGreater(seen, 10)

    def test_counter_byte_order(self):
        values = [0x03020104, 0, 255, 256, 65535, 65536, 0x00FFFFFF, 0xFFFFFFFF]
        got = self.records([reception(door_frame("OPEN", value)) for value in values])
        for value, record in zip(values, got):
            evidence = record["frameEvidence"]
            self.assertEqual(evidence["sensorFrameCounter"], value & 0xFF)
            self.assertEqual(evidence["sensorExtendedCounter"], value >> 8)
            self.assertEqual(reference.combined_counter(evidence), value)

    def test_output_reconciles_as_two_gateways(self):
        start = unix_ms("2026-01-01T00:00:00Z")
        frames = [door_frame("OPEN", 255), door_frame("CLOSED", 256), door_frame("OPEN", 257)]
        heard = [reception(frame, monotonic=1000 * i, clock=(start, 0, 60000))
                 for i, frame in enumerate(frames, 1)]
        first = self.records(heard, gateway="gateway-a")
        second = self.records(heard, gateway="gateway-b", random_start=101)
        ids = {r["observationId"] for r in first + second} | {
            r["bootId"] for r in first + second}
        self.assertEqual(len(ids), 8)
        self.assertEqual([r["sequence"] for r in first], [1, 2, 3])
        result = reference.reconcile(first + second)
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED", "OPEN"])

    def test_digest_and_utc_against_python(self):
        moments = ["2025-01-01T00:00:00Z", "2028-02-28T23:59:59.999Z", "2028-02-29T12:34:56.789Z",
                   "2028-03-01T00:00:00Z", "2027-12-31T23:59:59.001Z", "2100-02-28T23:59:59Z",
                   "2100-03-01T00:00:00Z", "2369-12-31T23:59:59Z", "2370-01-01T00:00:00Z",
                   "2400-02-29T00:00:00Z", "9999-12-31T23:59:59.999Z"]
        moments += [(EPOCH + timedelta(milliseconds=1735689600000 + i * 26_000_000_123)).isoformat()
                    for i in range(400)]
        frames = [door_frame("CLOSED", i) for i in range(len(moments))]
        lines = [reception(frame, clock=(unix_ms(moment), 5000, 5000))
                 for frame, moment in zip(frames, moments)]
        got = []
        for at in range(0, len(lines), 200):  # FakeRandom repeats after 256 UUIDs
            got += self.records(lines[at:at + 200])
        for frame, moment, record in zip(frames, moments, got):
            self.assertEqual(record["frameEvidence"]["digest"], hashlib.sha256(frame).hexdigest())
            self.assertEqual(unix_ms(record["observedAt"]), unix_ms(moment))
            self.assertRegex(record["observedAt"], r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z$")

    def test_maximum_length_record(self):
        frame = door_frame("LEFT_OPEN", 0xFFFFFFFF)
        top = 2**64 - 1
        line, = self.run_cli(
            [reception(frame, -127, top, (unix_ms("9999-12-31T23:59:59.999Z"), top, top))],
            device="d" * 100, gateway="g" * 100, boot=top, sequence=2**32 - 1)
        status, _, _, payload = line.split(" ", 3)
        self.assertEqual(status, "OK")
        self.assertEqual(len(payload), 816)
        self.schema.validate(json.loads(payload))

    def test_output_has_no_frame_mac_or_key(self):
        frame = door_frame("OPEN", 0x01020304)
        rejected = frame[:-1] + bytes([frame[-1] ^ 1])
        for line in self.run_cli([reception(frame), reception(rejected)]):
            text = line.lower()
            for secret in (KEY, MAC, MAC[::-1], frame, frame[11:], frame[-4:]):
                self.assertNotIn(secret.hex(), text)
        self.assertTrue(line.startswith("FRAME_REJECTED AUTH_FAILED - -"))

    def test_core_is_freestanding_and_small(self):
        for source in CORE:
            obj = self.temp / f"{source.stem}.o"
            subprocess.run(
                [CXX, *FLAGS, "-fno-exceptions", "-fno-rtti", "-fstack-usage", "-c", str(source),
                 "-o", str(obj)],
                check=True, timeout=60)
            frames = obj.with_suffix(".su").read_text().splitlines()
            self.assertTrue(frames)
            for line in frames:
                self.assertLessEqual(int(line.split("\t")[1]), MAX_STACK_BYTES, line)
            symbols = subprocess.run(["nm", "-u", str(obj)], check=True, capture_output=True,
                                     text=True).stdout
            for banned in ("malloc", "calloc", "_Znw", "_Zna", "printf", "puts", "time", "clock"):
                self.assertNotIn(banned, symbols)

    def test_component_logs_nothing(self):
        for source in OBSERVATION.rglob("*.[ch]pp"):
            text = source.read_text()
            for banned in ("ESP_LOG", "printf", "std::cout"):
                self.assertNotIn(banned, text, source.name)


if __name__ == "__main__":
    unittest.main()
