# Edge receiver

The main app for the ESP32 and ESP32-S3 boards. It listens to the door sensor over
Bluetooth, stores every door event in flash, and sends the events to the broker when the
network is there. It joins the parts in `firmware/components`.

This is auxiliary care equipment. A missing event does not mean that everything is fine.
The app has run on the host and in an emulator without radio. It has **not** yet been
tested on a real board.

## Build

Run this in the repository folder. Use `esp32s3` instead of `esp32` for the S3 board.

```sh
pio run -d firmware/edge_receiver -e esp32
python3 tests/integration/check_build.py esp32 firmware/edge_receiver/.pio/build/esp32
```

The second command checks the size, the partitions and the security options. It also
checks that no password, key or address is inside the app, except the public time server.

If you build one board, then the other, and then the first one again, the build can stop
with `undefined symbol`. Clean that board and build again:

```sh
pio run -d firmware/edge_receiver -e esp32 -t clean
```

Do not use `pio run -t upload` or `-t erase`. They do not check what is saved on the
board. Only a person writes a board, after a backup and with the project's flash tool.

## Settings

The app contains no settings and no broker address. A person sends them over USB with the
settings installer. Each board has its own settings.

Use the USB port that belongs to the **UART**. Some S3 boards have a second port marked
`USB`. The app does not listen there.

| Mode | What the board does |
| --- | --- |
| no settings | Waits for settings. Bluetooth and Wi-Fi stay off |
| `capture_only` | Listens and stores up to 16 events. Wi-Fi and MQTT never start |
| `lab_network` | Listens, stores and sends |

### When can I send settings?

At any time. There is no button and no special mode. The board writes this line every
second while it is ready:

```text
kumi-prov ready version=1 target=esp32
```

Why it works this way:

- Opening the serial port can restart a board. A special mode would be lost by that.
- The board keeps listening to the sensor meanwhile, so waiting costs no events.
- Noise on the cable cannot change settings. A request needs a fixed start, the right
  length, a matching checksum and valid fields for this board. Anything else is dropped.

Anyone who can connect a USB cable can therefore change the settings. That person could
also replace the whole firmware, so a button would not protect more.

### What happens then?

1. The board waits one second and stores the events it has already heard.
2. It checks the settings. If they are wrong, it says which fields and changes nothing.
3. It checks the stored events. See the next section.
4. It stops listening, saves the settings, answers and restarts. Events during the
   restart, a few seconds, are missed.

If saving fails, it also restarts and uses whichever complete settings are stored.
If the transfer was damaged, send the settings again.

### Why were my settings refused?

Stored events belong to one route: broker address and port, home, gateway and device.
With another route they would go to the wrong place. So the board keeps its old settings:

| Answer | Meaning | What to do |
| --- | --- | --- |
| `refused=outbox_pending` | Unsent events belong to another route | Let the board send them with the old settings, then try again |
| `refused=outbox_unknown` | The event storage cannot be read | Wait a minute and try again. If it stays, ask for help |

A new Wi-Fi name, a new password or a change from `capture_only` to `lab_network` is
accepted, because the route stays the same. There is no command that deletes events.

### What if the board keeps crashing?

After a crash, a watchdog reset or a drop of the supply voltage, the board first waits 30
seconds with Bluetooth and Wi-Fi off. It then starts normally. So even a board that crashes
when the radio starts can get new settings:

```text
SAFE_START reason=panic radio_starts_in_s=30
```

- Send the settings while the board waits. The same rules apply as above.
- If data is still arriving after 30 seconds, it waits longer, up to 60 seconds.
- Events during the wait are missed.
- The wait writes nothing to flash. Each start after it saves the boot counter once, so a
  board that crashes all day writes at most every 30 seconds.
- `reason` is `panic`, `watchdog`, `brownout` (the supply voltage dropped) or `other`.
- If this line comes back again and again, disconnect the board and ask for help.

## Time server

Events are sent only after the board knows the time. In `lab_network` it asks the public
time server `pool.ntp.org`. That server learns the internet address of the board's network,
and nothing about the sensor or the family. In `capture_only` it is never contacted.

The name is a build setting. A field in the settings may come later. To use another server:

```sh
KUMI_SNTP_SERVER=your.time.server pio run -d firmware/edge_receiver -e esp32
```

An empty or invalid name stops the build. The `BOOT` line shows only `time_server=default`
or `time_server=custom`. `check_build.py` accepts only the default name, so it reports a
build with another one. That is intended: such a build is for one network.

## Read the log

Open the UART port with 115200 baud. The log never contains secrets, Bluetooth addresses,
raw sensor data or the bytes that were received over USB.

| Line | When | Look at |
| --- | --- | --- |
| `BOOT` | each start | `reset_code`, `time_server` |
| `ERROR outbox` | every 5 s | the event storage holds unknown data, see below |
| `SAFE_START` | start after a crash | `reason`, see above |
| `SETTINGS` | start without valid settings | which fields are missing |
| `PIPELINE` | every 5 s | `capture`, `pending`, `lost_full`, `auth_failed` |
| `HEARTBEAT` | every 5 s | `scanner`, `sensor`, `connectivity`, `restart` |
| `MEMORY` | every 5 s | `heap_min`, `heap_largest`, `longest_tick_ms` |
| `SCAN` | every 5 s | `advertisements` goes up, `dropped` stays 0 |
| `STACK_LEFT` | once a minute | unused stack of each task in bytes |

`PIPELINE` and `HEARTBEAT` contain the IDs from your settings. Do not post them publicly.

## Saved data

| Partition | Start | Size | Content |
| --- | --- | --- | --- |
| `nvs` | `0x9000` | 24 KiB | Settings, boot counter, and data of older firmware |
| `phy_init` | `0xF000` | 4 KiB | Radio data |
| `factory` | `0x10000` | 2 MiB | The app |
| `kumi_outbox` | `0x210000` | 128 KiB | Events that are not sent yet |

- Do not move or resize `nvs` or `kumi_outbox`. That loses what is saved there.
- The app never erases `nvs`. If it cannot be opened, the app reports that and does not
  record. Many examples erase it and try again. This app must not.
- A board without settings writes only two things: the boot counter in `nvs`, which makes
  each start distinguishable, and an empty header in `kumi_outbox`, which shows that no
  events are waiting.
- `kumi_outbox` can hold data that this app does not know, for example from an old test
  version. The app keeps it, because it may be events that were never sent. Until a person
  has looked at it, no new events are stored and no new settings are accepted.
- There is no update over the air, and no external RAM is used.

## Tests

```sh
python -m unittest discover -s tests -k integration
```

This needs no board. It builds the app logic for the host and simulates Bluetooth, Wi-Fi
and the broker. Set `KUMI_PROVISION_TOOL` to a copy of the settings installer to test both
together. Without an installer that one test is skipped.
