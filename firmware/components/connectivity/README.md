# Connectivity state machine

This header-only C++17 module tracks Wi-Fi connectivity and clock readiness.
The ESP-IDF adapter and production wiring belong to the integration phase;
the passive BLE probe is unchanged.

- Provide Wi-Fi and clock adapters and a borrowed credential view whose backing
  storage outlives the controller. Do not log credentials in adapters.
- Call `tick()` regularly from one owner task, then read `wifi_ready()` and
  `clock_ready()`. Do not gate BLE scanning on either flag. Callbacks should
  only publish status to the adapter; do not call the controller concurrently.
- Adapter methods must return promptly. The base adapter assigns an attempt ID
  before each `start` / `start_sync`. Bind this ID to the actual asynchronous
  request; return that same ID in coherent status snapshots, never relabel a
  leftover callback as current. Zero means no attempt. The adapter outlives its
  requests and must quiesce them before destruction. A controller restart
  reusing the adapter gets a new generation. The controller rejects mismatched
  IDs, including sticky status after cancel. Both cancel operations must be
  idempotent; cancel Wi-Fi without touching BLE.
- Report online only after an IP is usable. Empty SSID is rejected (empty
  password is allowed for open networks). `link_fault()` exposes the last
  connection failure across retries; a new association clears it.
- The clock adapter supplies a monotonic millisecond counter independent of wall
  time. For a successful current sync, publish its immutable completion time
  on that counter and the current Unix wall-clock seconds. Withdraw ready on
  loss of validity. The controller rejects sync completed before the attempt
  or in the future, checks a configurable epoch floor (2025-01-01 UTC by
  default), and expires the sample after a configurable maximum age (one hour
  by default). The floor is a sanity check, not proof of time accuracy. Each
  resync requires a new generation; old wall time alone cannot grant readiness.
- Wi-Fi and clock retry schedules have independent capped exponential backoffs.
  Link loss invalidates clock readiness; NTP failure/expiry does not disconnect
  Wi-Fi. No wall-clock readiness is persisted on restart.

Host tests: `python -m unittest discover -s tests -v`. No device, network or
live time source is needed for these tests.

Self-contained target compile harness (synthetic scenarios, no flash or live
operations):

```sh
pio run -d tests/connectivity/idf_app -e esp32 -e esp32s3
```

Shared CI currently builds the passive probe. Wiring this separate compile
harness into shared CI requires a tooling change outside #5's allowed paths.
