# Connectivity state machine

This header-only C++17 module tracks Wi-Fi connectivity and clock readiness.
The ESP-IDF adapter and production wiring belong to the integration phase;
the passive BLE probe is unchanged.

- Provide Wi-Fi and clock adapters and a borrowed credential view whose backing
  storage outlives the controller. Do not log credentials in adapters.
- Call `tick()` regularly from one owner task, then read `wifi_ready()` and
  `clock_ready()`. Do not gate BLE scanning on either flag. Callbacks should
  only publish status to the adapter; do not call the controller concurrently.
- Adapter methods must return promptly. `WifiAdapter::begin` must represent
  its new attempt as connecting, online, or terminally failed; it must not
  report an old attempt's status. Report online only after an IP is usable.
  `cancel` cancels or disconnects Wi-Fi without touching BLE.
- The clock adapter supplies a monotonic millisecond counter independent of wall
  time. `begin_sync` starts a fresh attempt; only a valid current result can
  report ready. Discard callbacks from cancelled attempts and withdraw ready
  if clock validity is lost. Adapters own their underlying driver resources
  and handle their shutdown.
- The Wi-Fi and clock retry schedules have independent, capped exponential
  backoffs. A link loss invalidates clock readiness; an NTP failure does not
  disconnect Wi-Fi. No wall-clock readiness is persisted on restart.

Host tests: `python -m unittest discover -s tests -v`. No device, network or
live time source is needed for the connectivity tests.
