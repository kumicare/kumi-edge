# Board settings installer

Sends the settings of one board to it over USB, in the format of
[the settings component](../../firmware/components/settings/README.md). The
settings come from an ignored local file and the PEM files it names, never from
arguments or the environment. The command prints field names and status, no values.

## Use

Copy `board-config.example.env` to `.local/phase0/board-config.env`, run
`chmod 600` on the copy and on the PEM files, and fill in the copy. Then:

```sh
python -m pip install pyserial==3.5
python tools/provision/provision.py --board A --dry-run
python tools/provision/provision.py --board A --port /dev/cu.usbserial-XXXX
```

`--dry-run` checks everything and opens no port. The second form shows the board,
its target and the mode, and asks for the board letter before it opens the port.
Close every serial monitor first. `--config PATH` selects another settings file.

| Exit code | Meaning |
| --- | --- |
| 0 | The board stored the settings, or the dry run found no problem |
| 1 | Nothing was sent, or the board refused and keeps its old settings |
| 2 | Wrong arguments |
| 3 | Sent, but not confirmed. The board has its complete old or complete new settings. Run the command again |

## Settings file

One `KEY=value` per line, taken literally. It is not a shell script: `$` and `\`
have no meaning. One pair of quotes around the whole value is removed. Empty means
not set. Unknown and repeated keys are errors, reported by line number.

| Key | Value |
| --- | --- |
| `BOARD_ID`, `GATEWAY_ID`, `MQTT_CLIENT_ID` | must differ between the boards |
| `HOME_ID`, `DEVICE_ID` | the home, and the sensor both boards listen to |
| `TARGET` | `esp32` or `esp32s3` |
| `MODE` | `capture_only` or `lab_network` |
| `WIFI_SSID`, `WIFI_PASSWORD` | |
| `MQTT_HOST`, `MQTT_PORT` | port 8883 only |
| `MQTT_USERNAME`, `MQTT_PASSWORD` | |
| `TRUST_SOURCE` | `ca_pem` or `certificate_bundle` |
| `CA_PEM_FILE` | needed with `ca_pem`, not allowed with `certificate_bundle` |
| `CLIENT_CERT_PEM_FILE`, `CLIENT_KEY_PEM_FILE` | optional, both or neither |
| `SENSOR_BINDKEY` | 32 hexadecimal digits |

Each key is set either once for both boards, or per board with `BOARD_A_` or
`BOARD_B_` in front, for example `BOARD_A_GATEWAY_ID`. Every field is required in
both modes. PEM paths are absolute or relative to the settings file.

The settings file and the PEM files are refused if they belong to another user, if
group or others have any access, or if Git tracks them. The Git check runs before
and after opening, and a file replaced in between is refused. macOS access control lists
are not checked.

## Protocol for the main app (#11)

The board answers with lines of ASCII text on the port it reads from. Other output
may appear between them. The command ignores every other line.

| Line | When |
| --- | --- |
| `kumi-prov ready version=1 target=esp32` | every second while the app accepts settings |
| `kumi-prov result crc=0a1b2c3d profile=ok store=ok` | after `save_profile()`; the text after `crc` is `format_report()` |
| `kumi-prov result crc=0a1b2c3d refused=outbox_pending` | instead of saving, while the outbox holds records |
| `kumi-prov result crc=0a1b2c3d refused=outbox_unknown` | instead of saving, when the outbox cannot be read |
| `kumi-prov error bad_checksum` | for each `RequestEvent` except `None` and `Ready`; the text is `to_string(event)` |

`crc` is the CRC-32 field of the request being answered: bytes 7 to 10 of the image
as eight lowercase hexadecimal digits. Copy it before `save_profile()`, which wipes
the buffer. The command ignores a result with another `crc`, because a USB adapter
can deliver the answer to an earlier request late. An `error` line has no `crc`, as
no complete request was read, so the command treats the outcome as not confirmed.

Rules:

1. `version` is `kImageVersion` and `target` is `to_string(BoardTarget)` of the
   running chip. The command sends nothing to a board that announces another one.
2. Start each line with a line break and write it in one call, so that a half
   printed log line cannot hide it.
3. Announce only after `RequestParser::kIdleTimeoutMs` without input. Otherwise the
   command could send while the parser is still inside an interrupted request.
4. Read raw bytes with `uart_read_bytes()`, not through stdin, which can convert
   line endings. Give the UART driver a receive buffer and keep reading during a
   request. The largest one is 6894 bytes, sent without pauses at 115200 baud.
5. Write the lines to the UART that is read, not with `printf()`. On the ESP32-S3
   the secondary console copies `printf()` to the USB-Serial-JTAG port, where the
   command would see the announcement but nobody would read the request.
6. After `profile=ok` or `profile=store_failed`, wait until the line has left the
   UART, then restart. After `store_failed` the store may already name the new
   profile, so only a restart shows which one is active. After any other result
   call `reset()` on the parser and keep announcing.
7. Never print received bytes. Write `crc` only in the result line: it depends on
   the secrets.

The command waits 20 s for the announcement and 15 s for the result. It sends the
request once and does not repeat it. `firmware/edge_receiver` accepts settings at any
time, also on a board that already has some.

`tests/provision/board_app.cpp` implements this loop on the host.

## DTR, RTS and restarts

On boards with the usual auto-reset circuit the chip is held in reset while RTS is
asserted and DTR is not. pyserial 3.5 writes DTR before RTS when it opens a port
(`serial/serialposix.py:335-338`). Setting both to false before `open()`, a common
recipe, therefore passes through the reset state. This command opens with both
asserted, which is neutral, and then releases RTS before DTR.

The operating system or the USB bridge can still restart the board. That is
harmless: the command waits for an announcement made after opening, and nothing is
sent before it.

## Limits

- Python cannot reliably wipe secrets from memory.
- Nothing encrypts the settings on the USB cable or in the flash of the board.
- Tests use the real parser and loader on the host, a fake port and a
  pseudo-terminal. No real board, USB bridge or reset circuit has been tested.
