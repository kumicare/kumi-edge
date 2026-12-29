# Dual-receiver observation contract (v1)

This directory defines **observation-v1**, a versioned per-gateway reception
record that sits beside [`sensor-event-v1`](../sensor-event-v1.schema.json).
The v1 door event schema is unchanged. Observation-v1 does not publish on the
v1 event topic and does not reuse a v1 `eventId`.

A logical door transition, a per-gateway reception, and a retry of that
reception are three different identities. The center may later accept two
observation records and create one durable notification. This contract only
specifies the records, identity rules, synthetic fixtures and a reference
reconciliation model. It does not deploy firmware, MQTT, or backend changes.

## Why a separate contract

v1 `deviceId` names the sensor. Dual reception needs a second identity for the
board that heard the advertisement. Two boards that hear the same frame will
almost always report different RSSI values, clocks and local UUIDs. Copying
those two records onto one v1 `eventId` is a conflict under the current
backend rule that same-ID, different-payload messages are quarantined.

Until a second source path is verified, both boards must not publish duplicate
v1 events. Observation-v1 is the record format for that later path.

Proposed topic, not deployed by this change:

```text
care/observation/v1/home/{homeId}/gateway/{gatewayId}/device/{deviceId}
```

Each gateway may publish only its own `gatewayId`. QoS 1 retries must reuse
the original `observationId` and every payload field.

## Identities

| Field | Role | Shared across boards? |
| --- | --- | --- |
| `deviceId` | Logical sensor. Same meaning as v1 `deviceId`. | Yes, for one assigned door sensor |
| `gatewayId` | Receiver board | No |
| `observationId` | One reception record on one gateway | No |
| `bootId` / `bootCounter` | Gateway boot that captured the frame | No |
| `sequence` | Reception order on that boot | No |
| `frameEvidence.digest` | SHA-256 of authenticated service-data bytes | Yes, when both boards hear the same frame |
| `rssi` | Diagnostic signal strength | No |
| `observedAt` | Gateway reception time when the clock is `SYNCED` | Only as a diagnostic |

Never treat RSSI, a local UUID, a short counter, a gateway sequence, or a
fixed time bucket as sensor identity or as a logical transition key.

`observationId` is stable across retries of the **same** stored reception.
A later identical BLE advertisement is a new reception if the gateway stores
it separately; reconciliation still collapses it by frame digest.

No field identifies a logical transition. The first counter of a transition can
still change when an earlier frame of the same state arrives late. The center
therefore creates its own transition ID, keeps it for the life of the
transition, and uses it as the notification key.

## Record fields

Required fields are listed in
[`observation-v1.schema.json`](observation-v1.schema.json).

- **Sensor vs gateway.** `deviceId` is the door sensor. `gatewayId` is the
  ESP32 or ESP32-S3 that received the frame. The two values must differ in
  role even if a misconfiguration made the strings look similar.
- **Boot.** `bootId` is unique per gateway boot. `bootCounter` is the
  persisted boot count. After reboot, `sequence` starts again; the new
  `bootId` keeps the new records distinct from the previous boot.
- **Sequence.** Unsigned 32-bit reception counter scoped to
  `(gatewayId, bootId)`. Wrap or reset of this counter is not a sensor event.
- **Clock quality.** `SYNCED` requires a timezone-qualified `observedAt`.
  UTC `T`/`Z` markers may be upper or lower case. `UNSYNCED` and `UNKNOWN`
  require `observedAt: null`. `monotonicMs` is comparable only inside one
  `(gatewayId, bootId)`.
- **RSSI.** Integer dBm, diagnostic only.
- **Observation ID.** UUID generated once and persisted before send.
- **Frame evidence.** SHA-256 digest, authentication flag, 8-bit frame
  counter and 24-bit extended counter. The 8-bit counter increments on every
  advertisement. The extended counter is the high 24 bits of a 32-bit value
  and increments only when the 8-bit counter overflows. Order, collision and
  reset checks use the combined value
  `sensorExtendedCounter * 256 + sensorFrameCounter`. Raw advertisements,
  MAC addresses, bindkeys and household identifiers are forbidden. This
  counter model follows public MiBeacon notes and other Xiaomi devices. The
  MCCGQ02HL door sensor still needs the same counter behaviour confirmed in
  the hardware stage.

`source=SYNTHETIC_OBSERVATION` marks offline fixtures. Synthetic records must
never create care notifications.

## Repeat advertisements versus fast transitions

Xiaomi door sensors re-advertise. The 8-bit counter and digest change even
when the contact state does not.

- **Same digest** in one sensor epoch means the same authenticated frame. Dual
  reception and identical repeats collapse to one frame group. The digest
  covers only the frame content and its counters, so a sensor that restarts its
  counter can produce an old digest again. Digests are unique per epoch only.
- **Different digest and a changed `eventType`** is a new logical transition,
  even if the two receptions are milliseconds apart. Rapid
  OPEN → CLOSED → OPEN is three transitions.
- **Different digest and the same `eventType`**, with continuous counters and
  no intervening opposite type, is a refresh of the current state. It adds
  evidence and does not create another logical transition.

A missed opposite transition between two same-state frames cannot be
reconstructed from those two frames alone. Missing events never imply safety.
In this case OPEN, a missed CLOSED and OPEN count as one opening, also after
hours. Issue #12 must measure how long the sensor repeats a state and whether it
sends while idle. Do not add a time rule before that.

## Reset, wrap and late replay

- **8-bit wrap.** `sensorFrameCounter` 255 followed by 0 is a wrap when
  `sensorExtendedCounter` increases by one, for example 255/0 then 0/1.
  The combined counter continues forward. It is not a reset.
- **Sensor reset.** A far-backward combined counter is only a candidate
  epoch split. Gap size alone is not reset evidence: the same rollback can
  be a delayed older frame. A reset is accepted only when every involved
  record is `SYNCED` and the rollback is visible in reception-time order
  across the whole history. A counter that sits between the two endpoints
  must not hide a large rollback. Compare every high-counter reception
  interval with every low-counter reception interval across all gateways.
  If those intervals touch or overlap, the batch is `AMBIGUOUS` and
  `currentState` stays null. If any record is unsynced, a full combined
  counter span of `RESET_GAP` or more frames is also `AMBIGUOUS`; adjacent
  gaps alone must not hide that span. This last rule is for a batch without
  receipt times. The center has more evidence, see
  [Rules for the center](#rules-for-the-center). Counters from different epochs must
  not be compared as one series. The first authenticated frame of a
  confirmed new epoch is a new logical transition even if `eventType` is
  unchanged.
- **Repeated digest across a reset.** Equal digests belong to two epochs only
  if a reset is proven between them and the later reception is more than
  `CLOCK_TOLERANCE` (15 s) after the end of the earlier epoch. Otherwise it may
  be one frame heard through two clocks, which is `AMBIGUOUS`.
- **Restart from a low counter.** A rollback of fewer than `RESET_GAP` frames is
  normally an older frame that arrives late. It is not late, but a sensor
  restart or a wrong clock, in two cases:
  - One board heard the lower counter after a higher one. `sequence` in the same
    `(gatewayId, bootId)` proves this without any clock, `SYNCED` or not.
  - The lower counter was received more than `CLOCK_TOLERANCE` later than a
    higher one.

  Both are `AMBIGUOUS`, never a silent late record. Records are accepted again
  when the counter passes the old value.
- **Clock tolerance.** 15 s follows from the firmware limits: a time reply is
  accepted for up to 10 s, the wall clock is read in whole seconds, and one reply
  is used for at most one hour. This assumes a correct time server and has not
  been measured on a board.
- **Gateway reboot.** A new `bootId` resets gateway `sequence` only. Sensor
  counters continue to identify the door epoch.
- **Out of order.** Arrival order is not event order. Reorder by sensor
  epoch and the combined counter when those fields are present and
  comparable.
- **Late replay.** A delayed observation of an older frame may add gateway
  coverage to that historical transition. It must not overwrite a newer
  current state. QoS retries reuse `observationId`; they are duplicates, not
  new transitions.

## Reconciliation outcomes

The reference model in `tests/observations/reconcile.py` expects
schema-valid observation-v1 records. It returns:

| Status | Meaning |
| --- | --- |
| `OK` | Records classified; `currentState` is the newest logical transition |
| `CONFLICT` | Same `observationId` with different payload, the same digest decoded as two different events, or mixed `deviceId` values in one batch |
| `AMBIGUOUS` | Dual reports cannot be ordered or correlated without guessing, including an unsynced or uncorroborated counter rollback, or a lower counter that was clearly heard later |

The first valid observation of a transition is enough to form that
transition. The reconciler does not wait for the other board. A second board
only supplements coverage.

`CONFLICT` and `AMBIGUOUS` leave `currentState` null. Guessing a merge from
RSSI or a time bucket is forbidden. `SYNCED` `observedAt` may corroborate
whether a counter rollback is a reset or a delayed older frame. It must not
merge two different digests into one reception.

Reconcile one logical `deviceId` at a time. A mixed-sensor batch is rejected.
Gateway coverage is keyed by `deviceId`, epoch, `eventType` and the
combined counter so two transitions in one 256-frame window, or a later
epoch that reuses a counter, keep distinct coverage.

## Rules for the center

The batch model above may withdraw its answer when more records arrive. The
center cannot withdraw a sent message. It applies records one at a time, in one
timeline per `deviceId` and `source`. The reference is
`tests/observations/timeline.py`.

**Receipt time.** The center knows when it received each record. This is never
an event time, but the frame cannot have been heard later. A stored frame without
a `SYNCED` reception counts as "received no later than its receipt time". A
`SYNCED` time more than `CLOCK_TOLERANCE` after receipt is treated as `UNSYNCED`.

**Epoch.** A record joins the current epoch when its counter order agrees with
its reception order for every stored frame that is `RESET_GAP` or more away:

- `SYNCED`: a lower stored frame must be earlier and a higher one later. A
  stored frame without a `SYNCED` reception does not count against a record that
  is within `RESET_GAP` of the highest counter of the epoch.
- `SYNCED`, `RESET_GAP` or more below the highest counter and later than the
  whole epoch: a reset, so a new epoch.
- `SYNCED` and not later than the end of the previous epoch: the same rules
  apply to that epoch. A record from before the first frame of an epoch can also
  form an earlier epoch of its own.
- `UNSYNCED`: the counter must be within `RESET_GAP` of the highest counter of the
  current epoch, and `RESET_GAP` or more above every earlier epoch.
- Anything else is `AMBIGUOUS`. The center never re-splits a stored epoch.

One old `UNSYNCED` record therefore cannot make the whole history ambiguous.

**Reception order of one board.** If `sequence` in the same
`(gatewayId, bootId)` disagrees with the place that the counter or the clock gives,
the record is `AMBIGUOUS`.

**Outcome.** Inside an epoch, compare with the neighbours by combined counter:

| Outcome | Case | New transitions |
| --- | --- | --- |
| `DUPLICATE` | Same `observationId` and payload | 0 |
| `SAME_FRAME` | Same digest, only more gateway coverage | 0 |
| `REFRESH` | A neighbour has the same type. Also when the new frame is the earliest of the transition | 0 |
| `NEW_TRANSITION` | No neighbour has the same type. Below the highest counter this needs evidence, see below | 1 |
| `NEW_TRANSITION` | An opposite frame inside a stored transition. The frames after it become a transition of their own | 2 |
| `REMOVED` | Belongs only to a transition that the center already removed, see Retention | 0 |
| `CONFLICT`, `AMBIGUOUS` | As in the table above. No stored transition changes | 0 |

**Evidence for a late transition.** A lower counter does not prove that a record
is old; after a small restart it can be the current state. A new transition
below the highest counter of its epoch therefore needs a stored frame with a
higher counter that was heard later: by `sequence` of the same board and boot, or
because both are `SYNCED` and the new record is not later. Otherwise it is
`AMBIGUOUS`. An `UNSYNCED` record from the other board never has this evidence.

A transition ID never changes and is never reused. Only a new transition may
create a notification. It is late if a newer frame was already stored; a split
marks both new transitions late.

**Retention.** The center may remove a transition together with its frames and
observations after its retention period, but never the current transition. It
keeps the epoch, counter, digest and `eventType` of each removed frame, and
judges every record without a trusted time against them as well.

The outcome is `REMOVED` if a record belongs only to what was removed:

- Without a trusted time: the record would be `SAME_FRAME` or `REFRESH` of a
  removed frame.
- With a trusted time: the time is older than the retention period, and counter,
  digest and `eventType` equal those of a removed frame.

A `REMOVED` record is acknowledged but not stored. It changes no state and
creates no notification. Every other record follows the normal rules, so an
`AMBIGUOUS` one is still stored, makes the current state unknown and may cause a
notice. One exception: a record without a trusted time whose digest contradicts
only removed frames is `AMBIGUOUS` instead of `CONFLICT`, because no stored
record is left to refer to.

`tests/observations/timeline.py` does not model retention.

After `CONFLICT` or `AMBIGUOUS` the current state is unknown (null). It is known
again when a frame with the highest counter is accepted whose `SYNCED` time is
later than the rejected record (its receipt time if it has no trusted time). For
`CONFLICT` it is always the receipt time, because a contradictory record cannot
prove when it was heard. A rejected record is never used to place later records,
so it cannot block them.

There is no timeout. Without such a trusted time the state stays unknown, for
example while no board has a synced clock or while every `observedAt` is in the
future and therefore not trusted. This is chosen on purpose: receipt alone cannot
show that a frame is newer than the rejected record. Only the current state is
held back. New transitions are still stored and may still create notifications.

**Known limits.** A sensor restart below `RESET_GAP` stays undetected only if the
board that hears the low counter has not delivered any higher counter of this
epoch in its current boot, and one of these is true:

- The low frame repeats a stored digest or has the type of a neighbour, and it is
  `UNSYNCED` or was heard within `CLOCK_TOLERANCE` of the last high one. It is
  taken for an old copy: no message, and the old state stays.
- Its low record arrives first and the other board then delivers the older high
  counter within `CLOCK_TOLERANCE`, or without a trusted time on either side. The
  older state is then announced as current.

This needs a restart, a board that missed all recent frames, and this timing
together, so it should be rare. The rate is unknown until #12 shows whether the
sensor restarts its counter at all. It ends with the next record that has a
trusted time or comes from a board that heard both sides.

## Offline identity limits

A gateway that is offline, unsynced, or replaying after reconnect can still
name **its own** reception. It cannot, by itself, name the logical door
transition for the household.

1. **Reception identity survives offline capture.** `observationId`,
   `gatewayId`, `bootId`, `sequence`, `monotonicMs`, RSSI and frame digest
   can be assigned without a network or a trusted wall clock.
2. **Logical identity does not.** The other board will mint a different
   `observationId` for the same physical frame. Matching those two records
   requires authenticated frame evidence, not the observation IDs.
3. **Unsynced clocks cannot order two boards.** `monotonicMs` is local to one
   boot. `observedAt` is unusable unless `clockQuality` is `SYNCED` on every
   record being compared. Time buckets are not a substitute.
4. **RSSI cannot identify the sensor or the transition.** Placement and
   multipath change RSSI independently on each board.
5. **Short counters wrap and reset.** An 8-bit frame counter, a gateway
   sequence, or a boot counter is not a durable unique key. After wrap or
   battery reset, old and new values collide unless the digest and epoch are
   considered together. An unsynced counter rollback cannot distinguish reset
   from delayed replay and must stay `AMBIGUOUS`.
6. **Replay after reconnect keeps the original payload.** Arrival time at the
   center is not the event time. A late older observation must not become the
   current door state.
7. **One board is enough to observe; two boards are not a guarantee.** If
   both receivers miss a frame, the transition is gone. Dual reception
   reduces miss probability; it does not invent coverage.
8. **Same digest is not proof of the same radio packet.** Identical service
   data can be re-advertised. Pairing two boards on digest overlap shows
   content overlap, not a unique over-the-air transmission.
9. **Without authenticated frame evidence, do not merge.** Unauthenticated
   or incomplete evidence stays `AMBIGUOUS`. Comparison testing may still
   log both records.
10. **Synthetic fixtures are not physical CLOSED validation.** Passing these
    files does not prove room-to-LINE delivery, flash durability, or that a
    missed event would have been safe.

## Synthetic fixtures

[`fixtures/`](fixtures/) contains two-board arrival traces for:

| Fixture | Case |
| --- | --- |
| `a-only` | Only gateway A heard the transition |
| `b-only` | Only gateway B heard the transition |
| `both` | Both boards heard the same frame |
| `rapid-open-close-open` | Three fast transitions with distinct frames |
| `replay` | Same `observationId` retried with an identical payload |
| `conflicts` | Same `observationId` with a changed payload |
| `ambiguous` | Dual reports that cannot be correlated |
| `repeat-vs-fast` | Same-state refresh versus a later real transition |
| `reset-wrap` | Counter wrap, then a sensor epoch reset |
| `late-replay` | Older CLOSED arriving after a newer OPEN |
| `neighbour-repeats` | Each board heard a different repeat, the earlier one arrives last |
| `late-split` | A late CLOSED splits one stored OPEN into two |
| `unsynced-history` | One old UNSYNCED record: batch ambiguous, center continues |
| `reset-repeated-digest` | The same digest before and after a reset |
| `low-restart` | A lower counter with a clearly later time |
| `missed-opposite` | Both boards missed a CLOSED between two OPEN frames |

`expect` is the result of the batch model. `receivedAt` and `expectCenter` are the
input and result of the center model. They differ for ambiguous and conflicting
traces, because the center keeps transitions that it already announced.

All identifiers, digests and timestamps are synthetic. Fixtures contain no
raw BLE captures, credentials or household data.

Validate locally from the repository root:

```sh
python -m unittest discover -s tests/observations -v
bash scripts/check.sh
```
