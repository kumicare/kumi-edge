from datetime import datetime, timedelta
import hashlib
import json
from pathlib import Path
import re
import unittest

from jsonschema import Draft202012Validator, FormatChecker

ROOT = Path(__file__).resolve().parents[1]
CONTRACT = ROOT / "contracts/photo-upload"
EXAMPLES = CONTRACT / "examples"
MAX_AGE_MS = 600000
# Equal for all photos of one door opening.
EVENT_FIELDS = ("cameraId", "bootId", "photoCount", "trigger", "clockQuality", "source")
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


def rejects_age(text):
    """The rule for the Kumi-Trigger-Age-Ms header."""
    return not re.fullmatch(r"0|[1-9][0-9]*", text) or int(text) > MAX_AGE_MS


def broken_rules(metadata, image, age_ms=MAX_AGE_MS):
    """Rules of the README for one photo that the schema cannot express."""
    expected, trigger = metadata["image"], metadata["trigger"]
    elapsed = metadata["capturedMonotonicMs"] - trigger["heardMonotonicMs"]
    checks = {
        "photoIndex": metadata["photoIndex"] <= metadata["photoCount"],
        "capturedMonotonicMs": elapsed >= 0,
        "bytes": len(image) == expected["bytes"],
        "sha256": hashlib.sha256(image).hexdigest() == expected["sha256"],
        "size": jpeg_size(image) == (expected["width"], expected["height"]),
        "age": not rejects_age(str(age_ms)) and age_ms >= elapsed,
    }
    if metadata["clockQuality"] == "SYNCED":
        captured, heard = (datetime.fromisoformat(value.replace("Z", "+00:00"))
                           for value in (metadata["capturedAt"], trigger["heardAt"]))
        # Integer milliseconds. A float would add its own rounding to the 1 ms limit.
        difference = (captured - heard) // timedelta(milliseconds=1)
        checks["capturedAt"] = elapsed < 0 or abs(difference - elapsed) <= 1
    return [name for name, passed in checks.items() if not passed]


def same_ids(metadata):
    """UUIDs are compared by value."""
    return {key: value.lower() if key in ("photoId", "captureEventId", "bootId") else value
            for key, value in metadata.items()}


class Server:
    """Reference for the answers that depend on earlier uploads."""

    def __init__(self, check, image):
        self.check, self.image = check, image
        self.photos, self.deleted_photos, self.deleted_events = {}, set(), set()

    def delete_photo(self, photo_id):
        del self.photos[photo_id]
        self.deleted_photos.add(photo_id)

    def delete_event(self, event_id):
        self.deleted_events.add(event_id)
        for photo in [p for p in self.photos.values() if p["captureEventId"] == event_id]:
            self.delete_photo(photo["photoId"])

    def upload(self, metadata, age_ms):
        if not self.check.is_valid(metadata) or broken_rules(metadata, self.image, age_ms):
            return 400
        photo = same_ids(metadata)
        if photo["photoId"] in self.deleted_photos or photo["captureEventId"] in self.deleted_events:
            return 410
        if photo["photoId"] in self.photos:
            return 200 if self.photos[photo["photoId"]] == photo else 409
        for other in self.photos.values():
            if other["captureEventId"] == photo["captureEventId"] and (
                    other["photoIndex"] == photo["photoIndex"]
                    or any(other[key] != photo[key] for key in EVENT_FIELDS)):
                return 409
        self.photos[photo["photoId"]] = photo
        return 201


class PhotoContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.schema = json.loads((CONTRACT / "photo-upload-v1.schema.json").read_text())
        cls.check = Draft202012Validator(cls.schema, format_checker=FormatChecker())
        cls.valid = json.loads((EXAMPLES / "valid.json").read_text())
        cls.invalid = json.loads((EXAMPLES / "invalid.json").read_text())
        cls.readme = (CONTRACT / "README.md").read_text()
        cls.image = (EXAMPLES / "synthetic.jpg").read_bytes()

    @staticmethod
    def example(name):
        return json.loads((EXAMPLES / name).read_text())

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

    def test_sequences(self):
        for case in self.example("sequences.json"):
            server = Server(self.check, self.image)
            for number, step in enumerate(case["steps"], 1):
                with self.subTest(case["name"], step=number):
                    if "deletePhoto" in step:
                        server.delete_photo(step["deletePhoto"])
                    elif "deleteEvent" in step:
                        server.delete_event(step["deleteEvent"])
                    else:
                        self.assertEqual(server.upload(step["send"], step["ageMs"]), step["status"])

    def test_age_header(self):
        cases = self.example("age-headers.json")
        for expected, values in ((False, cases["valid"]), (True, cases["invalid"])):
            for value in values:
                self.assertEqual(rejects_age(value), expected, repr(value))

    def test_size_boundaries(self):
        image = self.schema["properties"]["image"]["properties"]
        for key in ("bytes", "width", "height"):
            for value, accepted in ((0, False), (1, True), (image[key]["maximum"], True),
                                    (image[key]["maximum"] + 1, False)):
                changed = json.loads(json.dumps(self.valid[0]["metadata"]))
                changed["image"][key] = value
                self.assertEqual(self.check.is_valid(changed), accepted, (key, value))

    def test_response_examples_match_the_documented_table(self):
        documented = {}
        for codes, action in re.findall(r"^\| ([^|]*(?:\d{3}|\dxx)[^|]*) \| [^|]+ \| (Done|Drop|Retry)", self.readme, re.M):
            for code in re.findall(r"\dxx|\d{3}|no response|every other code", codes):
                documented[code] = action.lower()
        self.assertEqual(documented["every other code"], "drop")
        for code, action in self.example("responses.json").items():
            rule = documented.get(code) or documented.get(code[0] + "xx") or documented["every other code"]
            self.assertEqual(rule, action, code)

    def test_documented_limits_match_the_schema(self):
        limit = self.schema["properties"]["image"]["properties"]["bytes"]["maximum"]
        self.assertIn(f"({limit} bytes)", self.readme)
        self.assertIn(f"from 0 to {MAX_AGE_MS}", self.readme)
        for case in self.valid:
            self.assertLess(len(json.dumps(case["metadata"]).encode()), 4096)


if __name__ == "__main__":
    unittest.main()
