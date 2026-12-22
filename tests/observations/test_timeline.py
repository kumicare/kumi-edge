import copy
from datetime import datetime, timedelta, timezone
import hashlib
from itertools import permutations
import random
import unittest

try:
    from .reconcile import CLOCK_TOLERANCE, RESET_GAP, reconcile, synced_time
    from .support import iter_fixtures, observation_validator
    from .timeline import Timeline
except ImportError:
    from reconcile import CLOCK_TOLERANCE, RESET_GAP, reconcile, synced_time
    from support import iter_fixtures, observation_validator
    from timeline import Timeline

START = datetime(2026, 1, 1, tzinfo=timezone.utc)


def at(seconds):
    return START + timedelta(seconds=seconds)


class Records:
    """Builds schema-valid synthetic records with unique observation IDs."""

    def __init__(self):
        self.count = 0

    def __call__(self, event, counter, seconds=None, gateway="a"):
        self.count += 1
        digest = hashlib.sha256(f"synthetic:{event}:{counter}".encode()).hexdigest()
        return {
            "contractVersion": "observation-v1",
            "observationId": f"00000000-0000-4000-8000-{self.count:012x}",
            "deviceId": "front-door",
            "gatewayId": "gateway-" + gateway,
            "bootId": "00000000-0000-4000-8000-00000000b001",
            "bootCounter": 1,
            "sequence": self.count,
            "sensorType": "DOOR_CONTACT",
            "eventType": event,
            "clockQuality": "UNSYNCED" if seconds is None else "SYNCED",
            "observedAt": None if seconds is None else at(seconds).isoformat(),
            "monotonicMs": self.count,
            "rssi": -60,
            "frameEvidence": {
                "digestAlg": "SHA-256",
                "digest": digest,
                "authenticated": True,
                "sensorFrameCounter": counter % 256,
                "sensorExtendedCounter": counter // 256,
            },
            "source": "SYNTHETIC_OBSERVATION",
        }


def feed(records):
    """Apply (record, receipt second) pairs; return timeline, outcomes, created."""
    timeline = Timeline()
    outcomes, created = [], []
    for record, received in records:
        outcome, new = timeline.accept(record, at(received))
        outcomes.append(outcome)
        created.extend(new)
    return timeline, outcomes, created


def shape(timeline):
    return [(item["eventType"], item["counters"]) for item in timeline.transitions()]


class TimelineFixtures(unittest.TestCase):
    def test_all_fixtures(self):
        for _, fixture in iter_fixtures():
            with self.subTest(fixture=fixture["name"]):
                self.assertEqual(len(fixture["receivedAt"]), len(fixture["observations"]))
                timeline = Timeline()
                outcomes, created = [], []
                for index, observation in enumerate(fixture["observations"]):
                    received = synced_time({
                        "clockQuality": "SYNCED",
                        "observedAt": fixture["receivedAt"][index],
                    })
                    outcome, new = timeline.accept(observation, received)
                    outcomes.append(outcome)
                    created.extend({"arrival": index, "eventType": item["eventType"],
                                    "late": item["late"]} for item in new)
                expect = fixture["expectCenter"]
                self.assertEqual(outcomes, expect["outcomes"])
                self.assertEqual(created, expect["newTransitions"])
                self.assertEqual(
                    [{"eventType": e, "counters": c} for e, c in shape(timeline)],
                    expect["transitions"],
                )
                self.assertEqual(timeline.current_state, expect["currentState"])


class TimelineRules(unittest.TestCase):
    def setUp(self):
        self.record = Records()

    def test_builder_is_schema_valid(self):
        check = observation_validator()
        check.validate(self.record("OPEN", 300, 1))
        check.validate(self.record("LEFT_OPEN", 301))

    def test_transition_id_is_stable_when_its_first_counter_changes(self):
        timeline = Timeline()
        _, created = timeline.accept(self.record("OPEN", 80, 10), at(11))
        for counter in (79, 78, 81):
            outcome, new = timeline.accept(
                self.record("OPEN", counter, counter - 70, "b"), at(20))
            self.assertEqual((outcome, new), ("REFRESH", []))
        transitions = timeline.transitions()
        self.assertEqual(len(transitions), 1)
        self.assertEqual(transitions[0]["id"], created[0]["id"])
        self.assertEqual(transitions[0]["counters"], [78, 79, 80, 81])

    def test_any_arrival_order_gives_one_transition_per_change(self):
        records = [
            self.record("OPEN", 20, 1), self.record("OPEN", 21, 2, "b"),
            self.record("CLOSED", 22, 3), self.record("CLOSED", 23, 4, "b"),
            self.record("OPEN", 24, 5),
        ]
        for arrival in permutations(records):
            timeline, outcomes, created = feed([(item, 10) for item in arrival])
            self.assertNotIn("AMBIGUOUS", outcomes)
            self.assertEqual(
                shape(timeline), [("OPEN", [20, 21]), ("CLOSED", [22, 23]), ("OPEN", [24])])
            self.assertEqual(len(created), 3)
            self.assertEqual(timeline.current_state, "OPEN")

    def test_split_keeps_the_known_transition_and_adds_two(self):
        timeline, _, created = feed([
            (self.record("OPEN", 90, 1), 1), (self.record("OPEN", 92, 20), 20),
            (self.record("CLOSED", 91, 10, "b"), 30),
        ])
        self.assertEqual([item["late"] for item in created], [False, True, True])
        self.assertEqual([item["id"] for item in timeline.transitions()],
                         [item["id"] for item in created])

    def test_one_unsynced_record_does_not_block_a_long_history(self):
        records = [(self.record("OPEN", 1), 1)]
        for index in range(1, 101):
            event = "CLOSED" if index % 2 else "OPEN"
            records.append((self.record(event, 1 + 10 * index, 10 * index), 10 * index))
        timeline, outcomes, _ = feed(records)
        self.assertEqual(set(outcomes), {"NEW_TRANSITION"})
        self.assertEqual(timeline.current_state, "OPEN")
        self.assertEqual(reconcile([item for item, _ in records])["status"], "AMBIGUOUS")

    def test_receipt_time_bounds_an_unsynced_record_in_both_directions(self):
        for counter in (300, 1):
            first = 1 if counter == 300 else 300
            for seconds, expected in ((99, "AMBIGUOUS"), (100, "AMBIGUOUS"),
                                      (101, "NEW_TRANSITION")):
                with self.subTest(counter=counter, seconds=seconds):
                    _, outcomes, _ = feed([
                        (self.record("OPEN", first), 100),
                        (self.record("CLOSED", counter, seconds), 102),
                    ])
                    self.assertEqual(outcomes, ["NEW_TRANSITION", expected])

    def test_old_record_that_arrived_late_does_not_block_records_near_the_head(self):
        _, outcomes, _ = feed([
            (self.record("OPEN", 1), 1000), (self.record("CLOSED", 150, 500), 1001),
            (self.record("OPEN", 250, 600), 1002),
        ])
        self.assertEqual(outcomes, ["NEW_TRANSITION"] * 3)

    def test_distant_counters_at_the_same_time_are_ambiguous(self):
        pair = [(self.record("OPEN", 280, 10), 11), (self.record("CLOSED", 79, 10, "b"), 11)]
        for records in (pair, pair[::-1]):
            self.assertEqual(feed(records)[1], ["NEW_TRANSITION", "AMBIGUOUS"])

    def test_distant_unsynced_record_is_ambiguous_and_does_not_block(self):
        for distance, expected in ((RESET_GAP - 1, "NEW_TRANSITION"),
                                   (RESET_GAP, "AMBIGUOUS")):
            for sign in (1, -1):
                with self.subTest(distance=distance, sign=sign):
                    timeline, outcomes, _ = feed([
                        (self.record("OPEN", 500, 1), 1),
                        (self.record("CLOSED", 500 + sign * distance), 2),
                    ])
                    self.assertEqual(outcomes[1], expected)
                    if expected == "AMBIGUOUS":
                        self.assertIsNone(timeline.current_state)
                        outcome, _ = timeline.accept(self.record("CLOSED", 501, 3), at(3))
                        self.assertEqual(outcome, "NEW_TRANSITION")
                        self.assertEqual(timeline.current_state, "CLOSED")

    def test_unsynced_record_that_an_earlier_epoch_explains_is_ambiguous(self):
        history = [(self.record("OPEN", 700, 1), 1), (self.record("CLOSED", 10, 100), 100)]
        for counter, seconds, expected in (
                (11, None, "AMBIGUOUS"), (11, 201, "NEW_TRANSITION"),
                (899, None, "AMBIGUOUS"), (900, None, "NEW_TRANSITION")):
            with self.subTest(counter=counter, seconds=seconds):
                records = list(history)
                if counter > 200:
                    records.append((self.record("CLOSED", counter - 1, 200), 200))
                _, outcomes, _ = feed(records + [(self.record("OPEN", counter, seconds), 201)])
                self.assertEqual(outcomes[-1], expected)

    def test_one_frame_through_two_clocks_is_not_two_epochs(self):
        opened, closed, again = (self.record("OPEN", 280, 10), self.record("CLOSED", 79, 10.1),
                                 self.record("OPEN", 280, 10.2, "b"))
        for arrival in permutations((opened, closed, again)):
            timeline, outcomes, _ = feed([(item, 11) for item in arrival])
            self.assertEqual(outcomes.count("AMBIGUOUS"), 1)
            self.assertIsNone(timeline.current_state)

    def test_reset_starts_a_transition_even_with_the_same_type(self):
        timeline, outcomes, created = feed([
            (self.record("OPEN", 400, 1), 1), (self.record("OPEN", 2, 100), 100),
        ])
        self.assertEqual(outcomes, ["NEW_TRANSITION"] * 2)
        self.assertFalse(created[1]["late"])
        self.assertEqual(shape(timeline), [("OPEN", [400]), ("OPEN", [2])])

    def test_late_record_joins_the_epoch_before_a_reset(self):
        history = [(self.record("OPEN", 400, 100), 100), (self.record("CLOSED", 2, 200), 200)]
        timeline, outcomes, created = feed(
            history + [(self.record("CLOSED", 399, 90, "b"), 300)])
        self.assertEqual(outcomes[-1], "NEW_TRANSITION")
        self.assertTrue(created[-1]["late"])
        self.assertEqual(shape(timeline),
                         [("CLOSED", [399]), ("OPEN", [400]), ("CLOSED", [2])])
        self.assertEqual(timeline.current_state, "CLOSED")
        timeline, _, created = feed(history + [(self.record("CLOSED", 401, 110, "b"), 300)])
        self.assertTrue(created[-1]["late"])
        self.assertEqual(shape(timeline),
                         [("OPEN", [400]), ("CLOSED", [401]), ("CLOSED", [2])])

    def test_record_at_the_end_of_the_earlier_epoch_belongs_to_it(self):
        timeline, _, _ = feed([
            (self.record("OPEN", 400, 100), 100), (self.record("CLOSED", 200, 300), 300),
            (self.record("CLOSED", 399, 100, "b"), 301),
        ])
        self.assertEqual(shape(timeline),
                         [("CLOSED", [399]), ("OPEN", [400]), ("CLOSED", [200])])

    def test_record_from_before_the_first_known_epoch(self):
        timeline, _, created = feed([
            (self.record("CLOSED", 2, 200), 200), (self.record("OPEN", 400, 100, "b"), 300),
        ])
        self.assertTrue(created[-1]["late"])
        self.assertEqual(shape(timeline), [("OPEN", [400]), ("CLOSED", [2])])

    def test_known_digest_needs_a_clear_time_distance_for_a_reset(self):
        for seconds, expected in ((101, "AMBIGUOUS"), (160, "AMBIGUOUS"),
                                  (161, "NEW_TRANSITION")):
            with self.subTest(seconds=seconds):
                timeline, outcomes, _ = feed([
                    (self.record("OPEN", 3, 1), 1), (self.record("CLOSED", 400, 100), 100),
                    (self.record("OPEN", 3, seconds, "b"), seconds),
                ])
                self.assertEqual(outcomes[-1], expected)
                if expected == "AMBIGUOUS":
                    self.assertEqual(
                        timeline.accept(self.record("CLOSED", 401), at(165))[0], "REFRESH")
                self.assertEqual(
                    timeline.accept(self.record("CLOSED", 4, 170), at(170))[0], "NEW_TRANSITION")

    def test_lower_counter_with_a_clearly_later_time_is_ambiguous(self):
        limit = int(CLOCK_TOLERANCE.total_seconds())
        low, high = (150, 151)
        for delta, expected in ((limit, "NEW_TRANSITION"), (limit + 1, "AMBIGUOUS")):
            pair = [(self.record("OPEN", high, 100), 100 + delta),
                    (self.record("CLOSED", low, 100 + delta), 100 + delta)]
            for records in (pair, pair[::-1]):
                with self.subTest(delta=delta, first=records[0][0]["eventType"]):
                    timeline, outcomes, _ = feed(records)
                    self.assertEqual(outcomes, ["NEW_TRANSITION", expected])
                    if expected == "AMBIGUOUS":
                        self.assertIsNone(timeline.current_state)

    def test_future_clock_is_not_trusted(self):
        limit = int(CLOCK_TOLERANCE.total_seconds())
        for ahead, expected in ((limit, "NEW_TRANSITION"), (limit + 1, "AMBIGUOUS")):
            with self.subTest(ahead=ahead):
                _, outcomes, _ = feed([
                    (self.record("OPEN", 400, 1), 1),
                    (self.record("OPEN", 2, 100 + ahead), 100),
                ])
                self.assertEqual(outcomes[-1], expected)

    def test_rejected_records_change_no_transition(self):
        first = self.record("OPEN", 10, 1)
        changed = copy.deepcopy(first)
        changed["rssi"] = -99
        collision = self.record("CLOSED", 10, 1, "b")
        same_digest = copy.deepcopy(self.record("CLOSED", 10, 1, "b"))
        same_digest["frameEvidence"]["digest"] = first["frameEvidence"]["digest"]
        unauthenticated = self.record("CLOSED", 11, 2)
        unauthenticated["frameEvidence"]["authenticated"] = False
        for record, expected in ((changed, "CONFLICT"), (collision, "AMBIGUOUS"),
                                 (same_digest, "CONFLICT"), (unauthenticated, "AMBIGUOUS")):
            with self.subTest(expected=expected):
                timeline, outcomes, created = feed([(first, 1), (record, 2)])
                self.assertEqual(outcomes[-1], expected)
                self.assertEqual(len(created), 1)
                self.assertEqual(shape(timeline), [("OPEN", [10])])
                self.assertIsNone(timeline.current_state)
                self.assertEqual(timeline.accept(first, at(3))[0], "DUPLICATE")

    def test_late_record_does_not_clear_uncertainty(self):
        timeline, _, _ = feed([
            (self.record("OPEN", 400, 100), 100), (self.record("CLOSED", 900), 101),
            (self.record("CLOSED", 399, 99, "b"), 102),
        ])
        self.assertIsNone(timeline.current_state)


class SimulatedHouse(unittest.TestCase):
    """Two boards hear a random door; each delivers its own records in order."""

    def simulate(self, seed, unsynced):
        rng = random.Random(seed)
        record = Records()
        truth, queues = {}, {"a": [], "b": []}
        now, counter, event, order = 0.0, rng.randrange(1, 50), "OPEN", 0
        since_reset = 0
        for _ in range(60):
            now += rng.uniform(5, 400)
            if since_reset > 250 and rng.random() < 0.2:
                now += 300
                counter, since_reset = rng.randrange(1, 6), 0
            event = "CLOSED" if event == "OPEN" else "OPEN"
            for _ in range(rng.randrange(1, 12)):
                now += 0.5
                step = rng.randrange(1, 4)
                counter += step
                since_reset += step
                order += 1
                for board in "ab":
                    if rng.random() < 0.6:
                        seconds = None if rng.random() < unsynced else now
                        item = record(event, counter, seconds, board)
                        truth[item["observationId"]] = order
                        queues[board].append((item, now))
        arrivals, clock = [], {"a": 0.0, "b": 0.0}
        for board, queue in queues.items():
            for item, heard in queue:
                delay = rng.uniform(100, 3000) if rng.random() < 0.02 else rng.uniform(0, 2)
                clock[board] = max(clock[board], heard + delay)
                arrivals.append((item, clock[board]))
        arrivals.sort(key=lambda pair: pair[1])
        return arrivals, truth

    def check_house(self, unsynced):
        ambiguous_synced = synced = 0
        for seed in range(60):
            arrivals, truth = self.simulate(seed, unsynced)
            timeline, outcomes, created = feed(arrivals)
            transitions = timeline.transitions()
            with self.subTest(seed=seed):
                self.assertNotIn("CONFLICT", outcomes)
                # Every stored transition was announced exactly once.
                self.assertEqual(sorted(item["id"] for item in created),
                                 sorted(item["id"] for item in transitions))
                # Redelivery of everything changes nothing.
                for item, received in arrivals:
                    self.assertEqual(timeline.accept(item, at(received + 1)),
                                     ("DUPLICATE", []))
                self.assertEqual(timeline.transitions(), transitions)
                accepted = [item for (item, _), outcome in zip(arrivals, outcomes)
                            if outcome != "AMBIGUOUS"]
                for (item, _), outcome in zip(arrivals, outcomes):
                    if item["clockQuality"] == "SYNCED":
                        synced += 1
                        ambiguous_synced += outcome == "AMBIGUOUS"
                self.assert_true_order(accepted, truth, transitions)
                if unsynced == 0:
                    batch = reconcile(accepted)
                    self.assertEqual(batch["status"], "OK")
                    self.assertEqual(batch["transitionTypes"],
                                     [item["eventType"] for item in transitions])
                    self.assertEqual(batch["currentState"], timeline.current_state)
        # Guards against a rule that hides errors by rejecting most records.
        self.assertLess(ambiguous_synced, synced * 0.005)

    def assert_true_order(self, accepted, truth, transitions):
        expected, seen = [], set()
        for item in sorted(accepted, key=lambda entry: truth[entry["observationId"]]):
            position = truth[item["observationId"]]
            if position not in seen:
                seen.add(position)
                evidence = item["frameEvidence"]
                expected.append(evidence["sensorExtendedCounter"] * 256
                                + evidence["sensorFrameCounter"])
        self.assertEqual([c for item in transitions for c in item["counters"]], expected)

    def test_synced_boards_match_truth_and_the_batch_model(self):
        self.check_house(unsynced=0)

    def test_some_unsynced_records_never_misorder_the_door(self):
        self.check_house(unsynced=0.03)


if __name__ == "__main__":
    unittest.main()
