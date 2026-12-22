# Observation record writer

Turns one received MCCGQ02HL frame into one
[observation-v1](../../../contracts/observations/README.md) JSON record with a
stable identity, ready for `Outbox::enqueue()`.

## Parts

- `ObservationWriter` (`observation.hpp`): decodes the frame, assigns identity and
  writes the JSON. No heap, locks, logging, clock or ESP-IDF. Host-tested.
- `EspRandomSource`, `PsaSha256` (`esp_observation.hpp`): ESP-IDF adapters, compiled
  for both boards.
- `record_json.hpp` is internal, so no other component can write
  `"authenticated":true`.

## Use

Allocate the writer and `Record` statically and use them from one owner task.

1. In the BLE callback copy the service data, RSSI, monotonic time and the current
   `ClockSnapshot` into a sample, and set `source`.
2. Start the BLE host, then call `begin()` once with a boot counter that is already
   persisted for this boot.
3. For each sample call `write()`. On `Ok`, pass `observation_id` and
   `payload[0..payload_len)` to the outbox.

To retry a failed enqueue, reuse the same `Record`. Calling `write()` again creates
a different reception.

## Rules

- `write()` decodes the frame itself. Counters and digest are read only after
  `DecodeStatus::Ok`, and every failure leaves the `Record` empty.
- The digest covers the complete service data after the `0xFE95` UUID.
- `sensorExtendedCounter` is read least significant byte first, like the product ID,
  from the 3 bytes that the decoder puts in the nonce. Authentication cannot confirm
  this order. Check it on hardware across a wrap of the 8-bit counter.
- `begin()` works once per object, so a sequence never restarts under another
  `bootId`. A boot counter of 0 is rejected.
- Every authenticated door frame uses one sequence number, also when a later step
  fails, so a lost record shows as a gap. After 4294967295 `write()` returns
  `SequenceExhausted` until the next boot.
- A UUID equal to the `bootId` or to the previous one is refused as `RandomFailed`.
- `observedAt` is the snapshot's UTC plus the monotonic time between its anchor and
  the reception. If the snapshot is unsynced, was taken after the reception, has
  expired, or is outside 2025 to 9999, the record is `UNSYNCED` with a null time.
  `UNKNOWN` is never written.
- `source` has no default. An unstated source is an error.
- RSSI never costs a door event. The contract has no "unknown", so 1 to 20 dBm become
  0 and any other out-of-range value, including BLE's 127 for "not available",
  becomes -127.

## Size

The longest record is 816 bytes (`kMaxRecordLen`), and a `static_assert` keeps that
within `Outbox::kMaxPayloadLen`. A longer record returns `TooLong` and is never cut.

## ESP-IDF 6.1.1

- `esp_fill_random()` is only documented as truly random while Wi-Fi or Bluetooth is
  enabled (`esp_hw_support/include/esp_random.h`), hence step 2 above.
- One-shot `psa_hash_compute()` for SHA-256 keeps its context on the stack
  (`mbedtls/port/psa_driver/esp_sha/psa_crypto_driver_esp_sha.c`). The multi-part PSA
  API allocates from the heap; do not switch to it.

## Tests

`python -m unittest discover -s tests` runs the host tests with synthetic frames. The
records have not been produced on a board or from a real sensor.
