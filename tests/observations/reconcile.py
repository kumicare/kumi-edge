"""Reference dual-receiver reconciliation for observation-v1 fixtures.

Identity rules:
- observationId deduplicates retries of one gateway record.
- frame digest groups receptions of the same authenticated frame.
- logical transitions follow eventType changes in combined-counter order.
- combined counter is sensorExtendedCounter * 256 + sensorFrameCounter.
- RSSI, clocks, gateway sequence and observationId never merge records.
- A counter rollback is a reset only with corroborated epoch evidence.
"""
from __future__ import annotations

from collections import OrderedDict
from datetime import datetime
import json

# Detect a possible epoch split. Gap size alone never proves a reset.
# Measured in combined frames: extended * 256 + frame counter.
RESET_GAP = 200


def combined_counter(frame_or_evidence):
    evidence = frame_or_evidence.get("frameEvidence", frame_or_evidence)
    return evidence["sensorExtendedCounter"] * 256 + evidence["sensorFrameCounter"]


def canonical(observation):
    return json.dumps(observation, sort_keys=True, separators=(",", ":"))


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
        signature = (
            observation["deviceId"],
            observation["eventType"],
            observation["frameEvidence"]["sensorFrameCounter"],
            observation["frameEvidence"]["sensorExtendedCounter"],
            observation["frameEvidence"]["authenticated"],
        )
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

    frames = OrderedDict()
    for observation in unique:
        digest = observation["frameEvidence"]["digest"]
        group = frames.get(digest)
        if group is None:
            frames[digest] = {
                "digest": digest,
                "deviceId": observation["deviceId"],
                "eventType": observation["eventType"],
                "sensorFrameCounter": observation["frameEvidence"]["sensorFrameCounter"],
                "sensorExtendedCounter": observation["frameEvidence"]["sensorExtendedCounter"],
                "combinedCounter": combined_counter(observation),
                "observations": [observation],
            }
        else:
            group["observations"].append(observation)

    if ambiguous:
        return _empty(
            "AMBIGUOUS",
            duplicateCount=len(duplicates),
            ambiguousCount=len(ambiguous),
            duplicateObservationIds=duplicates,
            ambiguous=ambiguous,
        )

    ordered_frames, epoch_error = _order_frames(list(frames.values()))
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
        stamp = _synced_time(observation)
        if stamp is None:
            return None
        times.append(stamp)
    return times


def _frame_time(frame):
    times = _frame_times(frame)
    if not times:
        return None
    return min(times)


def _synced_time(observation):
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
        frame["digest"]: (frame["epoch"], frame["combinedCounter"])
        for frame in ordered_frames
    }
    seen_ids = set()
    latest = None
    late = []
    for observation in observations:
        observation_id = observation["observationId"]
        if observation_id in seen_ids:
            continue
        seen_ids.add(observation_id)
        key = order[observation["frameEvidence"]["digest"]]
        if latest is not None and key < latest:
            late.append(observation_id)
        if latest is None or key > latest:
            latest = key
    return late
