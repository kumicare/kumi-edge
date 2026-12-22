#!/usr/bin/env python3
"""Installs the settings of one board over USB. See README.md.

Secrets come only from the settings file and the PEM files it names. No message
or exception raised here contains a value: only field names, line numbers and
fixed text. Replies from the board are matched against known words and are never
printed as received.
"""
import argparse
import errno
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import termios
import time
import zlib

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_CONFIG = ROOT / ".local" / "phase0" / "board-config.env"
BOARDS = ("A", "B")

# Limits and rules of firmware/components/settings, in tag order starting at 1.
FIELDS = {
    "board_id": 32, "gateway_id": 32, "home_id": 100, "device_id": 100, "target": 1, "mode": 1,
    "wifi_ssid": 32, "wifi_password": 64, "mqtt_host": 128, "mqtt_port": 2, "mqtt_client_id": 48,
    "mqtt_username": 64, "mqtt_password": 64, "trust_source": 1, "ca_pem": 2048,
    "client_cert_pem": 2048, "client_key_pem": 2048, "sensor_bindkey": 16,
}
IMAGE_VERSION = 1
TARGETS = {b"esp32": b"\x01", b"esp32s3": b"\x02"}
MODES = {b"capture_only": b"\x01", b"lab_network": b"\x02"}
TRUST_SOURCES = {b"ca_pem": b"\x01", b"certificate_bundle": b"\x02"}
CHOICES = {"target": TARGETS, "mode": MODES, "trust_source": TRUST_SOURCES}
ID_FIELDS = ("board_id", "gateway_id", "home_id", "device_id", "mqtt_client_id")
PEM_FIELDS = ("ca_pem", "client_cert_pem", "client_key_pem")
UNIQUE_FIELDS = ("board_id", "gateway_id", "mqtt_client_id")

# Words the board may answer with.
PROFILE_WORDS = ("ok", "absent", "corrupt", "unsupported_version", "invalid", "store_failed")
STORE_WORDS = ("ok", "not_found", "wrong_type", "too_long", "no_space", "no_free_pages",
               "new_version_found", "not_ready", "failed")

BAUD = 115200
CONFIG_MAX = 16384
LINE_MAX = 512
READY_SECONDS = 20  # opening the port can restart the board
WRITE_SECONDS = 10  # the largest request takes 0.6 s at 115200 baud
RESULT_SECONDS = 15

EXIT_FAILED = 1
EXIT_USAGE = 2
EXIT_UNKNOWN = 3  # sent, but the board did not confirm the result
UNKNOWN = "the board now has its complete old or complete new settings; run the command again"


class Problem(Exception):
    """Carries lines that are safe to print."""

    def __init__(self, *lines, code=EXIT_FAILED):
        super().__init__(*lines)
        self.lines = lines
        self.code = code


def key_for(field):
    """Name of the field in the settings file."""
    return field.upper() + ("_FILE" if field in PEM_FIELDS else "")


def tracked_by_git(path):
    if not any((parent / ".git").exists() for parent in path.parents):
        return False
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    try:
        # icase, because the file system of a Mac ignores case.
        code = subprocess.run(
            ["git", "-C", str(path.parent), "ls-files", "--error-unmatch", "--",
             f":(literal,icase){path.name}"],
            env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, timeout=30).returncode
    except (OSError, subprocess.SubprocessError):
        code = -1
    if code not in (0, 1):
        raise Problem("Git could not tell whether the file is tracked")
    return code == 0


def refuse_tracked(path):
    if tracked_by_git(path):
        raise Problem("file is tracked by Git")


def still_at(path, info):
    """Whether `path` is, without any link, the file that `info` describes."""
    try:
        now = os.lstat(path)
        return path.resolve() == path and (now.st_dev, now.st_ino) == (info.st_dev, info.st_ino)
    except (OSError, RuntimeError):
        return False


def read_private(path, limit):
    """Reads a file that only its owner can read and that Git does not track."""
    try:
        path = Path(path).resolve(strict=True)
    except (OSError, RuntimeError, ValueError):
        path = None
    if path is None:
        raise Problem("file cannot be opened")
    # Checked before and after opening, so that a change in between is noticed.
    refuse_tracked(path)
    try:
        # Not blocking, so that a FIFO cannot hang the tool.
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    except OSError:
        fd = -1
    if fd < 0:
        raise Problem("file cannot be opened")
    with os.fdopen(fd, "rb") as file:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise Problem("not a regular file")
        if info.st_uid != os.geteuid():
            raise Problem("file belongs to another user")
        if info.st_mode & 0o077:
            raise Problem("group or others have access to the file; use chmod 600")
        refuse_tracked(path)
        if not still_at(path, info):
            raise Problem("file was replaced during the check")
        data = file.read(limit + 1)
    if len(data) > limit:
        raise Problem("file is too long")
    return data


def parse_config(data):
    """KEY=value lines. Returns raw bytes and names bad lines by number only."""
    known = {prefix + key_for(field) for field in FIELDS
             for prefix in ("", *(f"BOARD_{board}_" for board in BOARDS))}
    values, problems = {}, []
    for number, line in enumerate(data.split(b"\n"), 1):
        if not line.strip() or line.lstrip().startswith(b"#"):
            continue
        name, separator, value = line.partition(b"=")
        key = name.decode("ascii", "replace")
        if not separator or key not in known:
            problems.append(f"line {number}: not a known KEY=value line")
        elif key in values:
            problems.append(f"line {number}: {key} is already set")
        elif value[:1] in (b'"', b"'"):
            if len(value) < 2 or value[-1:] != value[:1]:
                problems.append(f"line {number}: {key} has no closing quote at the end of the line")
            values[key] = value[1:-1]
        else:
            if value != value.strip() or re.search(rb"\s#", value):
                problems.append(f"line {number}: {key} has outer spaces or a comment; use quotes")
            values[key] = value
    for key in map(key_for, FIELDS):
        if values.get(key) and any(values.get(f"BOARD_{board}_{key}") for board in BOARDS):
            problems.append(f"{key} is set for both boards and again for one board")
    if problems:
        raise Problem(*problems)
    return values


def pick(config, board, field):
    return config.get(f"BOARD_{board}_{key_for(field)}") or config.get(key_for(field), b"")


def pem_ok(field, value):
    if b"\0" in value or not value.startswith(b"-----BEGIN ") or b"-----END " not in value:
        return False
    # Stricter than the firmware: catches exchanged files and a key with a passphrase.
    private = b"PRIVATE KEY-----" in value
    return private and b"ENCRYPTED" not in value if field == "client_key_pem" else (
        not private and b"-----BEGIN CERTIFICATE-----" in value)


def convert(field, raw, folder):
    """Returns the bytes for the board. `raw` is not empty."""
    if field in PEM_FIELDS:
        value = read_private(folder / os.fsdecode(raw), FIELDS[field])
        valid = pem_ok(field, value)
    elif field in CHOICES:
        value = CHOICES[field].get(raw, b"")
        valid = bool(value)
    elif field == "mqtt_port":
        value, valid = struct.pack(">H", 8883), raw == b"8883"
    elif field == "sensor_bindkey":
        valid = re.fullmatch(rb"[0-9A-Fa-f]{32}", raw) is not None
        value = bytes.fromhex(raw.decode("ascii")) if valid else b""
        valid = any(value)
    else:
        value = raw
        allowed = (rb"[A-Za-z0-9_-]+" if field in ID_FIELDS else
                   rb"[A-Za-z0-9.-]+" if field == "mqtt_host" else rb"[^\0]+")
        valid = re.fullmatch(allowed, raw) is not None
    if not valid or len(value) > FIELDS[field]:
        raise Problem("invalid")
    return value


def board_values(config, board, folder):
    """Checks every field of one board and that it differs from the other board."""
    values, problems = {}, []
    for field in FIELDS:
        raw = pick(config, board, field)
        try:
            if raw:
                values[field] = convert(field, raw, folder)
            elif field not in PEM_FIELDS:
                problems.append(f"{field}: missing")
        except Problem as problem:
            problems += [f"{field}: {line}" for line in problem.lines]
    named = {field for field in PEM_FIELDS if pick(config, board, field)}
    uses_ca = values.get("trust_source") == TRUST_SOURCES[b"ca_pem"]
    if uses_ca and "ca_pem" not in named:
        problems.append("ca_pem: missing")
    if "trust_source" in values and not uses_ca and "ca_pem" in named:
        problems.append("ca_pem: not allowed with this trust_source")
    pair = {"client_cert_pem", "client_key_pem"}
    if len(named & pair) == 1:
        problems += [f"{field}: missing" for field in sorted(pair - named)]

    other = BOARDS[1 - BOARDS.index(board)]
    for field in UNIQUE_FIELDS:
        theirs = pick(config, other, field)
        if not theirs:
            problems.append(f"{field}: missing for board {other}, so it cannot be compared")
        elif theirs == pick(config, board, field):
            problems.append(f"{field}: the same for both boards")
    if problems:
        raise Problem(*problems)
    return values


def encode(values):
    payload = b"".join(struct.pack(">BH", tag, len(values[field])) + values[field]
                       for tag, field in enumerate(FIELDS, 1) if field in values)
    head = struct.pack(">BH", IMAGE_VERSION, len(payload))
    return b"\xa5KCF" + head + struct.pack(">I", zlib.crc32(head + payload)) + payload


def open_port(path):
    import serial  # not needed for a dry run

    port = serial.Serial(baudrate=BAUD, timeout=0.2, write_timeout=WRITE_SECONDS, exclusive=True)
    port.port = path
    # DTR released with RTS still asserted holds the chip in reset. Opening
    # asserts both. Setting them to False before open() would release DTR first,
    # so release them here, RTS first. See README.md.
    port.open()
    try:
        port.rts = False
        port.dtr = False
    except OSError as error:
        if error.errno not in (errno.ENOTTY, errno.EINVAL):  # a port without these lines
            port.close()
            raise
    return port


class Lines:
    """Reads the lines of the board that start with `kumi-prov`."""

    def __init__(self, port, clock=time.monotonic):
        self.port, self.clock, self.buffer = port, clock, b""

    def clear(self):
        self.buffer = b""
        self.port.reset_input_buffer()

    def next(self, kinds, seconds):
        """Returns the first line of these kinds without `kumi-prov`, or None after `seconds`."""
        prefixes = tuple(b"kumi-prov " + kind + b" " for kind in kinds)
        end = self.clock() + seconds
        while True:
            line, newline, rest = self.buffer.partition(b"\n")
            if newline:
                self.buffer = rest
                if line.startswith(prefixes):
                    return line[len(b"kumi-prov "):].rstrip(b"\r")
                continue
            if self.clock() >= end:
                return None
            # An overlong line is noise. Its tail is dropped as an unknown line.
            self.buffer = (line if len(line) <= LINE_MAX else b"?") + self.port.read(256)


def words(pattern):
    return b"(" + "|".join(pattern).encode() + b")"


FIELD_LIST = b"(%s(?:,%s)*)" % ((words(FIELDS).replace(b"(", b"(?:"),) * 2)
READY = re.compile(rb"ready version=([0-9]{1,3}) target=" + words(["esp32", "esp32s3"]))
RESULT = re.compile(rb"profile=" + words(PROFILE_WORDS) + rb" store=" + words(STORE_WORDS) +
                    rb"(?: missing=" + FIELD_LIST + rb")?(?: invalid=" + FIELD_LIST + rb")?")
REFUSED = {
    b"refused=outbox_pending": "the board still holds unsent observations",
    b"refused=outbox_unknown": "the board cannot tell whether it holds unsent observations",
}


def check_result(text):
    """Raises unless the board stored the settings. `text` answers this very request."""
    if text in REFUSED:
        raise Problem(REFUSED[text], "the board keeps its old settings")
    result = RESULT.fullmatch(text)
    if not result:
        raise Problem("the board sent an unreadable result", UNKNOWN, code=EXIT_UNKNOWN)
    profile, store, missing, invalid = (part.decode() if part else "" for part in result.groups())
    if profile == "ok" and store == "ok" and not missing and not invalid:
        return
    lines = [f"the board did not accept the settings: profile={profile} store={store}"]
    lines += [f"{field}: missing on the board" for field in missing.split(",") if field]
    lines += [f"{field}: invalid for the board" for field in invalid.split(",") if field]
    if profile in ("ok", "store_failed"):
        raise Problem(*lines, UNKNOWN, code=EXIT_UNKNOWN)
    raise Problem(*lines, "the board keeps its old settings")


def install(port, image, target, clock=time.monotonic):
    """Sends the image once, to a board that announced the right target."""
    sent = False
    lost = None
    # The board repeats the checksum of the request, so that a late answer to an
    # earlier request cannot confirm this one.
    bound = b"result crc=" + image[7:11].hex().encode()
    try:
        lines = Lines(port, clock)
        text = lines.next([b"ready"], READY_SECONDS)
        if text is None:
            raise Problem("the board did not announce that it accepts settings",
                          "nothing was sent")
        ready = READY.fullmatch(text)
        if not ready or int(ready[1]) != IMAGE_VERSION:
            raise Problem("the firmware expects another settings format", "nothing was sent")
        if ready[2] != target:
            raise Problem("this is not the target of the chosen board", "nothing was sent")
        lines.clear()
        sent = True
        port.write(image)
        text = lines.next([bound, b"error"], RESULT_SECONDS)
        if text is None:
            raise Problem("the board did not answer in time", UNKNOWN, code=EXIT_UNKNOWN)
        if not text.startswith(bound):
            # Without a readable request there is no checksum to repeat.
            raise Problem("the board reports an unreadable request", UNKNOWN, code=EXIT_UNKNOWN)
        check_result(text[len(bound) + 1:])
    except (OSError, termios.error):  # includes every pyserial error
        lost = True
    except KeyboardInterrupt:
        lost = False
    if lost is not None:
        raise Problem("connection lost" if lost else "interrupted",
                      UNKNOWN if sent else "nothing was sent",
                      code=EXIT_UNKNOWN if sent else EXIT_FAILED)


def confirmed(board):
    if not sys.stdin.isatty():
        raise Problem("confirmation needs a terminal", "nothing was sent")
    try:
        answer = input(f"Type {board} to send the settings to this board: ")
    except (EOFError, KeyboardInterrupt):
        answer = ""
    return answer.strip() == board


class Parser(argparse.ArgumentParser):
    def error(self, message):
        # argparse repeats the argument, which could be a misplaced secret.
        self.print_usage(sys.stderr)
        self.exit(EXIT_USAGE, "error: wrong arguments\n")


def run(argv):
    parser = Parser(description="Install the settings of one board over USB.", allow_abbrev=False)
    parser.add_argument("--board", required=True, choices=BOARDS)
    parser.add_argument("--port", help="serial device, for example /dev/cu.usbserial-1")
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="settings file")
    parser.add_argument("--dry-run", action="store_true", help="check everything, open no port")
    options = parser.parse_args(argv)
    if not options.dry_run and not (options.port or "").startswith("/dev/"):
        parser.error("port")

    try:
        config = parse_config(read_private(options.config, CONFIG_MAX))
    except Problem as problem:
        raise Problem(*(f"settings file: {line}" for line in problem.lines)) from None
    values = board_values(config, options.board, options.config.resolve().parent)
    image = encode(values)
    target = next(name for name, code in TARGETS.items() if code == values["target"])
    mode = next(name for name, code in MODES.items() if code == values["mode"])

    print(f"Fields ok: {', '.join(values)}")
    print(f"Board {options.board}, target {target.decode()}, mode {mode.decode()}")
    if options.dry_run:
        print("Dry run: no port was opened and nothing was sent.")
        return
    if not confirmed(options.board):
        raise Problem("not confirmed", "nothing was sent")
    try:
        port = open_port(options.port)
    except (OSError, ImportError, termios.error):
        port = None
    if port is None:
        raise Problem("the port cannot be opened, or pyserial is not installed", "nothing was sent")
    with port:
        print("Waiting for the board.")
        install(port, image, target)
    print("The board stored the settings.")


def main(argv=None):
    try:
        run(argv)
        return 0
    except Problem as problem:
        for line in problem.lines:
            print(f"error: {line}", file=sys.stderr)
        return problem.code
    except KeyboardInterrupt:
        print("error: interrupted", file=sys.stderr)
    except Exception as error:  # a traceback or message could contain a value
        print(f"error: internal error ({type(error).__name__})", file=sys.stderr)
    return EXIT_FAILED


if __name__ == "__main__":
    sys.exit(main())
