# Per-board provisioning and health

Host-testable C++17 module for injectable board identity, TLS/sensor-key
configuration, watchdog heartbeats, and separated health.

- Load per-board `board_id`, `gateway_id`, MQTT client ID, target and role from
  caller-owned views. Do not compile private defaults.
- TLS CA/client material, MQTT password, Wi-Fi password and the 16-byte sensor
  bindkey stay in wiping secret buffers. Redacted summaries, heartbeats and
  health payloads never include those values.
- Scanner health, sensor freshness and connectivity are independent. A stalled
  scan is not the same as a stale sensor, and going offline does not invent
  sensor safety.
- `tick()` feeds the injected watchdog. Integration owns NVS, Wi-Fi and MQTT.

Host tests: `python -m unittest discover -s tests`. No device, network or live
credentials are required.
