import copy
from itertools import permutations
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

    def test_mixed_case_utc_timestamps_reconcile_like_uppercase(self):
        both = next(item for _, item in iter_fixtures() if item["name"] == "both")
        check = observation_validator()
        upper = copy.deepcopy(both["observations"])
        mixed = copy.deepcopy(both["observations"])
        for observation in mixed:
            observation["observedAt"] = (
                observation["observedAt"].replace("T", "t").replace("Z", "z")
            )
            check.validate(observation)
        self.assertEqual(reconcile(mixed), reconcile(upper))
        self.assertEqual(reconcile(mixed)["currentState"], "OPEN")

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

    def test_delayed_replay_gap_boundary_keeps_newer_open(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        open_obs, closed_obs = late["observations"][0], late["observations"][1]
        check = observation_validator()
        for gap in (199, 200, 201, 250, 500, 1000):
            with self.subTest(gap=gap):
                newer = copy.deepcopy(open_obs)
                older = copy.deepcopy(closed_obs)
                newer["frameEvidence"]["sensorExtendedCounter"] = 79 + gap
                newer["frameEvidence"]["sensorFrameCounter"] = (79 + gap) % 256
                check.validate(newer)
                check.validate(older)
                result = reconcile([newer, older])
                self.assertEqual(result["status"], "OK")
                self.assertEqual(result["currentState"], "OPEN")
                self.assertEqual(result["lateCount"], 1)
                self.assertEqual(result["transitionTypes"], ["CLOSED", "OPEN"])

    def test_unsynced_rollback_is_ambiguous(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        check = observation_validator()
        for gap in (200, 201, 250, 500, 1000):
            with self.subTest(gap=gap):
                newer = copy.deepcopy(late["observations"][0])
                older = copy.deepcopy(late["observations"][1])
                newer["frameEvidence"]["sensorExtendedCounter"] = 79 + gap
                newer["frameEvidence"]["sensorFrameCounter"] = (79 + gap) % 256
                for observation in (newer, older):
                    observation["clockQuality"] = "UNSYNCED"
                    observation["observedAt"] = None
                    check.validate(observation)
                result = reconcile([newer, older])
                self.assertEqual(result["status"], "AMBIGUOUS")
                self.assertIsNone(result["currentState"])
                self.assertEqual(result["logicalTransitionCount"], 0)

    def test_genuine_reset_requires_corroborated_epoch_evidence(self):
        reset = next(item for _, item in iter_fixtures() if item["name"] == "reset-wrap")
        result = reconcile(reset["observations"])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["currentState"], "OPEN")
        self.assertEqual(result["logicalTransitionCount"], 3)
        self.assertEqual(result["transitionTypes"], ["CLOSED", "OPEN", "OPEN"])
        self.assertEqual(
            result["gatewayCoverage"]["front-door:1:OPEN:1"],
            ["gateway-a"],
        )

    def test_unsynced_reset_is_ambiguous(self):
        reset = next(item for _, item in iter_fixtures() if item["name"] == "reset-wrap")
        observations = copy.deepcopy(reset["observations"])
        for observation in observations:
            observation["clockQuality"] = "UNKNOWN"
            observation["observedAt"] = None
        result = reconcile(observations)
        self.assertEqual(result["status"], "AMBIGUOUS")
        self.assertIsNone(result["currentState"])
        self.assertEqual(result["logicalTransitionCount"], 0)

    def test_mixed_device_ids_are_rejected(self):
        both = next(item for _, item in iter_fixtures() if item["name"] == "both")
        left = copy.deepcopy(both["observations"][0])
        right = copy.deepcopy(both["observations"][1])
        right["deviceId"] = "back-door"
        right["frameEvidence"]["digest"] = "cd" * 32
        right["frameEvidence"]["sensorExtendedCounter"] = 11
        right["frameEvidence"]["sensorFrameCounter"] = 11
        result = reconcile([left, right])
        self.assertEqual(result["status"], "CONFLICT")
        self.assertIsNone(result["currentState"])
        self.assertEqual(result["logicalTransitionCount"], 0)
        self.assertGreaterEqual(result["conflictCount"], 1)

    def test_coverage_keeps_reused_counter_across_confirmed_epochs(self):
        reset = next(item for _, item in iter_fixtures() if item["name"] == "reset-wrap")
        first_open = copy.deepcopy(reset["observations"][1])
        closed = copy.deepcopy(reset["observations"][0])
        later_open = copy.deepcopy(reset["observations"][2])
        first_open["eventType"] = "OPEN"
        first_open["observedAt"] = "2026-01-01T00:05:00Z"
        first_open["frameEvidence"]["sensorExtendedCounter"] = 5
        first_open["frameEvidence"]["sensorFrameCounter"] = 5
        first_open["frameEvidence"]["digest"] = "11" * 32
        closed["eventType"] = "CLOSED"
        closed["observedAt"] = "2026-01-01T00:05:10Z"
        closed["frameEvidence"]["sensorExtendedCounter"] = 301
        closed["frameEvidence"]["sensorFrameCounter"] = 301 % 256
        closed["frameEvidence"]["digest"] = "22" * 32
        later_open["eventType"] = "OPEN"
        later_open["observedAt"] = "2026-01-01T00:06:00Z"
        later_open["frameEvidence"]["sensorExtendedCounter"] = 5
        later_open["frameEvidence"]["sensorFrameCounter"] = 5
        later_open["frameEvidence"]["digest"] = "33" * 32
        result = reconcile([first_open, closed, later_open])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 3)
        self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED", "OPEN"])
        self.assertEqual(result["currentState"], "OPEN")
        self.assertEqual(
            result["gatewayCoverage"],
            {
                "front-door:0:OPEN:5": ["gateway-b"],
                "front-door:0:CLOSED:301": ["gateway-a"],
                "front-door:1:OPEN:5": ["gateway-a"],
            },
        )

        open_a = copy.deepcopy(first_open)
        open_a["gatewayId"] = "gateway-a"
        open_a["bootId"] = closed["bootId"]
        open_a["observationId"] = "00000000-0000-4000-8000-00000000a201"
        closed_a = copy.deepcopy(closed)
        closed_a["observationId"] = "00000000-0000-4000-8000-00000000a202"
        open_b = copy.deepcopy(later_open)
        open_b["gatewayId"] = "gateway-b"
        open_b["bootId"] = "00000000-0000-4000-8000-00000000b0b1"
        open_b["observationId"] = "00000000-0000-4000-8000-00000000b203"
        result = reconcile([open_a, closed_a, open_b])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 3)
        self.assertEqual(
            result["gatewayCoverage"],
            {
                "front-door:0:OPEN:5": ["gateway-a"],
                "front-door:0:CLOSED:301": ["gateway-a"],
                "front-door:1:OPEN:5": ["gateway-b"],
            },
        )

    def test_overlapping_reception_intervals_are_ambiguous(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        check = observation_validator()
        open_a = copy.deepcopy(late["observations"][0])
        closed_b = copy.deepcopy(late["observations"][1])
        open_a["observedAt"] = "2026-01-01T00:07:10Z"
        open_a["frameEvidence"]["sensorExtendedCounter"] = 280
        open_a["frameEvidence"]["sensorFrameCounter"] = 24
        closed_b["observedAt"] = "2026-01-01T00:07:10.100Z"
        open_b = copy.deepcopy(open_a)
        open_b["observationId"] = "00000000-0000-4000-8000-00000000b071"
        open_b["gatewayId"] = "gateway-b"
        open_b["bootId"] = closed_b["bootId"]
        open_b["sequence"] = 9
        open_b["observedAt"] = "2026-01-01T00:07:10.200Z"
        open_b["rssi"] = -70
        records = [open_a, closed_b, open_b]
        for observation in records:
            check.validate(observation)
        for arrival in permutations(records):
            with self.subTest(arrival=[item["observationId"] for item in arrival]):
                result = reconcile(list(arrival))
                self.assertEqual(result["status"], "AMBIGUOUS")
                self.assertIsNone(result["currentState"])
                self.assertEqual(result["logicalTransitionCount"], 0)

    def test_tied_reception_times_are_ambiguous(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        open_obs = copy.deepcopy(late["observations"][0])
        closed_obs = copy.deepcopy(late["observations"][1])
        open_obs["frameEvidence"]["sensorExtendedCounter"] = 280
        open_obs["frameEvidence"]["sensorFrameCounter"] = 24
        closed_obs["observedAt"] = open_obs["observedAt"]
        for arrival in permutations([open_obs, closed_obs]):
            with self.subTest(arrival=[item["observationId"] for item in arrival]):
                result = reconcile(list(arrival))
                self.assertEqual(result["status"], "AMBIGUOUS")
                self.assertIsNone(result["currentState"])
                self.assertEqual(result["logicalTransitionCount"], 0)

    def test_intermediate_counter_does_not_hide_reset(self):
        rapid = next(item for _, item in iter_fixtures()
                     if item["name"] == "rapid-open-close-open")
        check = observation_validator()
        records = self._rollback_history(79)
        for observation in records:
            check.validate(observation)

        last_two = reconcile(records[1:])
        self.assertEqual(last_two["status"], "OK")
        self.assertEqual(last_two["currentState"], "OPEN")

        for arrival in permutations(records):
            with self.subTest(arrival=[item["observationId"] for item in arrival]):
                result = reconcile(list(arrival))
                self.assertEqual(result["status"], "OK")
                self.assertEqual(result["currentState"], "OPEN")
                self.assertEqual(result["logicalTransitionCount"], 3)
                self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED", "OPEN"])

    def _rollback_history(self, low_counter):
        rapid = next(item for _, item in iter_fixtures()
                     if item["name"] == "rapid-open-close-open")
        records = []
        seen = set()
        for observation in rapid["observations"]:
            digest = observation["frameEvidence"]["digest"]
            if digest in seen:
                continue
            seen.add(digest)
            records.append(copy.deepcopy(observation))
        stamps = (
            "2026-01-01T00:00:00Z",
            "2026-01-01T00:01:00Z",
            "2026-01-01T00:02:00Z",
        )
        counters = (180, 280, low_counter)
        check = observation_validator()
        for observation, stamp, counter in zip(records, stamps, counters):
            observation["observedAt"] = stamp
            observation["frameEvidence"]["sensorExtendedCounter"] = counter
            observation["frameEvidence"]["sensorFrameCounter"] = counter % 256
            check.validate(observation)
        return records

    def test_unsynced_history_cannot_hide_reset(self):
        check = observation_validator()
        for low_counter in (80, 79):
            records = self._rollback_history(low_counter)
            last_two = reconcile(records[1:])
            self.assertEqual(last_two["status"], "OK")
            self.assertEqual(last_two["currentState"], "OPEN")
            for mask in range(1, 8):
                variant = copy.deepcopy(records)
                for index, observation in enumerate(variant):
                    if mask & (1 << index):
                        observation["clockQuality"] = "UNSYNCED"
                        observation["observedAt"] = None
                        check.validate(observation)
                for arrival in permutations(variant):
                    with self.subTest(low=low_counter, mask=mask,
                                      arrival=[item["observationId"] for item in arrival]):
                        result = reconcile(list(arrival))
                        self.assertEqual(result["status"], "AMBIGUOUS")
                        self.assertIsNone(result["currentState"])
                        self.assertEqual(result["logicalTransitionCount"], 0)

        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        newer = copy.deepcopy(late["observations"][0])
        older = copy.deepcopy(late["observations"][1])
        newer["frameEvidence"]["sensorExtendedCounter"] = 79 + 199
        newer["frameEvidence"]["sensorFrameCounter"] = (79 + 199) % 256
        newer["clockQuality"] = "UNSYNCED"
        newer["observedAt"] = None
        result = reconcile([newer, older])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["currentState"], "OPEN")

    def test_strictly_separated_reset_and_delayed_replay_still_hold(self):
        reset = next(item for _, item in iter_fixtures() if item["name"] == "reset-wrap")
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        reset_result = reconcile(reset["observations"])
        self.assertEqual(reset_result["status"], "OK")
        self.assertEqual(reset_result["currentState"], "OPEN")
        delayed_open = copy.deepcopy(late["observations"][0])
        delayed_closed = copy.deepcopy(late["observations"][1])
        delayed_open["frameEvidence"]["sensorExtendedCounter"] = 280
        delayed_open["frameEvidence"]["sensorFrameCounter"] = 24
        for arrival in permutations([delayed_open, delayed_closed]):
            result = reconcile(list(arrival))
            self.assertEqual(result["status"], "OK")
            self.assertEqual(result["currentState"], "OPEN")
            self.assertEqual(result["transitionTypes"], ["CLOSED", "OPEN"])


if __name__ == "__main__":
    unittest.main()
