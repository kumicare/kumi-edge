"""Load observation-v1 schemas and synthetic fixtures."""
from __future__ import annotations

import json
from pathlib import Path

from jsonschema import Draft202012Validator, FormatChecker

ROOT = Path(__file__).resolve().parents[2]
CONTRACT_DIR = ROOT / "contracts" / "observations"
FIXTURE_DIR = CONTRACT_DIR / "fixtures"
V1_SCHEMA_PATH = ROOT / "contracts" / "sensor-event-v1.schema.json"


def load_json(path):
    return json.loads(Path(path).read_text())


def observation_validator():
    schema = load_json(CONTRACT_DIR / "observation-v1.schema.json")
    Draft202012Validator.check_schema(schema)
    return Draft202012Validator(schema, format_checker=FormatChecker())


def fixture_validator():
    schema = load_json(CONTRACT_DIR / "fixture-v1.schema.json")
    Draft202012Validator.check_schema(schema)
    return Draft202012Validator(schema, format_checker=FormatChecker())


def iter_fixtures():
    paths = sorted(FIXTURE_DIR.glob("*.json"))
    if not paths:
        raise FileNotFoundError("no observation fixtures in " + str(FIXTURE_DIR))
    for path in paths:
        yield path, load_json(path)
