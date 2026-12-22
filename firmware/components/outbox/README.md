# Observation outbox

Single-owner durable queue for observation ID and payload bytes.

## Ownership

Call every method from one owner task. BLE and MQTT callbacks must post work to
that task. The component has no internal lock.

`ObservationView` pointers refer to internal buffers and stay valid only until
the next `Outbox` call.

## Delivery states

- `Pending`: persisted, not yet acknowledged by the broker.
- `BrokerAcked`: PUBACK received. This is broker receipt only.
- `BackendCommitted`: optional later confirmation. Phase 0 has no device
  downlink for this signal, so PUBACK also frees pending capacity.
- `Retired`: oldest broker-acked history entry dropped to keep the acked list
  bounded.

Pending capacity overflow returns `Overflow` and never deletes a pending record.
The overflow counter stays in RAM during an overflow episode and is persisted
just before the next record.

The broker-acked dedup window is bounded by `acked_history`. Re-enqueuing a
retired ID is accepted as a new pending record. Backend idempotency by
observation ID remains required.

A 128 KiB `kumi_outbox` partition (64 KiB per bank, 63 slots per bank at
`kSlotSize = 1024`) supports the default capacity 16 and history 16.
`open()` requires at least `capacity + acked_history + 8` slots per bank.
The production firmware partition table (issue #11) must allocate at least
`128K` for `kumi_outbox`.

## Payload and slot size (v2 format)

`observation-v1` compact JSON with every field at its schema maximum is **825
bytes** (828 bytes with nanosecond fractional seconds):

- Envelope and fixed keys (`contractVersion`, `observationId` UUID, `bootId`
  UUID, `sensorType`, `eventType="LEFT_OPEN"`, `clockQuality="SYNCED"`,
  `source="SYNTHETIC_OBSERVATION"`, `frameEvidence` keys): 464 bytes
- `deviceId` (max 100 chars) + `gatewayId` (max 100 chars): 200 bytes
- `bootCounter` (uint64 max, 20 digits) + `sequence` (4294967295, 10 digits) +
  `monotonicMs` (uint64 max, 20 digits) + `rssi` (`-127`, 4 chars): 54 bytes
- `observedAt` RFC 3339 with microseconds and offset
  (`2026-12-31T23:59:59.999999+00:00`, 34 chars) + `digest` (64 hex chars) +
  `sensorFrameCounter` (`255`) + `sensorExtendedCounter` (`16777215`) +
  `authenticated` (`false`): 107 bytes

(Current fixtures in `contracts/observations/fixtures/` are 557–577 bytes
compact.)

Selected limits (enforced by `static_assert` in `outbox.cpp`):

- `kMaxPayloadLen = 960` bytes (135 bytes of headroom over 825 bytes).
- Record overhead: 24-byte header + 36-byte `kMaxIdLen` + 1-byte commit mark =
  61 bytes, so minimum slot size is `61 + 960 = 1021` bytes.
- `kSlotSize = 1024` bytes (4-byte aligned for NOR flash writes, and divides a
  4096-byte flash sector evenly: 4 slots per sector).

### Compatibility with v1 (576-byte slots)

Format magics were bumped from v1 (`KBNK` / `OBX1` / `TAT1`) to v2 (`KBN2` /
`OBX2` / `TAT2`). Data written by the old 576-byte slot layout fails both the
bank header check and the record magic check at the 1024-byte stride, so v1
records are never misread as valid v2 records. `open()` returns `Corrupt` and
keeps the v1 data, because it may hold observations that were not delivered.
Erase the `kumi_outbox` partition by hand before the first start with v2.

## Flash errors

- A read error during `open()` returns `StorageError` and stops all writes and
  erases. The caller can call `open()` again.
- `open()` formats only a partition that was read completely and is blank. The
  only exception is an incomplete first header, which a power loss during the
  first format leaves behind; no record can exist at that time. Any other
  content without a v2 record returns `Corrupt` and stays as it is.
- Every append first reads the slot and uses it only when it is erased. A partly
  written slot is skipped and becomes usable again after its bank is erased.
- Compaction changes the index only after the header of the new bank is valid.
  If the header write fails and the header cannot be read back, the outbox
  closes itself: that call returns `StorageError`, `opened()` is false and the
  owner must call `open()` again.
- After `StorageError` from `enqueue()` the record is not in the queue, but it
  may be in flash and appear after a restart. Retry with the same ID and payload.

## Stack, RAM, and flash

Large slot and payload buffers live in the object, not on the caller stack.
Allocate `Outbox` in static storage and never assume PSRAM. `salvage_payload_`
(previously `64 * 512 = 32 KiB`; would be `64 * 960 = 60 KiB` at the new limit)
was removed. During `salvage()`, if all live records already
exist in one bank, the opposite bank is erased and live payloads are streamed
through `scratch_payload_` (960 B). If live records are split across both banks
(for example, both headers damaged plus a corrupted slot), `salvage()` picks the
bank with more free trailing slots as `src` and stages missing live records from
`dest` into `src` (payload bytes first, commit mark `0xC3` last, `Pending`
before `BrokerAcked`) **before** erasing `dest`. Cutting power at any point
during staging or copy leaves all `Pending` records intact in flash for the next
`open()`.

If neither bank has enough free trailing slots to stage every missing record,
`salvage()` does **not** wedge the device in `Corrupt`: it prioritizes keeping
`Pending` over `BrokerAcked`, drops the oldest unstageable entries, increments
`salvage_dropped_count()`, and persists that counter in the v2 stats record so
drops are never silent.

Compaction still erases flash sectors and must not run in a BLE callback.
Host tests compile the outbox with ASan/UBSan and reject any function whose
`-fstack-usage` exceeds 1024 bytes.

Measured `sizeof(Outbox)` on 64-bit host at `kMaxPayloadLen = 960`,
`kSlotSize = 1024`:

- With `salvage_payload_[64][960]` (old design at the new limit): **69128 bytes**.
- Without `salvage_payload_` (this design at the new limit): **7696 bytes**.

Wear is bounded by `Config.max_erases`. The erase count is persisted in
append-only stats records and restored on `open()`.

## Storage

`EspPartitionStorage` binds the dedicated `kumi_outbox` data partition. It never
opens or erases the default NVS partition. The host tests use `tests/outbox`
fake flash. The `tests/outbox/idf_app` harness ships a partition table that
declares `kumi_outbox` for compile checks.
