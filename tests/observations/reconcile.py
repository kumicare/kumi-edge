"""Reference dual-receiver reconciliation for observation-v1 fixtures.

Identity rules:
- observationId deduplicates retries of one gateway record.
- frame digest groups receptions of the same authenticated frame in one epoch.
- logical transitions follow eventType changes in combined-counter order.
- combined counter is sensorExtendedCounter * 256 + sensorFrameCounter.
- RSSI, clocks, gateway sequence and observationId never merge records.
- A counter rollback is a reset only with corroborated epoch evidence.

This model judges a complete batch without center receipt times. timeline.py
applies the same rules to records that arrive one at a time.
"""
from __future__ import annotations

from collections import OrderedDict
from datetime import datetime, timedelta
import json

# Detect a possible epoch split. Gap size alone never proves a reset.
# Measured in combined frames: extended * 256 + frame counter.
RESET_GAP = 200

# Largest clock difference that two SYNCED records may have without being
# treated as evidence about the counter. The firmware accepts a time reply for
# up to 10 s, reads whole seconds and uses one reply for at most one hour.
CLOCK_TOLERANCE = timedelta(seconds=15)


def combined_counter(frame_or_evidence):
    evidence = frame_or_evidence.get("frameEvidence", frame_or_evidence)
    return evidence["sensorExtendedCounter"] * 256 + evidence["sensorFrameCounter"]


def canonical(observation):
    return json.dumps(observation, sort_keys=True, separators=(",", ":"))


def frame_signature(observation):
    evidence = observation["frameEvidence"]
    return (
        observation["deviceId"],
        observation["eventType"],
        evidence["sensorFrameCounter"],
        evidence["sensorExtendedCounter"],
        evidence["authenticated"],
    )


def board_boot(observation):
    """Within one of these, sequence is the reception order without any clock."""
    return observation["gatewayId"], observation["bootId"]


def _empty(status, **extra):
    result = {
        "status": status,
        "logicalTransitionCount": 0,
        "refreshCount": 0,
        "currentState": None,
        "duplicateCount": 0,
        "conflictCount": 0,
        "ambiguousCount": 0,
        "lateCount": 0,
        "transitionTypes": [],
        "gatewayCoverage": {},
        "logicalTransitions": [],
        "lateObservationIds": [],
        "duplicateObservationIds": [],
        "conflicts": [],
        "ambiguous": [],
    }
    result.update(extra)
    return result


def reconcile(observations):
    if not observations:
        return _empty("OK")

    by_id = OrderedDict()
    duplicates = []
    conflicts = []
    for observation in observations:
        observation_id = observation["observationId"]
        previous = by_id.get(observation_id)
        if previous is None:
            by_id[observation_id] = observation
            continue
        if canonical(previous) == canonical(observation):
            duplicates.append(observation_id)
        else:
            conflicts.append({
                "reason": "OBSERVATION_ID_PAYLOAD_MISMATCH",
                "observationId": observation_id,
            })

    unique = list(by_id.values())
    device_ids = sorted({observation["deviceId"] for observation in unique})
    if len(device_ids) > 1:
        conflicts.append({
            "reason": "MIXED_DEVICE_ID",
            "deviceIds": device_ids,
        })

    digest_payloads = {}
    for observation in unique:
        digest = observation["frameEvidence"]["digest"]
        signature = frame_signature(observation)
        previous = digest_payloads.get(digest)
        if previous is None:
            digest_payloads[digest] = signature
        elif previous != signature:
            conflicts.append({
                "reason": "FRAME_DIGEST_EVENT_MISMATCH",
                "digest": digest,
            })

    if conflicts:
        return _empty(
            "CONFLICT",
            duplicateCount=len(duplicates),
            conflictCount=len(conflicts),
            duplicateObservationIds=duplicates,
            conflicts=conflicts,
        )

    ambiguous = []
    for observation in unique:
        if not observation["frameEvidence"]["authenticated"]:
            ambiguous.append({
                "reason": "UNAUTHENTICATED_FRAME",
                "observationId": observation["observationId"],
            })

    if ambiguous:
        return _empty(
            "AMBIGUOUS",
            duplicateCount=len(duplicates),
            ambiguousCount=len(ambiguous),
            duplicateObservationIds=duplicates,
            ambiguous=ambiguous,
        )

    frames, epoch_error = _group_frames(unique)
    if not epoch_error:
        ordered_frames, epoch_error = _order_frames(frames)
    if epoch_error:
        return _empty(
            "AMBIGUOUS",
            duplicateCount=len(duplicates),
            ambiguousCount=1,
            duplicateObservationIds=duplicates,
            ambiguous=[epoch_error],
        )

    collision = _counter_collision(ordered_frames)
    if collision:
        return _empty(
            "AMBIGUOUS",
            duplicateCount=len(duplicates),
            ambiguousCount=1,
            duplicateObservationIds=duplicates,
            ambiguous=[collision],
        )

    for reason, found in (
        ("SEQUENCE_CONTRADICTS_COUNTER", _sequence_contradicts_counter(ordered_frames)),
        ("LOWER_COUNTER_CLEARLY_LATER", _lower_counter_clearly_later(ordered_frames)),
    ):
        if found:
            return _empty(
                "AMBIGUOUS",
                duplicateCount=len(duplicates),
                ambiguousCount=1,
                duplicateObservationIds=duplicates,
                ambiguous=[{"reason": reason}],
            )

    transitions, refreshes = _classify(ordered_frames)
    late_ids = _late_observation_ids(observations, ordered_frames)
    current = transitions[-1]["eventType"] if transitions else None
    coverage = {}
    for transition in transitions:
        key = (
            transition["deviceId"]
            + ":"
            + str(transition["epoch"])
            + ":"
            + transition["eventType"]
            + ":"
            + str(transition["combinedCounter"])
        )
        coverage[key] = sorted(transition["gatewayIds"])

    return {
        "status": "OK",
        "logicalTransitionCount": len(transitions),
        "refreshCount": len(refreshes),
        "currentState": current,
        "duplicateCount": len(duplicates),
        "conflictCount": 0,
        "ambiguousCount": 0,
        "lateCount": len(late_ids),
        "transitionTypes": [item["eventType"] for item in transitions],
        "gatewayCoverage": coverage,
        "logicalTransitions": transitions,
        "refreshes": refreshes,
        "lateObservationIds": late_ids,
        "duplicateObservationIds": duplicates,
        "conflicts": [],
        "ambiguous": [],
    }


def _group_frames(observations):
    """Group receptions by digest, separately for each proven sensor epoch."""
    epoch_of, epoch_ends = _reception_epochs(observations)
    groups = OrderedDict()
    for observation in observations:
        digest = observation["frameEvidence"]["digest"]
        epoch = epoch_of.get(observation["observationId"], 0)
        for other_epoch, other_digest in groups:
            if other_digest != digest or other_epoch == epoch:
                continue
            later = groups[(other_epoch, digest)] if other_epoch > epoch else [observation]
            end = epoch_ends[min(epoch, other_epoch)]
            if min(map(synced_time, later)) - end <= CLOCK_TOLERANCE:
                # Possibly one frame heard through two clocks.
                return [], {"reason": "OVERLAPPING_RECEPTION_INTERVALS"}
        groups.setdefault((epoch, digest), []).append(observation)

    return [{
        "digest": digest,
        "deviceId": group[0]["deviceId"],
        "eventType": group[0]["eventType"],
        "sensorFrameCounter": group[0]["frameEvidence"]["sensorFrameCounter"],
        "sensorExtendedCounter": group[0]["frameEvidence"]["sensorExtendedCounter"],
        "combinedCounter": combined_counter(group[0]),
        "observations": group,
    } for (_, digest), group in groups.items()], None


def _reception_epochs(observations):
    """Epoch of each observationId and end of each epoch, by reception time."""
    if any(synced_time(item) is None for item in observations):
        return {}, []
    epoch_of, ends, max_seen = {}, [], None
    for item in sorted(observations, key=lambda o: (synced_time(o), combined_counter(o))):
        counter = combined_counter(item)
        if max_seen is None or max_seen - counter >= RESET_GAP:
            ends.append(None)
            max_seen = counter
        max_seen = max(max_seen, counter)
        ends[-1] = synced_time(item)
        epoch_of[item["observationId"]] = len(ends) - 1
    return epoch_of, ends


def _sequence_contradicts_counter(ordered_frames):
    """One board heard a lower counter after a higher one in the same boot."""
    highest = {}
    for frame in ordered_frames:
        for item in frame["observations"]:
            if item["sequence"] < highest.get(board_boot(item), 0):
                return True
        for item in frame["observations"]:
            key = board_boot(item)
            highest[key] = max(highest.get(key, 0), item["sequence"])
    return False


def _lower_counter_clearly_later(ordered_frames):
    for low in ordered_frames:
        for high in ordered_frames:
            if low["epoch"] != high["epoch"]:
                continue
            if low["combinedCounter"] >= high["combinedCounter"]:
                continue
            low_times = [t for t in map(synced_time, low["observations"]) if t]
            high_times = [t for t in map(synced_time, high["observations"]) if t]
            if (low_times and high_times
                    and max(low_times) - max(high_times) > CLOCK_TOLERANCE):
                return True
    return False


def _order_frames(frames):
    if not frames:
        return [], None
    if all(_frame_times(frame) is not None for frame in frames):
        return _order_synced_frames(frames)

    by_counter = sorted(frames, key=lambda item: item["combinedCounter"])
    span = by_counter[-1]["combinedCounter"] - by_counter[0]["combinedCounter"]
    if span >= RESET_GAP:
        return [], {"reason": "UNCORROBORATED_COUNTER_ROLLBACK"}
    return [dict(frame, epoch=0) for frame in by_counter], None


def _order_synced_frames(frames):
    if _ambiguous_rollback_overlap(frames):
        return [], {"reason": "OVERLAPPING_RECEPTION_INTERVALS"}

    timed = sorted(
        frames,
        key=lambda item: (min(_frame_times(item)), item["combinedCounter"]),
    )
    epochs = [[timed[0]]]
    max_seen = timed[0]["combinedCounter"]
    epoch_latest = max(_frame_times(timed[0]))
    for frame in timed[1:]:
        counter = frame["combinedCounter"]
        times = _frame_times(frame)
        if max_seen - counter >= RESET_GAP:
            if min(times) <= epoch_latest:
                return [], {"reason": "OVERLAPPING_RECEPTION_INTERVALS"}
            epochs.append([frame])
            max_seen = counter
            epoch_latest = max(times)
            continue
        epochs[-1].append(frame)
        if counter > max_seen:
            max_seen = counter
        epoch_latest = max(epoch_latest, max(times))

    ordered = []
    for epoch_index, epoch in enumerate(epochs):
        for frame in sorted(epoch, key=lambda item: item["combinedCounter"]):
            ordered.append(dict(frame, epoch=epoch_index))
    return ordered, None


def _ambiguous_rollback_overlap(frames):
    for index, left in enumerate(frames):
        left_times = _frame_times(left)
        left_min, left_max = min(left_times), max(left_times)
        for right in frames[index + 1:]:
            right_times = _frame_times(right)
            right_min, right_max = min(right_times), max(right_times)
            rollback = abs(left["combinedCounter"] - right["combinedCounter"]) >= RESET_GAP
            overlaps = left_min <= right_max and right_min <= left_max
            if rollback and overlaps:
                return True
    return False


def _frame_times(frame):
    times = []
    for observation in frame["observations"]:
        stamp = synced_time(observation)
        if stamp is None:
            return None
        times.append(stamp)
    return times


def _frame_time(frame):
    times = _frame_times(frame)
    if not times:
        return None
    return min(times)


def synced_time(observation):
    if observation.get("clockQuality") != "SYNCED" or not observation.get("observedAt"):
        return None
    stamp = observation["observedAt"]
    if stamp[-1] in "Zz":
        stamp = stamp[:-1] + "+00:00"
    if len(stamp) > 10 and stamp[10] in "Tt":
        stamp = stamp[:10] + "T" + stamp[11:]
    return datetime.fromisoformat(stamp)


def _counter_collision(ordered_frames):
    seen = {}
    for frame in ordered_frames:
        key = (frame["epoch"], frame["combinedCounter"])
        previous = seen.get(key)
        if previous is None:
            seen[key] = frame
        elif previous["digest"] != frame["digest"]:
            return {
                "reason": "COUNTER_COLLISION",
                "combinedCounter": frame["combinedCounter"],
                "digests": sorted([previous["digest"], frame["digest"]]),
            }
    return None


def _classify(ordered_frames):
    transitions = []
    refreshes = []
    current_type = None
    for frame in ordered_frames:
        gateway_ids = sorted({item["gatewayId"] for item in frame["observations"]})
        observation_ids = [item["observationId"] for item in frame["observations"]]
        record = {
            "deviceId": frame["deviceId"],
            "eventType": frame["eventType"],
            "digest": frame["digest"],
            "sensorFrameCounter": frame["sensorFrameCounter"],
            "sensorExtendedCounter": frame["sensorExtendedCounter"],
            "combinedCounter": frame["combinedCounter"],
            "epoch": frame["epoch"],
            "gatewayIds": gateway_ids,
            "observationIds": observation_ids,
        }
        starts_epoch = not transitions or transitions[-1]["epoch"] != frame["epoch"]
        if current_type is None or frame["eventType"] != current_type or starts_epoch:
            transitions.append(record)
            current_type = frame["eventType"]
        else:
            refreshes.append(record)
            transitions[-1]["gatewayIds"] = sorted(
                set(transitions[-1]["gatewayIds"]) | set(gateway_ids)
            )
            transitions[-1]["observationIds"].extend(observation_ids)
    return transitions, refreshes


def _late_observation_ids(observations, ordered_frames):
    order = {
        observation["observationId"]: (frame["epoch"], frame["combinedCounter"])
        for frame in ordered_frames
        for observation in frame["observations"]
    }
    seen_ids = set()
    latest = None
    late = []
    for observation in observations:
        observation_id = observation["observationId"]
        if observation_id in seen_ids:
            continue
        seen_ids.add(observation_id)
        key = order[observation_id]
        if latest is not None and key < latest:
            late.append(observation_id)
        if latest is None or key > latest:
            latest = key
    return late
