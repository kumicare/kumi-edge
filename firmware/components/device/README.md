# Per-board provisioning and health

Host-testable C++17 module for injectable board identity, TLS/sensor-key
configuration, watchdog heartbeats, and separated health.

- Load per-board `board_id`, `gateway_id`, MQTT client ID, target and role from
  caller-owned views. Do not compile private defaults.
- TLS requires a PEM CA or `use_certificate_bundle`. MQTT defaults to port 8883.
  Port 1883 is rejected unless `allow_insecure_mqtt_port` is set for tests.
- TLS CA/client material, MQTT password, Wi-Fi password and the 16-byte sensor
  bindkey stay in wiping secret buffers with a trailing NUL for PEM consumers.
  Redacted summaries print `present`/`redacted` rather than host, SSID, username
  or secret values. Heartbeats never include those values.
- Place `DeviceConfig` in static storage or heap allocated at boot. It is too
  large for the default `app_main` stack. Never assume PSRAM.
- Scanner health, sensor freshness and connectivity are independent. A stalled
  scan is not the same as a stale sensor, and going offline does not invent
  sensor safety. `sensor=stale` never means the door is safe or the node is
  offline. Default `sensor_stale_ms` is provisional pending Phase 1 cadence
  measurements.
- `DeviceHealth` is single-owner. Call `tick()`, `note_*` and scanner start/stop
  from one task. BLE callbacks must only post work to that task. Ages saturate
  if a timestamp is newer than `now`. Restarting the scanner begins a new stall
  window; a pause longer than `scan_stall_ms` is not treated as an immediate stall.
- Watchdog policy: `tick()` feeds only while the scanner is not `stalled`. A
  stalled scanner therefore stops feeds and lets the task watchdog recover.
  Sensor staleness and connectivity loss do not stop feeds. Arm and feed the
  ESP adapter from the same task. A failed `arm()` reports `watchdog=disarmed`.
  Duplicate MQTT client IDs are rejected inside one process; cross-board
  uniqueness still needs provisioning or broker checks. A non-8883 port is
  marked `insecure_port=true` in the redacted summary and heartbeat.
- Hardware checklist after a forced scan stall: confirm the reboot reason is
  the task watchdog, not a silent healthy heartbeat.

Host tests: `python -m unittest discover -s tests`. No device, network or live
credentials are required.
