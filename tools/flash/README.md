# Board backup and test flash

`board.py` saves the original firmware of an ESP32 or ESP32-S3 board and decides if a test build can be
written without touching saved settings. It uses Python 3.9 or newer and the esptool 5.4.0 that PlatformIO
installs. Only a person runs it. Agents and CI use the tests in `tests/flash_tools`, which need no board.

| Step | Changes the board? |
| --- | --- |
| `inspect` | No. Shows chip, flash size, security state and layout |
| `backup` | No. Saves the whole flash, then compares it with the board |
| `verify` | No. Checks a backup file, and with `--port` also the board |
| `compare` | No. Works without a board |
| `flash` | **Yes.** Writes bootloader, partition table and app after all checks |
| `restore` | **Yes.** Writes the original bootloader, partition table and app back |

No step erases the whole flash or the saved settings (NVS), and there is no option to do so.
The firmware on the board is stopped during the steps. Unplug the board and plug it in again to start it.

## Before you start

Run everything from the repository folder. Connect **one** board at a time, with a USB cable that carries data.

1. Build the firmware. This also installs esptool. Use `esp32s3` instead of `esp32` for the S3 board.

   ```sh
   pio run -d firmware/ble_probe -e esp32
   ```

2. Find the port. Run this once without the board and once with it. The new line is the port.

   ```sh
   ls /dev/cu.*
   ```

In the commands below, replace `PORT` with that name and `BACKUP` with the name that step 2 prints.
Close every serial monitor first. If esptool was installed elsewhere, add `--esptool PATH`.

## Back up and flash one board

Leave the board connected from step 2 to step 5.

```sh
# 1. Look at the board
python3 tools/flash/board.py inspect --port PORT

# 2. Save the original firmware (about 7 minutes for 4 MiB, 13 minutes for 8 MiB)
python3 tools/flash/board.py backup --port PORT

# 3. Check the backup and the board again
python3 tools/flash/board.py verify --backup BACKUP --port PORT

# 4. See what would be written. This must end with SAFE
python3 tools/flash/board.py compare --build firmware/ble_probe/.pio/build/esp32 --backup BACKUP

# 5. Write. You must type FLASH and the chip name
python3 tools/flash/board.py flash --build firmware/ble_probe/.pio/build/esp32 --backup BACKUP --port PORT
```

Then repeat all steps with the other board and `esp32s3`. Do both backups before the first flash.
Write down the name of the first backup of each board and never delete it.

The tool checks the layout, not what the firmware does. It cannot see if a build connects to a network.
Flash only a build that has no production MQTT or LINE settings. After it starts, the new firmware can
change its own saved settings.

### Unsent door records

The board stores records it could not send yet in its outbox. If the outbox has the same name, type, place and
size in both layouts and nothing is written there, `flash` and `restore` continue. They print how many unsent
records were found and keep them. Keeping them does not mean that the new firmware can use them. A firmware with
another outbox format, or with another gateway, home or device ID, may ignore, erase or send them wrongly.
Check this with the maintainer before you type the confirmation.

## If the tool stops

`STOPPED` always comes with a reason. Do not look for a way around it. Send the message to the maintainer.

- **The board changed after this backup:** the old firmware ran in between and saved something. Run `backup`
  again and use the new name. Keep the first backup.
- **The write may not be complete:** leave the board connected, make a new backup, and run `flash` again with
  the new name.
- **A read failed:** try another cable or USB port.
- **The outbox holds unsent records, but the new layout moves, changes or removes it:** use a build with the
  same outbox place, or let the board deliver the records first. The tool never deletes them.
- **The outbox has data this tool cannot read:** it may hold unsent records. Ask the maintainer.

`--baud 460800` makes the backup about four times faster. Use the default if you get errors.

## Go back to the original firmware

Make a new backup of the board as it is now, then restore from the first one.

```sh
python3 tools/flash/board.py backup --port PORT
python3 tools/flash/board.py restore --original FIRST_BACKUP --backup NEW_BACKUP --port PORT
```

This has the same checks as `flash`. It does not put old saved settings back: NVS stays as it is now.
Writing the complete backup file would also replace NVS, so the tool does not offer it. If the settings
themselves are damaged, keep the backup and ask the maintainer.

The outbox is not put back either. An old copy could send records a second time and would delete records that
were captured since. If the board has unsent records and the original layout has no outbox at the same place,
`restore` stops: let the board deliver them first.

## Where backups are

Backups are in `.local/board-backups/`, which git ignores. The folder is only readable by you (0700, files
0600). `flash.bin` contains Wi-Fi passwords and keys. Do not share, upload or open it. If the repository is in
a folder that a cloud service copies, such as iCloud Desktop, turn that off for it first. The tool prints only
names, positions, sizes and SHA-256 values, and never the board's MAC address.

## For reviewers: what esptool does

esptool is a compiled program in the PlatformIO package. The bytecode in it, including line numbers, was
compared with the public 5.4.0 source and is the same for the files below. The tool refuses other versions.

- **Connecting resets the chip** into its download mode (`loader.py:759-764`). By default esptool then starts
  the firmware after every command (`__init__.py:422-430`, `cmds.py:2791`), which could change NVS between
  backup and flash. The tool always uses `--after no-reset-stub` (`cmds.py:2797`).
- **The stub loader goes to RAM** (`loader.py:1431-1502`). Connecting sends the flash chip only read commands
  and a volatile reset (`cmds.py:2076-2157`). A special start sequence for some XMC chips changes only their
  power state. Reads and MD5 use `READ_FLASH` and `SPI_FLASH_MD5` (`loader.py:1586`, `loader.py:1656`).
- **A write erases whole 4 KiB sectors**, from the start rounded down to the end rounded up (`cmds.py:1730-1747`;
  stub 1.2.2 `command_handler.c:250-254`). 64 KiB block erase is used only when 64 KiB remain (`esp-stub-lib`
  `flash.c:249-255`). The tool pads every file to whole sectors, so erased and written ranges are equal.
- **The bootloader is at 0x1000 on ESP32** (`targets/esp32.py:98`) **and at 0x0 on ESP32-S3**
  (`targets/esp32s3.py:39`).
- `keep` for flash mode, speed and size leaves the bootloader file unchanged (`cmds.py:742`).

`flash` compares the MD5 of the whole chip with the backup right before writing, and with the expected result
right after. This proves that nothing outside the listed ranges changed until the new firmware starts.
