# Phase 0 decisions

- One ESP32 (4 MB) and one ESP32-S3 (8 MB). Share C++ source, compile per target, never require PSRAM. Keep the passive probe available for diagnosis.
- Preserve the current door v1 contract. Per-gateway reception, per-gateway retries and one logical door transition have different identities. Never equate RSSI, local UUID, short counters or a time bucket with sensor identity. The center must accept two reports and create one durable notification. Changes outside edge require separate approvals.
- USB powers the board and exposes local diagnostics. Cloud workers build artifacts only. No unattended remote flashing, live MQTT, LINE calls or production secrets in CI.
- GitHub records assignment before editing. A single remote branch name per issue is the exclusive reservation. Actions serializes manual claim runs. CLI and Actions both use atomic create. Neither stale status nor a missing heartbeat frees the reservation.
- The shared account identifies a maintainer, not an individual agent. Session IDs are coordination metadata, not credentials. Use restricted tokens without admin rights. Never share a personal token in prompts. Human merge is policy, not an identity guarantee.
