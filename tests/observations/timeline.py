"""Reference for the center: observation-v1 records applied one at a time.

reconcile.py judges a complete batch and may withdraw an answer. The center
cannot withdraw a sent message, so it places each record against the frames it
already stored and never changes the ID of a stored transition.

One Timeline serves one deviceId and one source. received_at is the time the
center received the record. It is never an event time, only an upper bound for
the reception time of a record without a trusted clock.
"""
from __future__ import annotations

from itertools import count

try:
    from .reconcile import (
        CLOCK_TOLERANCE, RESET_GAP, board_boot, canonical, combined_counter,
        frame_signature, synced_time,
    )
except ImportError:
    from reconcile import (
        CLOCK_TOLERANCE, RESET_GAP, board_boot, canonical, combined_counter,
        frame_signature, synced_time,
    )


class Frame:
    def __init__(self, observation, counter):
        self.digest = observation["frameEvidence"]["digest"]
        self.signature = frame_signature(observation)
        self.event_type = observation["eventType"]
        self.counter = counter
        self.transition = None
        self.synced = []
        self.received = []
        self.sequences = []

    def add(self, observation, time, received_at):
        self.sequences.append((board_boot(observation), observation["sequence"]))
        if time is None:
            self.received.append(received_at)
        else:
            self.synced.append(time)

    @property
    def earliest(self):
        """None: nothing proves when the frame was first on air."""
        return min(self.synced) if self.synced else None

    @property
    def latest(self):
        return max(self.synced) if self.synced else max(self.received)


    def sequence_step(self, observation):
        """1: a board heard this frame after the observation, -1: before, 0: unknown."""
        for board, sequence in self.sequences:
            if board == board_boot(observation) and sequence != observation["sequence"]:
                return 1 if sequence > observation["sequence"] else -1
        return 0

    def heard_after(self, observation, time):
        return (self.sequence_step(observation) > 0
                or bool(time and self.synced and time <= self.latest))


class Epoch:
    def __init__(self):
        self.frames = []

    @property
    def head(self):
        return max(frame.counter for frame in self.frames)

    @property
    def start(self):
        times = [frame.earliest for frame in self.frames]
        return None if None in times else min(times)

    @property
    def end(self):
        return max(frame.latest for frame in self.frames)

    def near(self, counter):
        return abs(counter - self.head) < RESET_GAP

    def fits(self, counter, time):
        """Counter order and reception order agree for every distant frame."""
        for frame in self.frames:
            if abs(counter - frame.counter) < RESET_GAP:
                continue
            if frame.counter > counter:
                if frame.earliest is None or time >= frame.earliest:
                    return False
            elif time <= frame.latest and (frame.synced or not self.near(counter)):
                return False
        return True

    def contradicts(self, counter, time):
        """A lower counter was received clearly later than a higher one."""
        for frame in self.frames:
            if frame.counter > counter and time - frame.latest > CLOCK_TOLERANCE:
                return True
            if (frame.counter < counter and frame.synced
                    and frame.latest - time > CLOCK_TOLERANCE):
                return True
        return False


class Timeline:
    def __init__(self):
        self.epochs = []
        self.uncertain_until = None
        self._payloads = {}
        self._ids = count(1)

    @property
    def current_state(self):
        if self.uncertain_until or not self.epochs:
            return None
        return self._ordered(self.epochs[-1])[-1].event_type

    def transitions(self):
        """Stable ID, event type and counters, in event order."""
        result = []
        for epoch in self.epochs:
            for frame in self._ordered(epoch):
                if not result or result[-1]["id"] != frame.transition:
                    result.append({"id": frame.transition,
                                   "eventType": frame.event_type, "counters": []})
                result[-1]["counters"].append(frame.counter)
        return result

    def accept(self, observation, received_at):
        """Return (outcome, new transitions). Only new transitions may notify."""
        observation_id = observation["observationId"]
        payload = canonical(observation)
        if observation_id in self._payloads:
            if self._payloads[observation_id] == payload:
                return "DUPLICATE", []
            return self._reject("CONFLICT", received_at)

        signature = frame_signature(observation)
        digest = observation["frameEvidence"]["digest"]
        for epoch in self.epochs:
            for frame in epoch.frames:
                if frame.digest == digest and frame.signature != signature:
                    return self._reject("CONFLICT", received_at)

        self._payloads[observation_id] = payload
        time = synced_time(observation)
        if time is not None and time - received_at > CLOCK_TOLERANCE:
            time = None
        if not observation["frameEvidence"]["authenticated"]:
            return self._reject("AMBIGUOUS", time or received_at)

        counter = combined_counter(observation)
        epoch = self._find_epoch(counter, time)
        if (epoch is None or self._repeats_too_soon(epoch, digest, time)
                or self._sequence_contradicts(epoch, counter, observation)):
            self.epochs = [item for item in self.epochs if item.frames]
            return self._reject("AMBIGUOUS", time or received_at)
        for frame in epoch.frames:
            if frame.counter == counter:
                if frame.digest != digest:
                    return self._reject("AMBIGUOUS", time or received_at)
                frame.add(observation, time, received_at)
                return "SAME_FRAME", []

        frame = Frame(observation, counter)
        frame.add(observation, time, received_at)
        return self._join(epoch, frame, observation, time, received_at)

    def _find_epoch(self, counter, time):
        if not self.epochs:
            return self._new_epoch(0)
        if time is None:
            # Only the counter can place this record. It must be near the current
            # head and beyond every counter that an earlier epoch can explain.
            current = self.epochs[-1]
            if current.near(counter) and all(
                    counter - epoch.head >= RESET_GAP for epoch in self.epochs[:-1]):
                return current
            return None

        for index in range(len(self.epochs) - 1, -1, -1):
            epoch = self.epochs[index]
            earlier = self.epochs[index - 1] if index else None
            if earlier is not None and time <= earlier.end:
                continue
            if epoch.fits(counter, time):
                return None if epoch.contradicts(counter, time) else epoch
            if epoch is self.epochs[-1] and time > epoch.end:
                # Only a distant higher counter can still disagree: a reset.
                return self._new_epoch(index + 1)
            if epoch.start is not None and time < epoch.start:
                if earlier is not None and earlier.fits(counter, time):
                    return None if earlier.contradicts(counter, time) else earlier
                return self._new_epoch(index)
            return None
        return None

    def _repeats_too_soon(self, epoch, digest, time):
        """One frame heard through two clocks must not look like two epochs."""
        index = self.epochs.index(epoch)
        for other_index, other in enumerate(self.epochs):
            if other is epoch:
                continue
            for frame in other.frames:
                if frame.digest != digest:
                    continue
                if frame.earliest is None or time is None:  # Nothing separates them.
                    return True
                if other_index < index:
                    gap = time - other.end
                else:
                    gap = frame.earliest - max([time] + [f.latest for f in epoch.frames])
                if gap <= CLOCK_TOLERANCE:
                    return True
        return False

    def _sequence_contradicts(self, epoch, counter, observation):
        """The board's own reception order disproves this place in the timeline."""
        place = (self.epochs.index(epoch), counter)
        for index, other in enumerate(self.epochs):
            for frame in other.frames:
                position = (index, frame.counter)
                step = frame.sequence_step(observation)
                if (step > 0 and position < place) or (step < 0 and position > place):
                    return True
        return False

    def _new_epoch(self, index):
        epoch = Epoch()
        self.epochs.insert(index, epoch)
        return epoch

    def _join(self, epoch, frame, observation, time, received_at):
        ordered = self._ordered(epoch)
        before = [item for item in ordered if item.counter < frame.counter]
        after = [item for item in ordered if item.counter > frame.counter]
        previous = before[-1] if before else None
        following = after[0] if after else None
        same = [item for item in (previous, following)
                if item is not None and item.event_type == frame.event_type]
        if not same and after and not any(
                item.heard_after(observation, time) for item in after):
            # A lower counter alone does not prove a late record. After a small
            # sensor restart this could be the current state.
            return self._reject("AMBIGUOUS", time or received_at)

        epoch.frames.append(frame)
        late = following is not None or epoch is not self.epochs[-1]
        # A frame that may be older than a rejected record proves nothing new.
        if not late and self.uncertain_until and time and time > self.uncertain_until:
            self.uncertain_until = None
        if same:
            frame.transition = same[0].transition
            return "REFRESH", []

        frame.transition = next(self._ids)
        created = [{"id": frame.transition, "eventType": frame.event_type, "late": late}]
        if previous and following and previous.transition == following.transition:
            split = next(self._ids)
            old = previous.transition
            for item in after:
                if item.transition == old:
                    item.transition = split
            created.append({"id": split, "eventType": following.event_type, "late": True})
        return "NEW_TRANSITION", created

    def _reject(self, outcome, heard_until):
        self.uncertain_until = max(heard_until, self.uncertain_until or heard_until)
        return outcome, []

    @staticmethod
    def _ordered(epoch):
        return sorted(epoch.frames, key=lambda frame: frame.counter)
