# Phase 0 testing

## Cloud and clean clone

Use Linux or macOS with Git, Python 3.12, Bash, clang++ and internet for dependencies. From a new checkout:

```sh
python3.12 -m venv .venv
source .venv/bin/activate
python -m pip install platformio==6.2.0 -r legacy/python-bridge/requirements.txt -r tests/requirements.txt
bash scripts/check.sh
pio run -d firmware/ble_probe -e esp32 -e esp32s3
```

The offline suite covers native AD parsing, legacy bridge, comparison logic, coordination and the v1 schema. CI also checks formatting, Clang analysis of the host parser, Gitleaks, ownership and the two 1 MiB probe application partitions. Add each new module's tests to discovery and its build checks before release. New modules can add self-contained tests under their assigned paths. Request a separate tooling issue for shared changes. CI requires no sibling repo, device or family credentials.

## Local physical gate for the maintainer

1. Confirm #10 readiness, existing firmware backups, approved local provisioning and independent fallback. No real credentials in source, artifacts, issues or logs. Confirm correct target before flashing. Stop the Mac publisher. Keep household members and pets safe.
2. Power each board separately. With the assigned sensor, verify OPEN and CLOSED over room Wi-Fi, authenticated MQTT TLS to Hostinger, kumi-center commit and the intended private LINE Bot conversation. Both boards must work independently.
3. Power both boards in the room. Proposed minimum: manually log ten open/close cycles at least five seconds per state. Compare sensor transitions with observations per board, deduplicated DB events, LINE API acceptance and actual phone receipts. Require 20 distinct expected changes, 20 matching notifications, zero extras or gaps. Record late arrivals and receiver-specific misses. No raw evidence on GitHub.
4. Separately test one receiver offline, reconnect and delayed replay. Require no false current alert from an older event. Report unknown coverage if both receivers fail. Stop on unintended pushes or unexpected duplicates. Disable test publishers before re-enabling the original path.
5. Record sanitized counts, build SHA, tests skipped and human confirmation in #13. A CI pass, synthetic fixture, matching frame pair, PUBACK or API 200 alone cannot close this gate. One passing sample does not guarantee future delivery.

## Component builds

Run `bash scripts/build_ci.sh esp32` and `bash scripts/build_ci.sh esp32s3`. Each component must supply a tests/NAME/idf_app PlatformIO build with the same two target names. The header-only connectivity module uses tests/ci_connectivity until it has its own harness. These are compile checks, not on-device tests. See [review policy](REVIEW.md).

The connectivity harness in tests/ci_connectivity is conditional on
firmware/components/connectivity from #15. On #20 alone the firmware matrix
builds the probe only. Verify both harness builds on the combined revision
before treating connectivity as compiled.
