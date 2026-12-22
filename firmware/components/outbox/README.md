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

## Stack and flash

Large slot and payload buffers live in the object, not on the caller stack.
Compaction still erases flash sectors and must not run in a BLE callback.

Wear is bounded by `Config.max_erases`. The erase count is persisted in
append-only stats records and restored on `open()`.

## Storage

`EspPartitionStorage` binds the dedicated `kumi_outbox` data partition. It never
opens or erases the default NVS partition. The host tests use `tests/outbox`
fake flash. The `tests/outbox/idf_app` harness ships a partition table that
declares `kumi_outbox` for compile checks.
