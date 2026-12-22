#!/usr/bin/env python3
"""Checks a finished edge_receiver build: check_build.py BOARD BUILD_FOLDER

Size, partition table, chip, security options, and that no endpoint or credential was
compiled in. Reads files only. Prints rules and offsets, never the text that was found.
"""
import hashlib
import json
from pathlib import Path
import re
import struct
import sys

# name: type, subtype, offset, size. Agreed for both boards. nvs keeps the place it has in
# the firmware that is on the boards now, and kumi_outbox must stay where records are stored.
PARTITIONS = {
    "nvs": (1, 0x02, 0x9000, 0x6000),
    "phy_init": (1, 0x01, 0xF000, 0x1000),
    "factory": (0, 0x00, 0x10000, 0x200000),
    "kumi_outbox": (1, 0x40, 0x210000, 0x20000),
}
APP_MAX = PARTITIONS["factory"][3]
WARN_AT = 0.9
# image chip ID, flash size code in the image header, flash bytes, bootloader offset
BOARDS = {"esp32": (0, 2, 4 << 20, 0x1000), "esp32s3": (9, 3, 8 << 20, 0x0)}

REQUIRED = {"MBEDTLS_HAVE_TIME_DATE": True, "LOG_MAXIMUM_LEVEL": 2}
# Permanent changes to the chip, or RAM that not every board has.
FORBIDDEN = ("SPIRAM", "SECURE_BOOT", "SECURE_FLASH_ENC_ENABLED", "NVS_ENCRYPTION",
             "SECURE_SIGNED_APPS_NO_SECURE_BOOT", "BOOTLOADER_APP_ANTI_ROLLBACK",
             "BOOTLOADER_FACTORY_RESET")

# The only address in the app. It is public and gets no data of the family.
# Any byte can come before it in a real build, but not a longer name.
TIME_SERVER = rb"(?<![.-])pool\.ntp\.org\0"

SECRETS = {
    "a URL": rb"[a-z][a-z0-9+.-]{1,15}://",
    "a host name": rb"(?i)[a-z0-9][a-z0-9-]*(?:\.[a-z0-9-]+)*\."
                   rb"(?:com|net|org|io|dev|app|cloud|info|eu|tw|jp|cn|uk|de|local|lan|home|test)"
                   rb"(?![a-z0-9._-])",
    "an IPv4 address": rb"(?<![0-9.])(?:[0-9]{1,3}\.){3}[0-9]{1,3}(?![0-9.])",
    "a certificate or key": rb"-----BEGIN [A-Z ]+-----\s+[A-Za-z0-9+/=]{16}",
    "a settings image": rb"\xa5KCF\x01",
}


def table(data):
    """Partition table as written to 0x8000."""
    found = {}
    for at in range(0, len(data), 32):
        entry = data[at:at + 32]
        if entry[:2] == b"\xeb\xeb":
            return found if entry[16:] == hashlib.md5(data[:at]).digest() else {}
        if entry[:2] != b"\xaa\x50":
            return {}
        kind, subtype, offset, size = struct.unpack_from("<BBII", entry, 2)
        found[entry[12:28].rstrip(b"\0").decode("ascii", "replace")] = (kind, subtype, offset, size)
    return {}


def check(board, folder):
    """Returns (problems, warnings, app size)."""
    chip, flash_code, flash_size, boot_at = BOARDS[board]
    app = (folder / "firmware.bin").read_bytes()
    problems, warnings = [], []

    if len(app) > APP_MAX:
        problems.append(f"the app has {len(app)} bytes and does not fit {APP_MAX}")
    elif len(app) >= WARN_AT * APP_MAX:
        warnings.append(f"the app fills {len(app) / APP_MAX:.0%} of its partition")

    if table((folder / "partitions.bin").read_bytes()) != PARTITIONS:
        problems.append("the partition table is not the agreed one")
    if max(offset + size for _, _, offset, size in PARTITIONS.values()) > flash_size:
        problems.append("the partitions do not fit the flash")
    boot = (folder / "bootloader.bin").read_bytes()
    if boot_at + len(boot) > 0x8000:
        problems.append("the bootloader runs into the partition table")
    for name, image in (("app", app), ("bootloader", boot)):
        if (len(image) < 24 or image[0] != 0xE9 or image[3] >> 4 != flash_code
                or struct.unpack_from("<H", image, 12)[0] != chip):
            problems.append(f"the {name} is not an image for this chip and flash size")

    config = json.loads((folder / "config" / "sdkconfig.json").read_text())
    problems += [f"{name} must be {value}" for name, value in REQUIRED.items()
                 if config.get(name) != value]
    problems += [f"{name} must be off" for name in FORBIDDEN if config.get(name)]

    # Public root certificates name their owners' web sites.
    bundle = (folder / "x509_crt_bundle").read_bytes()
    if app.count(bundle) != 1:
        problems.append("the public certificate bundle is not in the app as built")
    else:
        app = app.replace(bundle, bytes(len(bundle)))
    app, servers = re.subn(TIME_SERVER, lambda match: bytes(len(match[0])), app)
    if servers != 1:
        problems.append("the app does not have the default time server exactly once")
    problems += [f"the app contains {what} at {match.start():#x}"
                 for what, pattern in SECRETS.items() for match in re.finditer(pattern, app)]
    return problems, warnings, len(app)


def main(argv):
    if len(argv) != 2 or argv[0] not in BOARDS:
        print(__doc__, file=sys.stderr)
        return 2
    problems, warnings, size = check(argv[0], Path(argv[1]))
    print(f"{argv[0]}: {size} of {APP_MAX} bytes ({size / APP_MAX:.1%})")
    for line in warnings:
        print(f"::warning::{argv[0]}: {line}")
    for line in problems:
        print(f"::error::{argv[0]}: {line}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
