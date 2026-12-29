# Kumi Edge agent guide

## Start here, including cloud workers

Read the [roadmap](docs/ROADMAP.md), [decisions](docs/DECISIONS.md), [claim protocol](docs/DEVELOPMENT.md) and [checks](docs/TESTING.md). The [queue](https://github.com/kumicare/kumi-edge/issues?q=is%3Aopen+label%3Astate%3Aready+label%3Acloud) is authoritative. No sibling checkout or private workspace is needed. Historical [project context](docs/PROJECT_CONTEXT.md), [architecture](docs/ARCHITECTURE.md), [acceptance](docs/ACCEPTANCE.md) and [backend notes](docs/SPRING_BOOT_HANDOFF.md) are evidence, not authorization to deploy.

Claim exactly one ready cloud issue before edits. Wait for your own confirmed session and branch. Stop on conflict. Push small Conventional Commits (e.g. feat: add reconnect backoff), open a draft PR and checkpoint progress in the issue. Human merge only. Never flash, access live services, provision secrets, send messages or modify sibling repos from a cloud task.

Phase 0 is live: ESP32 and ESP32-S3 on Wi-Fi, authenticated MQTT to Hostinger kumi-center and private LINE receipt, with `firmware/edge_receiver`. The current phase is 1A, an experiment with a door camera on a separate ESP32-S3 board. Do not change `edge_receiver` for it. A build or a synthetic test does not validate a board. Use bounded C++ components, explicit ownership, RAII, injected hardware adapters and nonblocking callbacks. Follow .clang-format. Never assume PSRAM on the door receivers. The camera app requires it and must fail cleanly without it. Keep synthetic tests independent of devices.

## Implementation and secrets

Preserve `legacy/python-bridge/decrypt_xiaomi.py` as the validated protocol reference; never replace measured facts with
claims that untested hardware or production transport works. Use small, locally verifiable changes,
Python explicit interfaces, environment configuration, bounded queues and logs without credentials
or raw advertisements. Never commit bindkeys, Xiaomi tokens, passwords, private keys or family data.

## Architecture and safety

The deployed backend is a Spring Boot modular monolith. Database migrations belong to ../kumi-center/sql;
existing Hermes/LINE integration belongs to ../kumi-tools. Sensor -> MQTT -> deterministic backend
rules -> LINE. No direct bridge-to-LINE, no Hermes/LLM final safety decisions. This is auxiliary
care, never a replacement for human care or emergency response. Missing events do not imply safety.
Do not introduce Kafka, Kubernetes or microservices. Event contract
must survive replacement of Python with ESP32-S3 / ESP-IDF.

Camera work is limited to the Phase 1A experiment. This repository takes and uploads photos, see the
[upload contract](contracts/photo-upload/README.md). Recognition runs on the server and belongs to ../kumi-center. Its
result is only recorded. It must not create, change or suppress a notification. Never commit real photos, names,
member codes or household details, and never send photos to an external AI service. Cloud tasks use generated images.

## Reliability and validation

The bridge uses a bounded durable outbox. Keep eventId/payload stable on retries; never delete
pending state to make acceptance pass. Never count synthetic events as physical CLOSED validation.
Test artifacts/credentials stay in ignored .local/. After transport changes, run:

```sh
bash scripts/check.sh
```

## File organization

Early scanner tools live in legacy/python-bridge/tools/ble/. The local-only third-party extractor is
tools/xiaomi-token-extractor/ (ignored). Update the existing guides rather than creating duplicate roadmaps.

## Peer review

Read [docs/REVIEW.md](docs/REVIEW.md) before claiming a review. Review ownership is distinct from implementation. Do not edit the reviewed branch.
