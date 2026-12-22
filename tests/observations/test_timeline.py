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
        for counter, gateway in ((79, "b"), (78, "c"), (81, "b")):
            outcome, new = timeline.accept(
                self.record("OPEN", counter, counter - 70, gateway), at(20))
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
        for distance in (RESET_GAP - 1, RESET_GAP):
            for sign, near in ((1, "NEW_TRANSITION"), (-1, "REFRESH")):
                expected = near if distance < RESET_GAP else "AMBIGUOUS"
                event = "CLOSED" if sign == 1 else "OPEN"
                with self.subTest(distance=distance, sign=sign):
                    timeline, outcomes, _ = feed([
                        (self.record("OPEN", 500, 1), 1),
                        (self.record(event, 500 + sign * distance, gateway="b"), 2),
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
        for seconds, expected in ((101, "AMBIGUOUS"), (115, "AMBIGUOUS"),
                                  (116, "NEW_TRANSITION")):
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

    def small_rollback(self, seconds, gateway, low_first, event="CLOSED"):
        """OPEN 300 at 100 s, then a lower counter; return what the center concludes."""
        low_seconds = None if seconds is None else 100 + seconds
        pair = [(self.record("OPEN", 300, 100), 4000),
                (self.record(event, 150, low_seconds, gateway), 4000)]
        timeline, outcomes, created = feed(pair[::-1] if low_first else pair)
        return outcomes[1], timeline.current_state, [item["late"] for item in created]

    def test_one_board_proves_a_small_rollback_at_any_time(self):
        for seconds in (None, -30, 0, 1, 14, 15, 16, 59, 60, 61, 3600):
            for low_first in (False, True):
                for event in ("CLOSED", "OPEN"):
                    with self.subTest(seconds=seconds, low_first=low_first, event=event):
                        self.assertEqual(self.small_rollback(seconds, "a", low_first, event),
                                         ("AMBIGUOUS", None, [False]))

    def test_small_rollback_between_boards_is_never_a_late_message(self):
        for seconds in (None, 1, 14, 15, 16, 59, 60, 61, 3600):
            with self.subTest(seconds=seconds):
                self.assertEqual(self.small_rollback(seconds, "b", False),
                                 ("AMBIGUOUS", None, [False]))
        # The clock shows that it is older, so it really is late.
        for seconds in (0, -1, -60):
            with self.subTest(seconds=seconds):
                self.assertEqual(self.small_rollback(seconds, "b", False),
                                 ("NEW_TRANSITION", "OPEN", [False, True]))

    def test_small_rollback_between_boards_with_the_lower_counter_first(self):
        for seconds in (16, 59, 60, 61, 3600):
            with self.subTest(seconds=seconds):
                self.assertEqual(self.small_rollback(seconds, "b", True),
                                 ("AMBIGUOUS", None, [False]))
        # Known limit: these look like a normal change heard by two boards.
        for seconds in (None, -1, 0, 1, 15):
            with self.subTest(seconds=seconds):
                self.assertEqual(self.small_rollback(seconds, "b", True),
                                 ("NEW_TRANSITION", "OPEN", [False, False]))

    def test_neighbouring_frames_of_two_boards_need_no_exact_clock(self):
        limit = int(CLOCK_TOLERANCE.total_seconds())
        for seconds, expected in ((None, "REFRESH"), (0, "REFRESH"), (limit, "REFRESH"),
                                  (limit + 1, "AMBIGUOUS")):
            with self.subTest(seconds=seconds):
                timeline, outcomes, created = feed([
                    (self.record("CLOSED", 78, 90), 200), (self.record("OPEN", 80, 100), 200),
                    (self.record("OPEN", 79, None if seconds is None else 100 + seconds, "b"), 200),
                ])
                self.assertEqual(outcomes[-1], expected)
                self.assertEqual(len(created), 2)
                self.assertEqual(timeline.current_state,
                                 "OPEN" if expected == "REFRESH" else None)

    def test_state_is_known_again_when_the_counter_passes_the_old_value(self):
        timeline, outcomes, _ = feed([
            (self.record("OPEN", 180, 100), 100), (self.record("CLOSED", 1, 130), 130),
            (self.record("CLOSED", 2, 131, "b"), 131), (self.record("OPEN", 179, 900), 900),
        ])
        self.assertEqual(outcomes[1:], ["AMBIGUOUS"] * 3)
        self.assertIsNone(timeline.current_state)
        self.assertEqual(timeline.accept(self.record("CLOSED", 181, 901, "b"), at(901))[0],
                         "NEW_TRANSITION")
        self.assertEqual(timeline.current_state, "CLOSED")

    def test_frame_from_before_a_rejected_record_does_not_restore_the_state(self):
        for seconds, expected in ((None, None), (101, None), (130, None), (131, "OPEN")):
            with self.subTest(seconds=seconds):
                timeline, outcomes, _ = feed([
                    (self.record("OPEN", 300, 100), 100),
                    (self.record("CLOSED", 150, 130, "b"), 131),
                    (self.record("OPEN", 301, seconds), 132),
                ])
                self.assertEqual(outcomes[1:], ["AMBIGUOUS", "REFRESH"])
                self.assertEqual(timeline.current_state, expected)

    def test_only_the_newest_frame_restores_the_state(self):
        timeline, outcomes, _ = feed([
            (self.record("OPEN", 298, 90), 90), (self.record("CLOSED", 297, None, "b"), 100),
            (self.record("OPEN", 300), 201), (self.record("OPEN", 299, 150, "b"), 202),
        ])
        self.assertEqual(outcomes[1:], ["AMBIGUOUS", "REFRESH", "REFRESH"])
        self.assertIsNone(timeline.current_state)

    def test_evidence_for_a_late_transition(self):
        closed = self.record("CLOSED", 79)
        opened = self.record("OPEN", 80)
        _, outcomes, created = feed([(opened, 200), (closed, 201)])
        self.assertEqual(outcomes[-1], "NEW_TRANSITION")
        self.assertTrue(created[-1]["late"])
        # The receipt time of the higher frame says nothing about the order.
        _, outcomes, _ = feed([(opened, 200), (self.record("CLOSED", 79, 100, "b"), 201)])
        self.assertEqual(outcomes[-1], "AMBIGUOUS")

    def test_sequence_restarts_with_every_boot(self):
        before = self.record("OPEN", 10)
        after = self.record("CLOSED", 11)
        before["sequence"], after["sequence"] = 50, 1
        self.assertEqual(feed([(before, 1), (after, 2)])[1][-1], "AMBIGUOUS")
        self.assertEqual(reconcile([before, after])["status"], "AMBIGUOUS")
        after["bootId"] = "00000000-0000-4000-8000-00000000b002"
        self.assertEqual(feed([(before, 1), (after, 2)])[1][-1], "NEW_TRANSITION")
        self.assertEqual(reconcile([before, after])["status"], "OK")

    def test_a_board_sequence_orders_epochs_too(self):
        first = self.record("OPEN", 400, 100)
        reset = self.record("CLOSED", 2, 200)
        # Sent after the reset frame, but its clock was set back.
        stepped = self.record("OPEN", 401, 100)
        timeline, outcomes, _ = feed([(first, 100), (reset, 200), (stepped, 201)])
        self.assertEqual(outcomes[-1], "AMBIGUOUS")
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

    def test_conflict_is_uncertain_until_its_receipt(self):
        first = self.record("OPEN", 10, 100)
        same_digest = self.record("CLOSED", 11, 110)
        same_digest["frameEvidence"]["digest"] = first["frameEvidence"]["digest"]
        same_id = copy.deepcopy(first)
        same_id["rssi"] = -99
        for conflict in (same_digest, same_id):
            for seconds, state in ((130, None), (200, None), (201, "CLOSED")):
                with self.subTest(conflict=conflict["observationId"], seconds=seconds):
                    timeline, outcomes, _ = feed([
                        (first, 100), (conflict, 200),
                        (self.record("CLOSED", 12, seconds), 202),
                    ])
                    self.assertEqual(outcomes[1:], ["CONFLICT", "NEW_TRANSITION"])
                    self.assertEqual(timeline.current_state, state)

    def test_state_stays_unknown_without_a_trusted_later_time(self):
        first = self.record("OPEN", 10, 100)
        conflict = copy.deepcopy(first)
        conflict["rssi"] = -99
        ambiguous = self.record("CLOSED", 10, None, "b")
        for rejected, outcome in ((conflict, "CONFLICT"), (ambiguous, "AMBIGUOUS")):
            with self.subTest(outcome=outcome):
                timeline, outcomes, created = feed([
                    (first, 100), (rejected, 200),
                    (self.record("CLOSED", 11), 300),
                    (self.record("OPEN", 12, 1000), 400),
                    (self.record("CLOSED", 13), 90000),
                ])
                self.assertEqual(outcomes[1:], [outcome] + ["NEW_TRANSITION"] * 3)
                self.assertEqual([item["late"] for item in created], [False] * 4)
                self.assertIsNone(timeline.current_state)
                self.assertEqual(
                    timeline.accept(self.record("CLOSED", 14, 90001), at(90001))[0], "REFRESH")
                self.assertEqual(timeline.current_state, "CLOSED")

    def test_late_record_does_not_clear_uncertainty(self):
        timeline, _, _ = feed([
            (self.record("OPEN", 400, 100), 100), (self.record("CLOSED", 900), 101),
            (self.record("CLOSED", 399, 99, "b"), 102),
        ])
        self.assertIsNone(timeline.current_state)


class SimulatedHouse(unittest.TestCase):
    """Two boards hear a random door; each delivers its own records in order."""

    def simulate(self, seed, unsynced, offsets=(0, 0), reset_after=250, pause=300,
                 quiet=(5, 400)):
        rng = random.Random(seed)
        record = Records()
        truth, queues = {}, {"a": [], "b": []}
        now, counter, event, order = 0.0, rng.randrange(1, 50), "OPEN", 0
        since_reset = 0
        for _ in range(60):
            now += rng.uniform(*quiet)
            if since_reset > reset_after and rng.random() < 0.2:
                now += pause
                counter, since_reset = rng.randrange(1, 6), 0
            event = "CLOSED" if event == "OPEN" else "OPEN"
            for _ in range(rng.randrange(1, 12)):
                now += 0.5
                step = rng.randrange(1, 4)
                counter += step
                since_reset += step
                order += 1
                for board, offset in zip("ab", offsets):
                    if rng.random() < 0.6:
                        seconds = None if rng.random() < unsynced else now + offset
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

    def check_house(self, unsynced, offsets=(0, 0)):
        ambiguous_synced = synced = 0
        for seed in range(60):
            arrivals, truth = self.simulate(seed, unsynced, offsets)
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
                self.assertEqual(self.stale_states(arrivals, truth), 0)
                if unsynced == 0 and offsets == (0, 0):
                    batch = reconcile(accepted)
                    self.assertEqual(batch["status"], "OK")
                    self.assertEqual(batch["transitionTypes"],
                                     [item["eventType"] for item in transitions])
                    self.assertEqual(batch["currentState"], timeline.current_state)
        return ambiguous_synced / synced

    def stale_states(self, arrivals, truth):
        """Arrivals after which the center states a wrong current state."""
        timeline, newest, stale = Timeline(), None, 0
        for item, received in arrivals:
            timeline.accept(item, at(received))
            if newest is None or truth[item["observationId"]] >= truth[newest["observationId"]]:
                newest = item
            stale += timeline.current_state not in (None, newest["eventType"])
        return stale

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
        self.assertEqual(self.check_house(unsynced=0), 0)

    def test_some_unsynced_records_never_misorder_the_door(self):
        # The limits guard against a rule that hides errors by rejecting most records.
        self.assertLess(self.check_house(unsynced=0.03), 0.02)

    def test_independent_clock_offsets_never_misorder_the_door(self):
        for offsets, limit in (((0.4, -0.4), 0), ((6, -6), 0), ((-20, 20), 0.5)):
            with self.subTest(offsets=offsets):
                self.assertLessEqual(self.check_house(unsynced=0, offsets=offsets), limit)

    def test_fast_small_restarts_never_leave_a_stale_state(self):
        for unsynced in (0, 0.03, 1):
            for seed in range(40):
                arrivals, truth = self.simulate(seed, unsynced, (0.4, -0.4), reset_after=20,
                                                pause=0, quiet=(0.5, 20))
                with self.subTest(unsynced=unsynced, seed=seed):
                    self.assertEqual(self.stale_states(arrivals, truth), 0)


if __name__ == "__main__":
    unittest.main()
