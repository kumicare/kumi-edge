# One board at a time (#12)

Goal: each board alone reports an opening and a closing from the room to your phone. Only a person does this. Agents
never flash, use credentials or touch the live services. You do not need to have flashed a board before.

This has not been done yet. The results go into the table at the end.

This is auxiliary care equipment. Keep the Mi Home app and your usual way of checking during all tests.

**Stop and ask the maintainer** if a tool prints `STOPPED`, if a message arrives that you did not cause, or if you see a
password or key on the screen. Do not look for a way around it.

## 1. Before you start

All of this must be true:

- [ ] The maintainer confirmed that the new kumi-center, its database change and the
      [broker setup](../../deploy/mosquitto/README.md) are installed: `gateway_account.py check` passed, and
      kumi-center is connected as `kumi-center-main-v2` and accepts `gateway-a` and `gateway-b`.
- [ ] You have the board passwords and the CA file from that guide.
- [ ] The old Mac bridge is off. This prints nothing: `pgrep -fl mqtt_bridge.py`
- [ ] Nobody else uses the door during a run, and pets are safe.

Open a terminal in the repository folder. Run all commands there. `PORT` is the name of the USB port. To find it, run
`ls /dev/cu.*` once without the board and once with it. The new line is the port.

Board A is the ESP32 (`esp32`, `gateway-a`). Board B is the ESP32-S3 (`esp32s3`, `gateway-b`). Do everything with
board A first, while board B has no power. Then swap them.

## 2. Build, back up and flash

Skip this step if the board already runs this build of `edge_receiver` and you have its first backup.

```sh
pio run -d firmware/edge_receiver -e esp32
python3 tests/integration/check_build.py esp32 firmware/edge_receiver/.pio/build/esp32
```

Then follow [Back up and flash one board](../../tools/flash/README.md#back-up-and-flash-one-board). The
build folder is `firmware/edge_receiver/.pio/build/esp32`. Do the backups of both boards before the first flash, and
keep them. Afterwards unplug the board and plug it in again.

## 3. Send the settings

Fill in the settings file as in [Board settings installer](../../tools/provision/README.md). Use exactly these values:

```text
MODE=lab_network
HOME_ID=main
DEVICE_ID=front-door
MQTT_PORT=8883
BOARD_A_GATEWAY_ID=gateway-a
BOARD_A_MQTT_USERNAME=gateway-a
BOARD_B_GATEWAY_ID=gateway-b
BOARD_B_MQTT_USERNAME=gateway-b
```

```sh
python tools/provision/provision.py --board A --dry-run
python tools/provision/provision.py --board A --port PORT
```

If the board ran in `capture_only` before, it may hold up to 16 old door events. It sends them now, so messages about old
changes can arrive on the phone. That is expected. Wait for `pending=0/16` in step 4 and for these messages before you
warm up, and do not write them down.

## 4. Do one run

Use `single-A` for board A and `single-B` for board B. If you repeat a run, take a new folder name, for example
`single-A-2`. Never mix two runs in one folder.

**Folder and log.** Leave this terminal open during the whole run. Do not let the Mac sleep.

```sh
mkdir -p .local/acceptance
mkdir -m 700 .local/acceptance/single-A
TZ=Asia/Taipei pio device monitor -p PORT -b 115200 -f time -f log2file -d .local/acceptance/single-A
```

Wait until a `PIPELINE` line shows all of these: `capture=running`, `pending=0/16`, `wifi=1`, `clock=1` and
`mqtt=connected`. If that takes more than 5 minutes, stop and look at
[Read the log](../../firmware/edge_receiver/README.md#read-the-log).

**Warm up.** Open and close the door once. Two messages should arrive on the phone. Then leave the door closed for
3 minutes. This does not belong to the run. Do not write it down.

**Door.** In a second terminal:

```sh
while read -r state; do echo "$(TZ=Asia/Taipei date '+%F %T'),$state" >> .local/acceptance/single-A/door.csv; done
```

Type `OPEN`, then press Enter at the moment when you open the door. Wait 15 seconds. Type `CLOSED` and press Enter when
you close it. The first word is always `OPEN`, the last one `CLOSED`. Press Ctrl+D to finish. Leave the door closed
until the run is over.

**Phone.** Watch the private chat with the Bot for 6 more minutes. Then write down every message of the run:

```sh
nano .local/acceptance/single-A/phone.csv
```

Use the time inside the message, for example `2030/01/02 20:00:01,OPEN`. The last line is the current time and `END`.
[All cases](../../tools/acceptance/README.md#files) are in the tool's guide.

**Log.** If the last `PIPELINE` line shows `pending=0/16`, press Ctrl+C in the first terminal. Otherwise wait, and
write a later `END` time.

**Database.** Only the maintainer has access.

1. Copy the text of `tools/acceptance/export.sql` into the SQL editor of the Supabase dashboard.
2. Change the two times. The first is one minute before the first line of `door.csv`. The second is the time in the
   `END` line.
3. Run it and download the result as CSV. The button may be called Export. Do not copy the text from the screen,
   where it can be cut off.
4. Save it as `.local/acceptance/single-A/export.csv`.

The query only reads. Run nothing else there.

## 5. Get the result

```sh
python3 tools/acceptance/report.py single-A .local/acceptance/single-A
```

- **PASSED:** copy the counts into the table below.
- **NOT PASSED:** keep all files. Do not repeat the run to get a better result. Send the output to the maintainer.
- **INCOMPLETE:** read the `Problem:` lines. If only a file was wrong or too short, correct that file. Otherwise do
  a new run in a new folder.

## 6. Watch the sensor

[The contract](../../contracts/observations/README.md#repeat-advertisements-versus-fast-transitions) needs two
numbers from the real sensor. Start the monitor again in a new folder, for example `.local/acceptance/idle-A`. Open and
close the door once, then leave it alone for 30 minutes. In the `PIPELINE` lines, note:

- how many seconds after closing `stored` goes up for the last time
- if `stored` goes up again later, while nobody touches the door

## 7. The other board

Unplug board A. Repeat steps 2 to 6 with board B: `esp32s3`, `--board B` and `single-B`. Then open and close the door
once more and confirm that Mi Home still shows both changes.

## Results

Write only counts here. No times, names, addresses, IDs, screenshots or raw files.

| | Board A | Board B |
| --- | --- | --- |
| Date of the run | | |
| Commit of the firmware | | |
| `Firmware build` | | |
| Result | | |
| Changes logged / in kumi-center / on the phone | | |
| Longest time from the door to LINE | | |
| Records late / lost on the board / restarts | | |
| Seconds until the sensor stops repeating | | |
| Does the sensor send while idle? | | |
| Mi Home still works | | |
| Not tested | | |
