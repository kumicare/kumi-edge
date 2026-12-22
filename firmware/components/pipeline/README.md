# Owner pipeline

Joins the other components into one flow: BLE sample, repeat filter, observation
record, durable outbox, MQTT publisher. One task owns it. The application adds the
adapters, the task and the log output.

## Use

Allocate `Pipeline` statically (17 KiB on both boards) and keep every object in
`Parts` alive. Call all methods from one task.

```cpp
owner.start(image_buffer, target); // once
for (;;) {
    if (owner.tick())              // true every 5 s
        log(format_status(owner.status()), owner.health().format_heartbeat());
    vTaskDelay(pdMS_TO_TICKS(20));
}
```

`tests/pipeline/idf_app` shows the wiring with the real adapters, except BLE.

## Start order

1. Open NVS. Without it nothing else starts.
2. Count the boot and save it. Without a saved counter the radio stays off and nothing
   is recorded. Records of earlier boots may still be sent.
3. Load the settings. Without them the board waits; `settings()` names the fields.
4. Open the outbox, then check the route (below).
5. Start BLE, and only then create the `bootId`, because random numbers need the radio.
6. In `lab_network` mode only: start Wi-Fi and MQTT. In any other mode no method of
   `WifiAdapter` or `MqttTransport` is ever called, and no clock is synchronized.

Failed steps are tried again every 2 s, except these: a failed boot counter or missing settings
need a restart, and a radio that did not start counts as a stalled scanner, so the
watchdog restarts the board.

## Rules

- **Source.** Everything from `Radio` becomes `XIAOMI_BLE`. Test data enters only through
  `inject_synthetic()` and always becomes `SYNTHETIC_OBSERVATION`. It does not count as
  a sign of life from the sensor and does not hide a real frame with the same bytes.
- **Repeats.** An exact copy of a stored frame, heard again within 60 s, is not stored
  again. A frame is remembered as stored only after the outbox accepted it. A refresh with a
  new counter is a different frame and does use a slot.
- **Full outbox.** New door frames are refused and counted once each in `lost_full`.
  Pending records stay. A later repeat can still be stored; the count then goes down.
- **Storage faults.** The record waits in RAM with the same ID and bytes, the outbox is
  opened again, and the write is repeated. Later samples stay in the radio queue.
- **Publishing** needs Wi-Fi, a clock that was synchronized since boot, an open outbox and
  the right route. A time server that is lost later does not stop it.
- **Time.** One SNTP answer dates receptions for 2 hours. It has whole seconds, so
  `observedAt` can be up to 1 s early.
- **Work per tick:** at most 4 samples, one new record and one acknowledgement. Either of
  the last two can trigger an outbox compaction, which erases 16 sectors.

## Route

Records do not say which broker or home they belong to, and the publisher sends all of
them to the current topic. The store key `route` therefore holds a 64-bit SHA-256 prefix of broker
host, port, home, gateway and device ID. It is saved before the first record exists.

If the settings name another route while records are pending, the state is
`route=changed`: nothing is published, recorded or deleted. Bring the old settings back
to deliver the records. With an empty outbox the new route is accepted at the next start.
`route=unknown` means that records are pending but the key is missing, for example after
NVS was replaced. Other settings, such as passwords, Wi-Fi and certificates, can change at any time.

Records captured in `capture_only` mode belong to the broker in the profile of that
time. Enter the real broker from the start, even if it is not used yet.

Before saving new settings: call `stop_capture()`, check `status()` for `pending` and
`waiting`, save, and restart in every case.

## Guarded storage

`GuardedStorage` sits between `Outbox` and the flash. After one failed operation it refuses
writes and erases until the outbox is opened again. Without it, a read error during
`Outbox::open()` looks like an empty partition and erases the records, and a slot that
was half written is written again.

## Health

`format_status()` prints states and counters only: no identity, SSID, host, key, address
or payload. `DeviceHealth` prints the board, gateway and MQTT client ID. `record_stalled=1` means that
the broker keeps refusing the oldest record; it is kept and holds back the later ones.

## Tests

`python -m unittest discover -s tests` runs the merged components with a simulated radio,
clock, flash and broker, including a power cut at every flash and store change of a busy
run. Nothing here has run on a board.
