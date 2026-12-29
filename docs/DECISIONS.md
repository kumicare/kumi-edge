# Phase 0 decisions

- One ESP32 (4 MB) and one ESP32-S3 (8 MB). Share C++ source, compile per target, never require PSRAM. Keep the passive probe available for diagnosis.
- Preserve the current door v1 contract. Per-gateway reception, per-gateway retries and one logical door transition have different identities. Never equate RSSI, local UUID, short counters or a time bucket with sensor identity. The center must accept two reports and create one durable notification. Changes outside edge require separate approvals.
- USB powers the board and exposes local diagnostics. Cloud workers build artifacts only. No unattended remote flashing, live MQTT, LINE calls or production secrets in CI.
- GitHub records assignment before editing. A single remote branch name per issue is the exclusive reservation. Actions serializes manual claim runs. CLI and Actions both use atomic create. Neither stale status nor a missing heartbeat frees the reservation.
- The shared account identifies a maintainer, not an individual agent. Session IDs are coordination metadata, not credentials. Use restricted tokens without admin rights. Never share a personal token in prompts. Human merge is policy, not an identity guarantee.

# Phase 1A decisions

- Phase 1A is an experiment. Recognition results are recorded only and never reach the notification rules. An unknown person, a missing photo or a failed upload changes nothing in the Phase 0 path.
- The camera is a third, separate board. It hears the BLE door sensor itself and reuses the existing receiver and decoder components. No change to kumi-center or the MQTT contract is needed to trigger a photo. The cost is that this board also stores the sensor key, and it can miss an opening like any single receiver. A missed opening counts as a failure in the result.
- Photos go over HTTPS, not MQTT. The broker has small message limits and carries the live door path, which must not compete with images. Each camera has its own token.
- Door-to-recognition time uses the age of the event from the monotonic clock of the camera, not a difference of two wall clocks. The boards accept up to 15 seconds of clock error, and the limit under test is 6 seconds.
- The camera driver needs PSRAM, so only the camera app may require it. The door receivers still must not.
- The maker's documents name two image sensors for this board, OV3660 and GC2145. The firmware supports both and reports which one it found in its local diagnostics. GC2145 has no JPEG output, so the board must encode the image itself, which costs time.
- The camera keeps photos in RAM only. The server stores them for labelling until the decision of the phase on 2027-01-10. Real photos never enter GitHub.
- Photos of visitors are deleted during labelling, with their face crops and features. The server remembers only the IDs of deleted photos and refuses them, so that a late retry cannot bring one back.
- After that decision the photo intake stops, and all photos and everything made from them are deleted: face crops, thumbnails, facial features, and copies in backups, logs, temporary folders and on other computers. A later date needs the explicit agreement of the owner. The deletion is tracked in kumi-center.
