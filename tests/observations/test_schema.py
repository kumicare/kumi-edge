import json
import unittest
from pathlib import Path

try:
    from .support import (
        CONTRACT_DIR,
        V1_SCHEMA_PATH,
        fixture_validator,
        iter_fixtures,
        load_json,
        observation_validator,
    )
except ImportError:
    from support import (
        CONTRACT_DIR,
        V1_SCHEMA_PATH,
        fixture_validator,
        iter_fixtures,
        load_json,
        observation_validator,
    )


REQUIRED = [
    "contractVersion",
    "observationId",
    "deviceId",
    "gatewayId",
    "bootId",
    "bootCounter",
    "sequence",
    "sensorType",
    "eventType",
    "clockQuality",
    "observedAt",
    "monotonicMs",
    "rssi",
    "frameEvidence",
    "source",
]


class ObservationSchema(unittest.TestCase):
    def setUp(self):
        self.check = observation_validator()
        self.fixture_check = fixture_validator()
        self.sample = next(iter_fixtures())[1]["observations"][0]

    def test_schema_documents_required_identity_fields(self):
        schema = load_json(CONTRACT_DIR / "observation-v1.schema.json")
        for field in REQUIRED:
            self.assertIn(field, schema["required"])
            self.assertIn(field, schema["properties"])
        evidence = schema["properties"]["frameEvidence"]["required"]
        for field in ("digestAlg", "digest", "authenticated",
                      "sensorFrameCounter", "sensorExtendedCounter"):
            self.assertIn(field, evidence)

    def test_v1_event_schema_is_unchanged_and_separate(self):
        v1 = load_json(V1_SCHEMA_PATH)
        self.assertEqual(v1["title"], "Care v1 door contact event")
        self.assertEqual(
            v1["required"],
            ["eventId", "deviceId", "sensorType", "eventType", "occurredAt",
             "source", "sequence", "rssi"],
        )
        self.assertNotIn("gatewayId", v1["properties"])
        self.assertNotIn("observationId", v1["properties"])
        self.assertTrue(V1_SCHEMA_PATH.is_file())
        self.assertNotEqual(
            Path(CONTRACT_DIR / "observation-v1.schema.json").resolve(),
            V1_SCHEMA_PATH.resolve(),
        )

    def test_sample_observation_validates(self):
        self.check.validate(self.sample)
        self.assertEqual(self.sample["deviceId"], "front-door")
        self.assertNotEqual(self.sample["deviceId"], self.sample["gatewayId"])

    def test_missing_required_fields_are_rejected(self):
        for key in REQUIRED:
            candidate = {k: v for k, v in self.sample.items() if k != key}
            self.assertFalse(self.check.is_valid(candidate), key)

    def test_rejects_identity_and_clock_violations(self):
        cases = [
            dict(self.sample, observationId="not-a-uuid"),
            dict(self.sample, gatewayId=""),
            dict(self.sample, sequence=0),
            dict(self.sample, bootCounter=0),
            dict(self.sample, rssi=12),
            dict(self.sample, clockQuality="SYNCED", observedAt=None),
            dict(self.sample, clockQuality="UNSYNCED",
                 observedAt="2026-01-01T00:00:00Z"),
            dict(self.sample, source="SYNTHETIC_MQTT_ACCEPTANCE"),
            dict(self.sample, extraField=True),
        ]
        for candidate in cases:
            self.assertFalse(self.check.is_valid(candidate), candidate)

        bad_digest = json.loads(json.dumps(self.sample))
        bad_digest["frameEvidence"]["digest"] = "abc"
        self.assertFalse(self.check.is_valid(bad_digest))

        raw = json.loads(json.dumps(self.sample))
        raw["frameEvidence"]["rawAdvertisement"] = "00ff"
        self.assertFalse(self.check.is_valid(raw))

    def test_contract_docs_state_offline_identity_limits(self):
        text = (CONTRACT_DIR / "README.md").read_text()
        for needle in (
            "Offline identity limits",
            "observationId",
            "gatewayId",
            "deviceId",
            "clockQuality",
            "SYNCED",
            "RSSI",
            "SHA-256",
            "reset",
            "Late replay",
            "Missing events never imply safety",
            "sensorExtendedCounter * 256 + sensorFrameCounter",
            "MCCGQ02HL",
            "schema-valid",
        ):
            self.assertIn(needle, text)

    def test_fixtures_match_fixture_and_observation_schemas(self):
        names = []
        for path, fixture in iter_fixtures():
            self.fixture_check.validate(fixture)
            names.append(fixture["name"])
            self.assertEqual(path.stem, fixture["name"])
            self.assertEqual(fixture["gateways"], ["gateway-a", "gateway-b"])
            for observation in fixture["observations"]:
                self.check.validate(observation)
                self.assertEqual(observation["deviceId"], fixture["deviceId"])
                self.assertIn(observation["gatewayId"], fixture["gateways"])
                self.assertEqual(observation["source"], "SYNTHETIC_OBSERVATION")
        for required in (
            "a-only", "b-only", "both", "rapid-open-close-open",
            "replay", "conflicts", "ambiguous",
        ):
            self.assertIn(required, names)


if __name__ == "__main__":
    unittest.main()
