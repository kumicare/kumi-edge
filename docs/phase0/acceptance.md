# Both boards, from the room to the phone (#13)

Goal: 10 open and close cycles give 20 door changes and exactly 20 matching messages on the phone. Only a person does
this. [#12](single-board.md) must be finished for both boards.

This has not been done yet. The results go into the table at the end.

**Stop and ask the maintainer** if a message arrives twice, if one arrives that you did not cause, or if a test
record causes a message.

## 1. Before you start

- [ ] Both boards have the firmware and settings from #12, with `MODE=lab_network`.
- [ ] Both boards are at their final places in the room and connected to the Mac by USB for the logs.
- [ ] The old Mac bridge is off. This prints nothing: `pgrep -fl mqtt_bridge.py`

`PORT_A` and `PORT_B` are the USB ports of the two boards.

## 2. The run

It is the same as [Do one run](single-board.md#4-do-one-run), with these differences:

- Use the folder `.local/acceptance/both`.
- Start two logs in two terminals. Start the second one a few seconds later, so that the files get different names.

  ```sh
  mkdir -m 700 .local/acceptance/both
  TZ=Asia/Taipei pio device monitor -p PORT_A -b 115200 -f time -f log2file -d .local/acceptance/both
  TZ=Asia/Taipei pio device monitor -p PORT_B -b 115200 -f time -f log2file -d .local/acceptance/both
  ```

- Wait until both boards are ready, then warm up.
- Do exactly 10 cycles, so `door.csv` has 20 lines. Wait 15 seconds after every change.

  ```sh
  while read -r state; do echo "$(TZ=Asia/Taipei date '+%F %T'),$state" >> .local/acceptance/both/door.csv; done
  ```

- Write all messages into `.local/acceptance/both/phone.csv` and save the export as `.local/acceptance/both/export.csv`.

```sh
python3 tools/acceptance/report.py both .local/acceptance/both
```

Only `PASSED` closes the gate. If it says `NOT PASSED`, keep the files and find the reason first. A later good run does
not cancel a bad one: report both.

Repeated broadcasts need no extra test. The sensor repeats every change by itself, and two boards hear it. The report
counts any duplicate that this causes.

## 3. One board offline

This is a separate run, after step 2. Board B listens without network, keeps its records and sends them later. The
board can keep only 16 records, so do **one** cycle.

1. Make the folder `.local/acceptance/offline-B` and start the log of board A in it. With both boards still online,
   warm up as before, and wait 3 minutes. Board B needs no log yet, but close its monitor.
2. In the settings file, replace the line `MODE=lab_network` with `BOARD_A_MODE=lab_network` and
   `BOARD_B_MODE=capture_only`. Send the settings to board B:

   ```sh
   python tools/provision/provision.py --board B --port PORT_B
   ```

3. Wait 1 minute. Do one cycle and write it into `door.csv` of that folder.
4. Wait 2 minutes. Set `BOARD_B_MODE=lab_network` and send the settings to board B again.
5. Start the log of board B in the same folder. Wait for `pending=0/16`.
6. Watch the phone for 6 more minutes, then write `phone.csv`, stop both logs and export as before.

```sh
python3 tools/acceptance/report.py offline-B .local/acceptance/offline-B
```

The old records of board B must not cause a new message. Repeat this with board A offline and `offline-A`. At the end,
both boards must have `lab_network` again.

If both boards are offline or miss a change, nobody is told. No test here covers that.

## Results

Write only counts here. No times, names, addresses, IDs, screenshots or raw files.

| | Both boards | B offline | A offline |
| --- | --- | --- | --- |
| Date of the run | | | |
| Commit of the firmware | | | |
| `Firmware build` of A / B | | | |
| Result | | | |
| Changes logged | | | |
| Changes in kumi-center: matched / missing / duplicate / extra | | | |
| Accepted by LINE: matched / missing / duplicate / extra | | | |
| Messages on the phone: matched / missing / duplicate / extra | | | |
| Changes heard by A / B | | | |
| Late records of A / B | | | |
| Longest time from the door to LINE | | | |
| Runs that were not passed or incomplete, and why | | | |
| Not tested | | | |
| Confirmed by a person | | | |

A passed run shows that these 20 changes arrived. It does not guarantee later ones.
