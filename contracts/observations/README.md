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

- **Same digest** means the same authenticated frame. Dual reception and
  identical repeats collapse to one frame group.
- **Different digest and a changed `eventType`** is a new logical transition,
  even if the two receptions are milliseconds apart. Rapid
  OPEN → CLOSED → OPEN is three transitions.
- **Different digest and the same `eventType`**, with continuous counters and
  no intervening opposite type, is a refresh of the current state. It adds
  evidence and does not create another logical transition.

A missed opposite transition between two same-state frames cannot be
reconstructed from those two frames alone. Missing events never imply safety.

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
  gaps alone must not hide that span. Counters from different epochs must
  not be compared as one series. The first authenticated frame of a
  confirmed new epoch is a new logical transition even if `eventType` is
  unchanged.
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
| `AMBIGUOUS` | Dual reports cannot be ordered or correlated without guessing, including an unsynced or uncorroborated counter rollback |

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

All identifiers, digests and timestamps are synthetic. Fixtures contain no
raw BLE captures, credentials or household data.

Validate locally from the repository root:

```sh
python -m unittest discover -s tests/observations -v
bash scripts/check.sh
```
