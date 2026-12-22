"""Flash layout rules: parse partition tables and images, decide if a write is safe.

Pure functions on bytes. Nothing here talks to a board. Unknown always means refuse.
"""
import hashlib
import struct
import zlib
from dataclasses import dataclass

SECTOR = 0x1000
TABLE_OFFSET = 0x8000
FIRST_PARTITION = 0x9000
APP, DATA = 0, 1
OTADATA, NVS, NVS_KEYS, OUTBOX = 0x00, 0x02, 0x04, 0x40
FLASH_SIZE_CODE = {0x20: 4 << 20, 0x30: 8 << 20, 0x40: 16 << 20}


@dataclass(frozen=True)
class Chip:
    name: str  # as printed by esptool
    target: str  # as passed to esptool --chip and used by ESP-IDF
    image_id: int
    bootloader: int


CHIPS = {c.name: c for c in (Chip('ESP32', 'esp32', 0, 0x1000), Chip('ESP32-S3', 'esp32s3', 9, 0x0))}


class Refuse(Exception):
    """A condition that makes the operation unsafe or unknown."""


@dataclass(frozen=True)
class Partition:
    label: str
    type: int
    subtype: int
    offset: int
    size: int
    flags: int = 0

    @property
    def end(self):
        return self.offset + self.size

    @property
    def is_outbox(self):
        return self.type == DATA and (self.subtype == OUTBOX or self.label == 'kumi_outbox')

    def __str__(self):
        return f'{self.label:<16} {span(self.offset, self.end)}  size {self.size:#x}'


@dataclass(frozen=True)
class Write:
    name: str
    offset: int
    data: bytes

    @property
    def end(self):
        return self.offset + len(self.data)


def span(start, end):
    return f'{start:#08x}-{end:#08x}'


def overlap(a_start, a_end, b_start, b_end):
    return a_start < b_end and b_start < a_end


def blank(data):
    return data.count(0xFF) == len(data)


def pad(data):
    return data + b'\xff' * (-len(data) % SECTOR)


def parse_table(raw, flash_size):
    """Parse one table sector. Damaged, overlapping or unverifiable tables are refused."""
    raw = raw[:0xC00]
    entries = []
    for pos in range(0, len(raw) - 31, 32):
        entry = raw[pos:pos + 32]
        if entry[:2] == b'\xeb\xeb':
            if entry[16:] != hashlib.md5(raw[:pos]).digest():
                raise Refuse('the partition table is damaged (wrong checksum)')
            if not blank(raw[pos + 32:]):
                raise Refuse('the partition table has unknown data after its end')
            break
        if entry[:2] != b'\xaa\x50':
            raise Refuse('no valid partition table at 0x8000')
        _, kind, subtype, offset, size, label, flags = struct.unpack('<HBBII16sI', entry)
        try:
            name = label.rstrip(b'\0').decode('ascii')
        except UnicodeDecodeError:
            name = ''
        if not name.isprintable() or not name:
            raise Refuse('the partition table has an unreadable name')
        entries.append(Partition(name, kind, subtype, offset, size, flags))
    else:
        raise Refuse('the partition table has no checksum')
    if not entries:
        raise Refuse('the partition table is empty')
    end = FIRST_PARTITION
    for p in sorted(entries, key=lambda p: p.offset):
        if p.offset < end:
            raise Refuse(f'partition {p.label} overlaps another area')
        if not p.size or p.offset % SECTOR or p.size % SECTOR or (p.type == APP and p.offset % 0x10000):
            raise Refuse(f'partition {p.label} is not aligned')
        if p.end > flash_size:
            raise Refuse(f'partition {p.label} does not fit in the flash')
        end = p.end
    if len({p.label for p in entries}) != len(entries):
        raise Refuse('two partitions have the same name')
    return entries


def image_length(data, chip, what):
    """Validate an ESP application or bootloader image and return its length."""
    if len(data) < 24 or data[0] != 0xE9:
        raise Refuse(f'the {what} is not an ESP image')
    if struct.unpack_from('<H', data, 12)[0] != chip.image_id:
        raise Refuse(f'the {what} is for another chip, not {chip.name}')
    pos, checksum = 24, 0xEF
    for _ in range(data[1]):
        if pos + 8 > len(data):
            raise Refuse(f'the {what} is cut off')
        size = struct.unpack_from('<I', data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if len(body) != size:
            raise Refuse(f'the {what} is cut off')
        for byte in body:
            checksum ^= byte
        pos += 8 + size
    end = (pos | 15) + 1
    if len(data) < end + 32:
        raise Refuse(f'the {what} is cut off')
    if data[23] != 1 or data[end - 1] != checksum or data[end:end + 32] != hashlib.sha256(data[:end]).digest():
        raise Refuse(f'the {what} is damaged (wrong checksum)')
    return end + 32


def check_revision(image, revision, what):
    """Refuse an image that the bootloader, or the chip, would not start on this chip revision."""
    old, lowest, highest = struct.unpack_from('<BHH', image, 14)
    if not lowest and old:  # images from before ESP-IDF 4.4 only have a major revision
        lowest = old * 100
    if not lowest <= revision <= (highest or 0xFFFF):
        raise Refuse(f'the {what} does not run on this chip revision, v{revision // 100}.{revision % 100}')


def boot_app(table, flash):
    """The app partition the ESP-IDF bootloader would start (bootloader_utility.c:375)."""
    factory = next((p for p in table if (p.type, p.subtype) == (APP, 0)), None)
    ota = sorted((p for p in table if p.type == APP and 0x10 <= p.subtype < 0x20), key=lambda p: p.subtype)
    otadata = next((p for p in table if (p.type, p.subtype) == (DATA, OTADATA)), None)
    if [p.subtype for p in ota] != list(range(0x10, 0x10 + len(ota))):
        raise Refuse('the OTA app slots are not in order')
    default = factory or (ota[0] if ota and otadata else None)
    if default is None:
        raise Refuse('the partition table has no app that would start')
    if otadata is None or not ota:
        return default
    best = 0
    for pos in (otadata.offset, otadata.offset + SECTOR):
        sequence, _, state, crc = struct.unpack('<I20sII', flash[pos:pos + 32])
        if sequence == 0xFFFFFFFF or state in (3, 4):  # never written, INVALID, ABORTED
            continue
        if crc != zlib.crc32(struct.pack('<I', sequence), 0xFFFFFFFF) or state not in (2, 0xFFFFFFFF) or not sequence:
            raise Refuse('the OTA data is damaged or an update is not finished')
        best = max(best, sequence)
    return ota[(best - 1) % len(ota)] if best else default


def unsent_records(region):
    """Number of unsent records, or None if it is not certain. Format: firmware/components/outbox."""
    if blank(region):
        return 0
    pending, done = {}, {}
    half = len(region) // 2
    for bank in (region[:half], region[half:]):
        header = bank[:16]
        if not blank(header) and (header[:4] != b'KBN2' or header[12] != 0xC3
                                  or struct.unpack_from('<I', header, 8)[0] != zlib.crc32(header[4:8])):
            return None
        slots = (len(bank) - 16) // 1024
        if not blank(bank[16 + slots * 1024:]):
            return None
        for pos in range(16, 16 + slots * 1024, 1024):
            slot = bank[pos:pos + 1024]
            if blank(slot):
                continue
            magic, crc, sequence, state, id_len, length = struct.unpack_from('<4sIQBBH', slot)
            if slot[-1] != 0xC3:
                return None
            if magic == b'TAT2' and crc == zlib.crc32(slot[8:32]):
                continue
            if (magic != b'OBX2' or not 1 <= id_len <= 36 or length > 960 or not 1 <= state <= 4
                    or crc != zlib.crc32(slot[8:60 + length])):
                return None
            seen = pending if state == 1 else done
            key = slot[24:24 + id_len]
            seen[key] = max(seen.get(key, 0), sequence)
    # A delivered record keeps the sequence of its pending record.
    return sum(done.get(key, -1) < sequence for key, sequence in pending.items())


def used_ranges(flash, start, end, allowed=()):
    """Merged non-blank ranges in [start, end) that are outside every allowed partition."""
    found = []
    for pos in range(start, end, SECTOR):
        if any(p.offset <= pos < p.end for p in allowed) or blank(flash[pos:pos + SECTOR]):
            continue
        if found and found[-1][1] == pos:
            found[-1][1] = pos + SECTOR
        else:
            found.append([pos, pos + SECTOR])
    return found


def apply_writes(flash, writes):
    result = bytearray(flash)
    for w in writes:
        result[w.offset:w.end] = w.data
    return bytes(result)


def check_plan(chip, current, new_table, writes):
    """Return (problems, notes) for writing bootloader, partition table and app over `current`.

    `writes` holds exactly these three, each padded to whole sectors, so the erased range equals
    the written range.
    """
    problems, notes = [], []
    size = len(current)
    old_table = parse_table(current[TABLE_OFFSET:FIRST_PARTITION], size)
    old_app = boot_app(old_table, current)
    boot, table, app = writes

    if any(w.offset % SECTOR or len(w.data) % SECTOR or not w.data for w in writes):
        raise Refuse('internal error: a write is not a whole number of sectors')
    if boot.offset != chip.bootloader or boot.end > TABLE_OFFSET:
        problems.append('the new bootloader does not fit before the partition table')
    if (table.offset, table.end) != (TABLE_OFFSET, FIRST_PARTITION):
        problems.append('the new partition table is not at 0x8000')

    # Saved settings must keep exactly the same place.
    for p in old_table:
        if p.type != DATA or p.subtype not in (NVS, NVS_KEYS):
            continue
        same = next((n for n in new_table if n.label == p.label), None)
        if same is None:
            problems.append(f'saved settings ({p.label}) are missing in the new layout')
        elif same.offset != p.offset:
            problems.append(f'saved settings ({p.label}) would move from {p.offset:#x} to {same.offset:#x}')
        elif same.size != p.size:
            problems.append(f'saved settings ({p.label}) would change size from {p.size:#x} to {same.size:#x}')
        elif same != p:
            problems.append(f'saved settings ({p.label}) would change type')
        for n in new_table:
            if n.label != p.label and overlap(n.offset, n.end, p.offset, p.end):
                problems.append(f'new partition {n.label} overlaps saved settings ({p.label})')
        for w in writes:
            if overlap(w.offset, w.end, p.offset, p.end):
                problems.append(f'writing the {w.name} would overwrite saved settings ({p.label})')

    # The app may only replace the app that starts now.
    for start, end in used_ranges(current, app.offset, app.end, [old_app]):
        names = ', '.join(p.label for p in old_table if overlap(start, end, p.offset, p.end))
        problems.append(f'the new app would overwrite existing data at {span(start, end)} ({names or "no partition"})')

    # Unsent records must survive: same place in both layouts, and no write touches them.
    empty_outboxes = []
    for p in (p for p in old_table if p.is_outbox):
        count = unsent_records(current[p.offset:p.end])
        touched = [w.name for w in writes if overlap(w.offset, w.end, p.offset, p.end)]
        if count is None:
            problems.append(f'the outbox ({p.label}) has data this tool cannot read, so it may hold unsent records')
        elif count == 0:
            empty_outboxes.append(p)
        elif touched:
            problems.append(f'writing the {touched[0]} would overwrite {count} unsent records ({p.label})')
        elif p not in new_table:
            problems.append(f'the outbox ({p.label}) holds {count} unsent records, but the new layout moves, '
                            'changes or removes it')
        else:
            notes.append(f'{count} unsent records were found in the outbox ({p.label}). They are kept')

    # The new firmware will write to its own data partitions after it starts.
    for n in new_table:
        if n in old_table:
            continue
        if n.type != APP:
            if n.is_outbox and unsent_records(current[n.offset:n.end]) == 0:
                continue
            for start, end in used_ranges(current, n.offset, n.end, empty_outboxes):
                problems.append(f'new partition {n.label} would take over existing data at {span(start, end)}')
            continue
        for start, end in used_ranges(current, max(n.offset, app.end), n.end, [old_app, *empty_outboxes]):
            lost = [p.label for p in old_table if overlap(start, end, p.offset, p.end)]
            if lost:
                problems.append(f'new partition {n.label} would take over {", ".join(lost)} at {span(start, end)}')
            else:
                notes.append(f'old data without a partition stays at {span(start, end)}')

    try:
        starts = boot_app(new_table, apply_writes(current, writes))
        if starts.offset != app.offset:
            problems.append(f'the board would start {starts.label}, not the app that is written')
        elif app.end > starts.end:
            problems.append(f'the app does not fit in partition {starts.label}')
    except Refuse as error:
        problems.append(str(error))
    return problems, notes
