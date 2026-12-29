import hashlib
import json
from pathlib import Path
import unittest

from jsonschema import Draft202012Validator, FormatChecker

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = ROOT / "contracts/photo-upload"
EXAMPLES = CONTRACT / "examples"
# Start-of-frame markers that carry the image size. C4, C8 and CC have other meanings.
FRAME_MARKERS = set(range(0xC0, 0xD0)) - {0xC4, 0xC8, 0xCC}


def jpeg_size(data):
    """Width and height from the JPEG frame header, or None if this is not a JPEG."""
    if data[:2] != b"\xff\xd8":
        return None
    at = 2
    while at + 9 <= len(data) and data[at] == 0xFF:
        if data[at + 1] in FRAME_MARKERS:
            return int.from_bytes(data[at + 7:at + 9], "big"), int.from_bytes(data[at + 5:at + 7], "big")
        at += 2 + int.from_bytes(data[at + 2:at + 4], "big")
    return None


def broken_rules(metadata, image):
    """Rules of the README that the schema cannot express."""
    expected = metadata["image"]
    checks = {
        "photoIndex": metadata["photoIndex"] <= metadata["photoCount"],
        "capturedMonotonicMs": metadata["capturedMonotonicMs"] >= metadata["trigger"]["heardMonotonicMs"],
        "bytes": len(image) == expected["bytes"],
        "sha256": hashlib.sha256(image).hexdigest() == expected["sha256"],
        "size": jpeg_size(image) == (expected["width"], expected["height"]),
    }
    return [name for name, passed in checks.items() if not passed]


class PhotoContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.schema = json.loads((CONTRACT / "photo-upload-v1.schema.json").read_text())
        cls.check = Draft202012Validator(cls.schema, format_checker=FormatChecker())
        cls.valid = json.loads((EXAMPLES / "valid.json").read_text())
        cls.invalid = json.loads((EXAMPLES / "invalid.json").read_text())
        cls.image = (EXAMPLES / "synthetic.jpg").read_bytes()

    def test_schema_is_valid(self):
        Draft202012Validator.check_schema(self.schema)

    def test_valid_examples(self):
        for case in self.valid:
            with self.subTest(case["name"]):
                self.check.validate(case["metadata"])
                self.assertEqual(broken_rules(case["metadata"], self.image), [])

    def test_invalid_examples_fail_where_they_say(self):
        for case in self.invalid:
            with self.subTest(case["name"]):
                self.assertIn(case["rejectedBy"], ("schema", "rule"))
                self.assertEqual(self.check.is_valid(case["metadata"]), case["rejectedBy"] == "rule")
                if case["rejectedBy"] == "rule":
                    self.assertEqual(len(broken_rules(case["metadata"], self.image)), 1)

    def test_every_field_is_required(self):
        metadata = self.valid[0]["metadata"]
        for path in ((), ("trigger",), ("image",)):
            for key in (metadata[path[0]] if path else metadata):
                changed = json.loads(json.dumps(metadata))
                del (changed[path[0]] if path else changed)[key]
                self.assertFalse(self.check.is_valid(changed), (*path, key))

    def test_examples_are_synthetic(self):
        for case in self.valid + self.invalid:
            self.assertEqual(case["metadata"]["source"], "SYNTHETIC_PHOTO", case["name"])

    def test_documented_limits_match_the_schema(self):
        text = (CONTRACT / "README.md").read_text()
        limit = self.schema["properties"]["image"]["properties"]["bytes"]["maximum"]
        self.assertIn(f"({limit} bytes)", text)
        for case in self.valid:
            self.assertLess(len(json.dumps(case["metadata"]).encode()), 4096)


if __name__ == "__main__":
    unittest.main()
