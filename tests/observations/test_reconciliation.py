import copy
import unittest

try:
    from .reconcile import reconcile
    from .support import iter_fixtures, observation_validator
except ImportError:
    from reconcile import reconcile
    from support import iter_fixtures, observation_validator


COMPARE_KEYS = (
    "status",
    "logicalTransitionCount",
    "refreshCount",
    "currentState",
    "duplicateCount",
    "conflictCount",
    "ambiguousCount",
    "lateCount",
    "transitionTypes",
    "gatewayCoverage",
)


class ReconciliationFixtures(unittest.TestCase):
    def test_all_synthetic_fixtures(self):
        check = observation_validator()
        seen = []
        for path, fixture in iter_fixtures():
            with self.subTest(fixture=fixture["name"]):
                for observation in fixture["observations"]:
                    check.validate(observation)
                result = reconcile(fixture["observations"])
                expect = fixture["expect"]
                for key in COMPARE_KEYS:
                    if key in expect:
                        self.assertEqual(result[key], expect[key], key)
                seen.append(fixture["name"])
        for required in (
            "a-only", "b-only", "both", "rapid-open-close-open",
            "replay", "conflicts", "ambiguous", "repeat-vs-fast",
            "reset-wrap", "late-replay",
        ):
            self.assertIn(required, seen)

    def test_rssi_and_observation_id_do_not_merge_distinct_frames(self):
        fixtures = {item["name"]: item for _, item in iter_fixtures()}
        both = fixtures["both"]
        left, right = both["observations"]
        mutated = copy.deepcopy(right)
        mutated["rssi"] = left["rssi"]
        mutated["observationId"] = left["observationId"]
        result = reconcile([left, mutated])
        self.assertEqual(result["status"], "CONFLICT")

        other = copy.deepcopy(right)
        other["rssi"] = left["rssi"]
        other["frameEvidence"] = copy.deepcopy(left["frameEvidence"])
        other["frameEvidence"]["digest"] = "ab" * 32
        other["frameEvidence"]["sensorExtendedCounter"] = 11
        other["frameEvidence"]["sensorFrameCounter"] = 11
        other["eventType"] = "CLOSED"
        result = reconcile([left, other])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 2)
        self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED"])

    def test_time_bucket_does_not_collapse_fast_transitions(self):
        rapid = next(item for _, item in iter_fixtures()
                     if item["name"] == "rapid-open-close-open")
        stamps = {obs["observedAt"] for obs in rapid["observations"]}
        self.assertEqual(stamps, {"2026-01-01T00:01:00Z"})
        result = reconcile(rapid["observations"])
        self.assertEqual(result["logicalTransitionCount"], 3)
        self.assertEqual(result["currentState"], "OPEN")

    def test_late_replay_does_not_restore_older_state(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        result = reconcile(late["observations"])
        self.assertEqual(result["currentState"], "OPEN")
        self.assertEqual(result["lateCount"], 1)
        self.assertGreater(result["logicalTransitionCount"], 1)

    def test_gateway_reboot_does_not_reuse_sequence_as_identity(self):
        reset = next(item for _, item in iter_fixtures() if item["name"] == "reset-wrap")
        sequences = [(obs["gatewayId"], obs["bootId"], obs["sequence"])
                     for obs in reset["observations"]]
        self.assertEqual(len(sequences), len(set(obs["observationId"]
                                                 for obs in reset["observations"])))
        result = reconcile(reset["observations"])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 3)


if __name__ == "__main__":
    unittest.main()
