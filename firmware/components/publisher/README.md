# MQTT over TLS publisher

Sends pending `kumi::Outbox` records to the broker as observation-v1, one at a
time, and marks each one only after the broker accepts it.

Topic: `care/observation/v1/home/{homeId}/gateway/{gatewayId}/device/{deviceId}`.
QoS 1, never retained, MQTT 5.

## Parts

- `Publisher` (`publisher.hpp`): the state machine. No heap, no locks, no logging,
  no ESP-IDF. Host-tested against a fake broker.
- `EspMqttTransport` (`esp_mqtt_transport.hpp`): the esp-mqtt adapter. Host-tested
  against a fake esp-mqtt and compiled for both boards.

## Use

Allocate everything statically. Call `transport.begin()` once, then call
`publisher.tick(connectivity.wifi_ready())` from the task that owns the `Outbox`.
Strings in `BrokerConfig` are borrowed and must outlive both objects.
`tick(false)` closes the connection and keeps every pending record.

## Rules

- Only PUBACK reasons `0x00` and `0x10` are success. Any other value, defined or not,
  is a rejection and the record stays `Pending`.
  `0x10` (no matching subscribers) counts as accepted: the broker has the message,
  which does not mean that any backend received it.
- Only invalid local configuration stops the publisher (`ConfigInvalid`).
  Authentication and ACL rejections stay visible in `health()` and are retried
  every `backoff_max_ms`.
- Backoff resets only after an accepted PUBACK has been stored, not on connect.
- A retry reads the stored bytes from flash again, so ID, payload and topic do not
  change. Duplicates are possible; the backend must deduplicate by `observationId`.
- The queue is strict FIFO. A record that always fails is never dropped and holds
  back later records. `record_stalled` and `record_sequence` report it.
- Exactly one trust source is required, a CA PEM or the certificate bundle.
  Hostname verification cannot be turned off.
- `health()` holds no host, identity, credential, topic or payload.

## Broker ACL

Each board has its own broker account, which may write only its own exact topic.
`deploy/mosquitto/acl` holds these rules, and `deploy/mosquitto/README.md` explains how
to add an account. The home, gateway and device ID in the board settings must match the
rule, or the broker refuses the message.

The broker uses the account name as client ID. Two boards with the same account push
each other out, which shows up as `session_taken_over`.

## esp-mqtt

ESP-IDF 6 does not include esp-mqtt, so `idf_component.yml` pins the managed
component `espressif/mqtt` 1.2.0. `Kconfig` selects MQTT 5, which is off by
default. Recheck these points in the source before changing the version:

- `MQTT_EVENT_PUBLISHED` is raised for every PUBACK, even a rejection. The adapter
  forwards `reason_code`; `-1` (unparsed) becomes a failure.
- `reason_code` is left over from earlier packets on a plain connection loss.
- A failed certificate or hostname check is recognised by the mbedTLS error code.
  `esp_tls_cert_verify_flags` stays 0 when the handshake fails.
- `esp_mqtt_client_enqueue()` takes no API lock. `publish()` and `stop()` can block
  for the network timeout, so the owner task never calls them.
- Unacknowledged messages are resent after 1 s by default, and are requeued after a
  reconnect. The adapter disables both and uses a new client per attempt.
- `destroy()` does not stop a client whose task has not run yet. The worker waits.

An enqueued message leaves when the esp-mqtt task finishes its current read poll,
up to 1 s by default. `CONFIG_MQTT_POLL_READ_TIMEOUT_MS` changes that.

mbedTLS ignores certificate dates unless `CONFIG_MBEDTLS_HAVE_TIME_DATE` is set.
If the application enables it, wait for a synchronized clock before `tick(true)`.

## Tests

`python -m unittest discover -s tests` runs the host tests. No network, broker,
device or credentials are needed. Real TLS, broker and board behaviour has not
been tested.
