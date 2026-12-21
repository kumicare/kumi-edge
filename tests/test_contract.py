import json
import unittest
from pathlib import Path

from jsonschema import Draft202012Validator, FormatChecker


class Contract(unittest.TestCase):
    def test_v1(self):
        path = Path(__file__).resolve().parents[1] / 'contracts/sensor-event-v1.schema.json'
        schema = json.loads(path.read_text())
        Draft202012Validator.check_schema(schema)
        check = Draft202012Validator(schema, format_checker=FormatChecker())
        event = dict(eventId="00000000-0000-4000-8000-000000000001", deviceId="front-door",
                     sensorType="DOOR_CONTACT", eventType="OPEN", occurredAt="2026-01-01T00:00:00Z",
                     source="SYNTHETIC_MQTT_ACCEPTANCE", sequence=1, rssi=-72)
        for kind in ("OPEN", "CLOSED", "LEFT_OPEN"):
            check.validate(dict(event, eventType=kind))
        for key in event:
            self.assertFalse(check.is_valid({k: v for k, v in event.items() if k != key}), key)
        for key, value in dict(eventType="OTHER", source="unknown", eventId="bad",
                               sequence=0, occurredAt="no offset").items():
            self.assertFalse(check.is_valid(dict(event, **{key: value})), key)
