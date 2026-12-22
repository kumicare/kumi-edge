# NVS board settings and boot counter

Loads and stores the board profile and the boot counter in the default NVS
partition, namespace `kumi_cfg`. Nothing is compiled in and nothing is logged.

## Parts

- `settings.hpp`: profile check, load, save, boot counter and request parser. No
  heap, no locks, no logging, no ESP-IDF. Host-tested against a fake store.
- `Store` (`settings_store.hpp`): the injected key-value store.
- `EspNvsStore` (`esp_nvs_store.hpp`): the NVS adapter.

## Use

Allocate everything statically. `ImageBuffer` and `Profile` are about 7 KiB each.
Call everything from one task. At boot:

1. `store.begin()`. On failure stay in local diagnostics. Never answer
   `no_free_pages` or `new_version_found` with an erase.
2. `next_boot_counter(store)`, once. Without `ok()` there is no boot number, so do
   not capture observations.
3. `profile.load(store, buffer, target)`. Without `ok()` log `format_report()` and
   wait for provisioning. It names fields and never contains a value.

`Profile` keeps the strings that Wi-Fi and MQTT borrow. Do not load or clear it
while they run.

For provisioning, pass each received byte to `RequestParser::push()` and call
`poll()` regularly. On `Ready` call `save_profile()`, answer with
`format_report()`, call `reset()`, and restart. Never echo the input. There is no
request that reads settings back.

## Profile format

The request and the stored blob have the same bytes. Integers are big-endian.

| Bytes | Content |
| --- | --- |
| 4 | `A5 4B 43 46` |
| 1 | version, 1 |
| 2 | payload length |
| 4 | CRC-32 (zlib) of version, payload length and payload |
| n | fields: tag (1), length (2), value |

| Tag | Field | Value |
| --- | --- | --- |
| 1, 2 | `board_id`, `gateway_id` | 1-32 of `A-Z a-z 0-9 _ -` |
| 3, 4 | `home_id`, `device_id` | 1-100 of the same characters |
| 5 | `target` | 1 = esp32, 2 = esp32s3; must match the running chip |
| 6 | `mode` | 1 = capture_only, 2 = lab_network |
| 7, 8 | `wifi_ssid`, `wifi_password` | 1-32 and 1-64 bytes |
| 9 | `mqtt_host` | 1-128 of `A-Z a-z 0-9 . -` |
| 10 | `mqtt_port` | 2 bytes, 8883 only |
| 11 | `mqtt_client_id` | 1-48 of the ID characters |
| 12, 13 | `mqtt_username`, `mqtt_password` | 1-64 bytes each |
| 14 | `trust_source` | 1 = `ca_pem`, 2 = certificate bundle |
| 15 | `ca_pem` | up to 2048 bytes, only with trust source 1 |
| 16, 17 | `client_cert_pem`, `client_key_pem` | up to 2048 bytes, both or neither |
| 18 | `sensor_bindkey` | 16 bytes, not all zero |

Every field is required in both modes, except where the table says otherwise.
Embedded NUL bytes are rejected outside the binary fields. Unknown or repeated
tags make the image corrupt.

## Interrupted saves

A save writes the unused one of the keys `profile_0` and `profile_1`, reads it
back, switches the entry `active`, and then erases the old key. After a power cut
the next boot loads the complete old or the complete new profile.

The two keys are needed. In ESP-IDF 6.1.1 a power cut during `nvs_set_blob()` on
an existing key can lose the old value as well: if the new data was written but
not yet its index, `nvs_page.cpp:815-826` treats the old chunk in the same page as
a duplicate, because it compares the key but not the chunk index.

The boot counter is stored twice, in `boot_a` and `boot_b`, and read back before
use. NVS drops an entry whose checksum fails, and one lost copy must not restart
the count. Values can be skipped. A new NVS partition starts again at 1; `bootId`
tells those boots apart.

## Space

NVS keeps one 4 KiB page free, so a 24 KiB partition has 630 usable entries of 32
bytes. A save needs room for the old and the new profile at the same time.

| Profile | Image | Stored | Left for other namespaces |
| --- | --- | --- | --- |
| CA and password, all fields at maximum | 2792 bytes | 91 entries | 440 entries |
| Plus client certificate and key | 6894 bytes | 220 entries | 180 entries |

The last column was measured with the ESP-IDF 6.1.1 NVS code on simulated flash:
60 replacements with boot counts in between, other data in single entries. With a
1904-byte blob, about the size of the RF calibration that ESP-IDF stores, 375 and
115 single entries still fit next to it. What Wi-Fi stores was not measured. If a
save does not fit it returns `no_space` and the old profile stays active.

## Limits

- NVS is not encrypted here. Anyone with physical access can read the secrets. A
  replaced profile is overwritten with zeros, but a cut just before that step
  leaves it in flash until the next save.
- `nvs_flash_init()` repairs the partition by itself and can erase damaged pages.
  Check the partition table and the NVS encryption state of an existing board
  before the first start: with a wrong offset or without the key, foreign data
  looks damaged.
- Identity and broker must not change while the outbox holds pending records. The
  application has to check that before it saves.
- `mode` is only stored. The application has to enforce it.

## Tests

`python -m unittest discover -s tests` runs the host tests with synthetic data.
Real flash, real power loss and boards have not been tested.
