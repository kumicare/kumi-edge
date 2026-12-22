"""Host synthetic tests for the MCCGQ02HL decoder, cross-checked with decrypt_xiaomi.py."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from Crypto.Cipher import AES

ROOT = Path(__file__).resolve().parents[2]
_SYS_PATH_BEFORE_REFERENCE = list(sys.path)


def _load_reference():
    # Load by file path under a dedicated name so legacy/python-bridge never
    # enters sys.path and cannot shadow packages such as tests/outbox.
    path = ROOT / "legacy" / "python-bridge" / "decrypt_xiaomi.py"
    spec = importlib.util.spec_from_file_location("kumi_mibeacon_reference", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


_REFERENCE = _load_reference()
_SYS_PATH_AFTER_REFERENCE = list(sys.path)
decrypt_mibeacon = _REFERENCE.decrypt_mibeacon
parse_event = _REFERENCE.parse_event

# Synthetic test key and MAC. Never used by a device and not a household secret.
KEY = bytes(range(16))
WRONG_KEY = bytes(16)
MAC = bytes.fromhex("010203040506")
PRODUCT_ID = 0x098B
DOOR_OBJECT = 0x1019


def door_plaintext(state):
    return DOOR_OBJECT.to_bytes(2, "little") + bytes([1, state])


def encrypt_frame(plaintext, key=KEY, product=PRODUCT_ID, counter=1, mac=MAC,
                  extended=b"\x00\x00\x00", frame_control=b"\x58\x58"):
    header = frame_control + product.to_bytes(2, "little") + bytes([counter]) + mac
    cipher = AES.new(key, AES.MODE_CCM, nonce=mac + header[2:5] + extended, mac_len=4)
    cipher.update(b"\x11")
    encrypted, tag = cipher.encrypt_and_digest(plaintext)
    return header + encrypted + extended + tag


def python_door_event(frame, key):
    plaintext = decrypt_mibeacon(frame, key)
    if plaintext is None:
        return None
    event = parse_event(plaintext)
    if event in {"OPEN", "CLOSED", "LEFT_OPEN"}:
        return event
    return "OTHER"


class DoorDecoderHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        build = Path(cls.temp.name)
        include = ROOT / "firmware" / "components" / "door_decoder" / "include"
        sources = [
            ROOT / "firmware" / "components" / "door_decoder" / "door_decoder.cpp",
            ROOT / "tests" / "door_decoder" / "host_aes_ccm.cpp",
        ]
        cls.cli = build / "decode_cli"
        cls.unit = build / "door_decoder_test"
        common = [
            "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
            f"-I{include}", f"-I{ROOT / 'tests' / 'door_decoder'}",
        ]
        subprocess.check_call(common + [str(s) for s in sources] + [
            str(ROOT / "tests" / "door_decoder" / "decode_cli.cpp"), "-o", str(cls.cli)
        ])
        subprocess.check_call(common + [str(s) for s in sources] + [
            str(ROOT / "tests" / "door_decoder" / "door_decoder_test.cpp"), "-o", str(cls.unit)
        ])
        subprocess.check_call([str(cls.unit)])

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def decode_cpp(self, frame, key=KEY):
        completed = subprocess.run(
            [str(self.cli), key.hex(), frame.hex()],
            check=True, capture_output=True, text=True,
        )
        return completed.stdout.strip()

    def assert_matches_reference(self, frame, key=KEY):
        expected = python_door_event(frame, key)
        got = self.decode_cpp(frame, key)
        if expected in {"OPEN", "CLOSED", "LEFT_OPEN"}:
            self.assertEqual(got, expected)
        else:
            self.assertTrue(got.startswith("REJECT "), got)
        return got

    def test_reference_import_leaves_sys_path_unchanged(self):
        self.assertEqual(_SYS_PATH_AFTER_REFERENCE, _SYS_PATH_BEFORE_REFERENCE)
        self.assertNotIn(str(ROOT / "legacy" / "python-bridge"), sys.path)

    def test_positive_open_closed_left_open(self):
        for state, name in ((0, "OPEN"), (1, "CLOSED"), (2, "LEFT_OPEN")):
            frame = encrypt_frame(door_plaintext(state), counter=state + 1)
            self.assertEqual(python_door_event(frame, KEY), name)
            self.assertEqual(self.decode_cpp(frame), name)

    def test_wrong_key(self):
        frame = encrypt_frame(door_plaintext(0))
        self.assertIsNone(python_door_event(frame, WRONG_KEY))
        self.assertEqual(self.decode_cpp(frame, WRONG_KEY), "REJECT AUTH_FAILED")

    def test_wrong_product(self):
        frame = bytearray(encrypt_frame(door_plaintext(1)))
        frame[2] ^= 0x01
        self.assertEqual(self.decode_cpp(bytes(frame)), "REJECT WRONG_PRODUCT")
        self.assertIsNone(decrypt_mibeacon(bytes(frame), KEY))

    def test_invalid_authentication(self):
        frame = bytearray(encrypt_frame(door_plaintext(0)))
        frame[-1] ^= 0x01
        self.assertIsNone(python_door_event(bytes(frame), KEY))
        self.assertEqual(self.decode_cpp(bytes(frame)), "REJECT AUTH_FAILED")

        tampered = bytearray(encrypt_frame(door_plaintext(1)))
        tampered[12] ^= 0x80
        self.assertIsNone(python_door_event(bytes(tampered), KEY))
        self.assertEqual(self.decode_cpp(bytes(tampered)), "REJECT AUTH_FAILED")

    def test_truncation(self):
        frame = encrypt_frame(door_plaintext(0))
        for cut in range(0, 18):
            self.assertEqual(self.decode_cpp(frame[:cut]), "REJECT TRUNCATED")
            self.assertIsNone(decrypt_mibeacon(frame[:cut], KEY))
        short_plain = encrypt_frame(b"\x19\x10")
        self.assertEqual(self.assert_matches_reference(short_plain), "REJECT TRUNCATED")

    def test_unknown_types(self):
        unknown_object = encrypt_frame(b"\x01\x10\x01\x00")
        self.assertEqual(python_door_event(unknown_object, KEY), "OTHER")
        self.assertEqual(self.decode_cpp(unknown_object), "REJECT UNKNOWN_TYPE")

        unknown_value = encrypt_frame(door_plaintext(9))
        self.assertEqual(python_door_event(unknown_value, KEY), "OTHER")
        self.assertEqual(self.decode_cpp(unknown_value), "REJECT UNKNOWN_TYPE")

        long_value = encrypt_frame(DOOR_OBJECT.to_bytes(2, "little") + bytes([2, 0, 1]))
        self.assertEqual(python_door_event(long_value, KEY), "OTHER")
        self.assertEqual(self.decode_cpp(long_value), "REJECT UNKNOWN_TYPE")

    def test_cross_check_varied_synthetic_frames(self):
        mac = bytes.fromhex("0a0b0c0d0e0f")
        key = bytes(reversed(range(16)))
        for counter in (0, 1, 127, 255):
            for state, name in ((0, "OPEN"), (1, "CLOSED"), (2, "LEFT_OPEN")):
                frame = encrypt_frame(
                    door_plaintext(state), key=key, counter=counter, mac=mac,
                    extended=bytes([counter, 2, 3]),
                )
                self.assertEqual(python_door_event(frame, key), name)
                self.assertEqual(self.decode_cpp(frame, key), name)
                self.assertEqual(self.decode_cpp(frame, KEY), "REJECT AUTH_FAILED")
