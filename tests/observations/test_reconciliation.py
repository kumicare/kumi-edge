import copy
from itertools import permutations
import unittest

try:
    from .reconcile import RESET_GAP, combined_counter, reconcile
    from .support import iter_fixtures, observation_validator
except ImportError:
    from reconcile import RESET_GAP, combined_counter, reconcile
    from support import iter_fixtures, observation_validator


def set_combined(observation, value):
    observation["frameEvidence"]["sensorFrameCounter"] = value % 256
    observation["frameEvidence"]["sensorExtendedCounter"] = value // 256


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
            "reset-wrap", "late-replay", "neighbour-repeats", "late-split",
            "unsynced-history", "reset-repeated-digest", "low-restart",
            "missed-opposite",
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
        set_combined(other, 11)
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
                set_combined(newer, 79 + gap)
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
                set_combined(newer, 79 + gap)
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
        set_combined(right, 11)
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
        set_combined(first_open, 5)
        first_open["frameEvidence"]["digest"] = "11" * 32
        closed["eventType"] = "CLOSED"
        closed["observedAt"] = "2026-01-01T00:05:10Z"
        set_combined(closed, 301)
        closed["frameEvidence"]["digest"] = "22" * 32
        later_open["eventType"] = "OPEN"
        later_open["observedAt"] = "2026-01-01T00:06:00Z"
        set_combined(later_open, 5)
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
        set_combined(open_a, 280)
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
        set_combined(open_obs, 280)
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
            set_combined(observation, counter)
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
        set_combined(newer, 79 + 199)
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
        set_combined(delayed_open, 280)
        for arrival in permutations([delayed_open, delayed_closed]):
            result = reconcile(list(arrival))
            self.assertEqual(result["status"], "OK")
            self.assertEqual(result["currentState"], "OPEN")
            self.assertEqual(result["transitionTypes"], ["CLOSED", "OPEN"])

    def test_repeated_digest_is_split_only_by_a_proven_reset(self):
        repeated = next(item for _, item in iter_fixtures()
                        if item["name"] == "reset-repeated-digest")
        for arrival in permutations(repeated["observations"]):
            result = reconcile(list(arrival))
            self.assertEqual(result["status"], "OK")
            self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED", "OPEN"])

        # The second reception may be the same frame heard through a skewed clock.
        for stamp, expected in (("00:40:01Z", "AMBIGUOUS"), ("00:40:15Z", "AMBIGUOUS"),
                                ("00:40:16Z", "OK")):
            with self.subTest(stamp=stamp):
                records = copy.deepcopy(repeated["observations"])
                records[2]["observedAt"] = "2026-01-01T" + stamp
                self.assertEqual(reconcile(records)["status"], expected)

        unsynced = copy.deepcopy(repeated["observations"])
        unsynced[0]["clockQuality"] = "UNSYNCED"
        unsynced[0]["observedAt"] = None
        self.assertEqual(reconcile(unsynced)["status"], "AMBIGUOUS")

    def test_lower_counter_clearly_later_is_not_a_late_record(self):
        restart = next(item for _, item in iter_fixtures() if item["name"] == "low-restart")
        for stamp, expected in (("01:00:15Z", "OK"), ("01:00:16Z", "AMBIGUOUS")):
            records = copy.deepcopy(restart["observations"][:2])
            records[1]["observedAt"] = "2026-01-01T" + stamp
            records[1]["gatewayId"] = "gateway-b"
            for arrival in permutations(records):
                with self.subTest(stamp=stamp, first=arrival[0]["eventType"]):
                    result = reconcile(list(arrival))
                    self.assertEqual(result["status"], expected)
                    if expected == "AMBIGUOUS":
                        self.assertEqual(result["ambiguous"][0]["reason"],
                                         "LOWER_COUNTER_CLEARLY_LATER")

    def test_one_board_proves_a_small_rollback_without_a_clock(self):
        restart = next(item for _, item in iter_fixtures() if item["name"] == "low-restart")
        for synced in (True, False):
            for sequence, expected in ((13, "AMBIGUOUS"), (11, "OK")):
                records = copy.deepcopy(restart["observations"][:2])
                records[1]["sequence"] = sequence
                records[1]["observedAt"] = "2026-01-01T01:00:01Z"
                if not synced:
                    for record in records:
                        record["clockQuality"], record["observedAt"] = "UNSYNCED", None
                for arrival in permutations(records):
                    with self.subTest(synced=synced, sequence=sequence,
                                      first=arrival[0]["eventType"]):
                        result = reconcile(list(arrival))
                        self.assertEqual(result["status"], expected)
                        if expected == "AMBIGUOUS":
                            self.assertEqual(result["ambiguous"][0]["reason"],
                                             "SEQUENCE_CONTRADICTS_COUNTER")

    def test_consecutive_protocol_counters_are_distinct_transitions(self):
        both = next(item for _, item in iter_fixtures() if item["name"] == "both")
        check = observation_validator()
        opened = copy.deepcopy(both["observations"][0])
        closed = copy.deepcopy(both["observations"][1])
        opened["eventType"] = "OPEN"
        opened["frameEvidence"]["sensorFrameCounter"] = 10
        opened["frameEvidence"]["sensorExtendedCounter"] = 0
        opened["frameEvidence"]["digest"] = "11" * 32
        closed["eventType"] = "CLOSED"
        closed["observedAt"] = "2026-01-01T00:00:06Z"
        closed["frameEvidence"]["sensorFrameCounter"] = 11
        closed["frameEvidence"]["sensorExtendedCounter"] = 0
        closed["frameEvidence"]["digest"] = "22" * 32
        check.validate(opened)
        check.validate(closed)
        self.assertEqual(combined_counter(opened), 10)
        self.assertEqual(combined_counter(closed), 11)
        result = reconcile([opened, closed])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 2)
        self.assertEqual(result["transitionTypes"], ["OPEN", "CLOSED"])
        self.assertEqual(result["currentState"], "CLOSED")
        self.assertEqual(
            result["gatewayCoverage"],
            {
                "front-door:0:OPEN:10": ["gateway-a"],
                "front-door:0:CLOSED:11": ["gateway-b"],
            },
        )

    def test_frame_counter_wrap_is_not_a_reset(self):
        both = next(item for _, item in iter_fixtures() if item["name"] == "both")
        check = observation_validator()
        closed = copy.deepcopy(both["observations"][0])
        opened = copy.deepcopy(both["observations"][1])
        closed["eventType"] = "CLOSED"
        closed["observedAt"] = "2026-01-01T00:05:00Z"
        closed["frameEvidence"]["sensorFrameCounter"] = 255
        closed["frameEvidence"]["sensorExtendedCounter"] = 0
        closed["frameEvidence"]["digest"] = "33" * 32
        opened["eventType"] = "OPEN"
        opened["observedAt"] = "2026-01-01T00:05:01Z"
        opened["frameEvidence"]["sensorFrameCounter"] = 0
        opened["frameEvidence"]["sensorExtendedCounter"] = 1
        opened["frameEvidence"]["digest"] = "44" * 32
        check.validate(closed)
        check.validate(opened)
        self.assertEqual(combined_counter(closed), 255)
        self.assertEqual(combined_counter(opened), 256)
        result = reconcile([closed, opened])
        self.assertEqual(result["status"], "OK")
        self.assertEqual(result["logicalTransitionCount"], 2)
        self.assertEqual(result["transitionTypes"], ["CLOSED", "OPEN"])
        self.assertEqual(result["currentState"], "OPEN")
        self.assertEqual(
            {item["epoch"] for item in result["logicalTransitions"]},
            {0},
        )
        self.assertEqual(
            result["gatewayCoverage"],
            {
                "front-door:0:CLOSED:255": ["gateway-a"],
                "front-door:0:OPEN:256": ["gateway-b"],
            },
        )

    def test_same_combined_counter_with_two_digests_is_ambiguous(self):
        both = next(item for _, item in iter_fixtures() if item["name"] == "both")
        check = observation_validator()
        left = copy.deepcopy(both["observations"][0])
        right = copy.deepcopy(both["observations"][1])
        left["frameEvidence"]["sensorFrameCounter"] = 10
        left["frameEvidence"]["sensorExtendedCounter"] = 0
        left["frameEvidence"]["digest"] = "55" * 32
        right["eventType"] = "CLOSED"
        right["frameEvidence"]["sensorFrameCounter"] = 10
        right["frameEvidence"]["sensorExtendedCounter"] = 0
        right["frameEvidence"]["digest"] = "66" * 32
        check.validate(left)
        check.validate(right)
        result = reconcile([left, right])
        self.assertEqual(result["status"], "AMBIGUOUS")
        self.assertIsNone(result["currentState"])
        self.assertEqual(result["logicalTransitionCount"], 0)
        self.assertEqual(result["ambiguous"][0]["reason"], "COUNTER_COLLISION")
        self.assertEqual(result["ambiguous"][0]["combinedCounter"], 10)

    def test_reset_gap_boundary_is_measured_in_combined_frames(self):
        late = next(item for _, item in iter_fixtures() if item["name"] == "late-replay")
        check = observation_validator()
        self.assertEqual(RESET_GAP, 200)
        for gap, expected in ((199, "OK"), (200, "AMBIGUOUS")):
            with self.subTest(gap=gap):
                newer = copy.deepcopy(late["observations"][0])
                older = copy.deepcopy(late["observations"][1])
                set_combined(newer, 79 + gap)
                for observation in (newer, older):
                    observation["clockQuality"] = "UNSYNCED"
                    observation["observedAt"] = None
                    check.validate(observation)
                self.assertEqual(
                    combined_counter(newer) - combined_counter(older),
                    gap,
                )
                result = reconcile([newer, older])
                self.assertEqual(result["status"], expected)
                if expected == "OK":
                    self.assertEqual(result["currentState"], "OPEN")
                else:
                    self.assertIsNone(result["currentState"])
                    self.assertEqual(result["logicalTransitionCount"], 0)


if __name__ == "__main__":
    unittest.main()
