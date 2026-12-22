#!/usr/bin/env python3
"""Back up an ESP32 or ESP32-S3 board and decide if a test flash is safe. See README.md."""
import argparse
import contextlib
import fcntl
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time

from layout import (CHIPS, FIRST_PARTITION, FLASH_SIZE_CODE, SECTOR, TABLE_OFFSET, Refuse, Write, apply_writes,
                    boot_app, check_plan, check_revision, image_length, pad, parse_table, span)

REPO = Path(__file__).resolve().parents[2]
BACKUPS = REPO / '.local' / 'board-backups'
# The README facts about erasing and resetting were checked in this version only.
ESPTOOL_VERSION = 'esptool v5.4.0'
READ_COMMANDS = ('flash-id', 'get-security-info', 'read-mem', 'read-flash', 'verify-flash')
WRITE_OPTIONS = ('--flash-mode', 'keep', '--flash-freq', 'keep', '--flash-size', 'keep')
# ESP32 eFuse words, esptool targets/esp32.py:42-47.
ESP32_CRYPT_WORD, ESP32_CRYPT_MASK = 0x3FF5A000, 0x7F << 20
ESP32_BOOT_WORD, ESP32_BOOT_MASK = 0x3FF5A018, 0x3 << 4
MAC = re.compile(r'^MAC:\s+((?:[0-9a-f]{2}:){5}[0-9a-f]{2})$', re.M)
IDENTIFIER = re.compile(r'(?:[0-9a-f]{2}:){5,7}[0-9a-f]{2}|[0-9a-f]{12,}', re.I)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


# --- local folder -----------------------------------------------------------------------------


def prepare_root():
    if not BACKUPS.resolve().is_relative_to(REPO / '.local'):
        raise Refuse('.local/board-backups must be a real folder, not a link to another place')
    try:
        code = subprocess.run(['git', '-C', str(REPO), 'check-ignore', '-q', str(BACKUPS / 'flash.bin')],
                              stderr=subprocess.DEVNULL).returncode
    except FileNotFoundError:
        raise Refuse('git is missing, so this tool cannot check that backups are ignored') from None
    if code == 1:
        raise Refuse('git does not ignore .local/board-backups, so secrets could be committed')
    BACKUPS.mkdir(mode=0o700, parents=True, exist_ok=True)
    BACKUPS.chmod(0o700)


def write_private(path, data):
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(descriptor, 'wb') as out:
        out.write(data)
    sync(path)


def sync(path):
    """Wait until a file or folder is really on the disk. The computer may lose power with the board."""
    descriptor = os.open(path, os.O_RDONLY)
    try:
        os.fsync(descriptor)
        if hasattr(fcntl, 'F_FULLFSYNC'):  # macOS: fsync alone may leave data in the disk cache
            with contextlib.suppress(OSError):
                fcntl.fcntl(descriptor, fcntl.F_FULLFSYNC)
    finally:
        os.close(descriptor)


def need_space(count):
    if shutil.disk_usage(BACKUPS).free < count + (16 << 20):
        raise Refuse(f'not enough disk space, {(count >> 20) + 16} MiB must be free')


@contextlib.contextmanager
def work_folder():
    """A private folder (0700) that is removed afterwards, also after an error."""
    with tempfile.TemporaryDirectory(prefix='.work-', dir=BACKUPS) as folder:
        yield Path(folder)


# --- board ------------------------------------------------------------------------------------


class Board:
    """The connected chip. Every call checks that it is still the same chip."""

    def __init__(self, esptool, port, baud):
        self.esptool, self.port, self.baud = esptool, port, baud
        self.chip = self.mac = self.size = self.revision = None
        # Settings from the environment or an esptool.cfg could change resets or options.
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('ESPTOOL')}
        self.env.update(NO_COLOR='1', TERM='dumb', COLUMNS='1000', ESPTOOL_CFGFILE=str(BACKUPS / 'esptool.cfg'))
        (BACKUPS / 'esptool.cfg').write_text('[esptool]\n')
        try:
            version = self._call(['version']).stdout.splitlines()
        except OSError:
            raise Refuse('esptool was not found, see "Before you start" in the README') from None
        if not version or version[0].strip() != ESPTOOL_VERSION:
            raise Refuse(f'this tool only works with {ESPTOOL_VERSION}')

    def _call(self, args):
        return subprocess.run([str(self.esptool), *args], env=self.env, cwd=BACKUPS, text=True, errors='replace',
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def _connected(self, args):
        # no-reset-stub keeps the firmware on the board stopped, so it cannot change saved data
        # between two steps. The default (hard-reset) would start it after every command.
        result = self._call(['--chip', self.chip.target if self.chip else 'auto', '--port', self.port,
                             '--baud', str(self.baud), '--before', 'default-reset', '--after', 'no-reset-stub',
                             *args])
        text = result.stdout
        if 'Secure Download Mode' in text:
            raise Refuse('secure download mode is on, this board cannot be used with this tool')
        name, mac = re.search(r'^Connected to (\S+) on ', text, re.M), MAC.search(text)
        if name and name[1] not in CHIPS:
            raise Refuse(f'this chip is {name[1]}, only ESP32 and ESP32-S3 are supported')
        if name and mac:
            if self.mac is None:
                self.chip, self.mac = CHIPS[name[1]], mac[1]
            elif (CHIPS[name[1]], mac[1]) != (self.chip, self.mac):
                raise Refuse('another board was connected in the meantime')
        elif result.returncode == 0:
            raise Refuse('esptool gave an answer this tool does not understand')
        revision = re.search(r'^Chip type: .*\(revision v(\d+)\.(\d+)\)$', text, re.M)
        if revision:
            self.revision = int(revision[1]) * 100 + int(revision[2])
        return result

    def read(self, command, *args):
        if command not in READ_COMMANDS:
            raise Refuse(f'internal error: {command} is not a read command')
        result = self._connected([command, *args])
        if result.returncode:
            raise Refuse(f'{command} failed. {esptool_error(result.stdout)}')
        return result.stdout

    def inspect(self):
        """Read identity, flash size and security state. Refuse a protected chip."""
        found = re.search(r'^Detected flash size: (\d+)MB$', self.read('flash-id'), re.M)
        size = int(found[1]) << 20 if found else None
        if size not in FLASH_SIZE_CODE.values():
            raise Refuse('the flash size is unknown or not supported')
        if self.size not in (None, size):
            raise Refuse('the flash size changed since the last step')
        self.size = size
        if self.chip.name == 'ESP32':
            encrypted = self._word(ESP32_CRYPT_WORD) & ESP32_CRYPT_MASK
            secure = self._word(ESP32_BOOT_WORD) & ESP32_BOOT_MASK
        else:
            text = self.read('get-security-info')
            flags = re.search(r'^Flags: (0x[0-9a-f]+) ', text, re.M)
            count = re.search(r'\(SPI_BOOT_CRYPT_CNT\): (0x[0-9a-f]+)$', text, re.M)
            if not flags or not count:
                raise Refuse('the security state could not be read')
            encrypted = int(count[1], 16) or 'Flash Encryption: Disabled' not in text
            secure = int(flags[1], 16) & 0b101 or 'Secure Boot: Disabled' not in text
        if encrypted:
            raise Refuse('flash encryption is or was on, this board cannot be used with this tool')
        if secure:
            raise Refuse('secure boot is on, this board cannot be used with this tool')
        if self.revision is None:
            raise Refuse('the chip revision could not be read')

    def _word(self, address):
        found = re.search(rf'^{address:#010x} = (0x[0-9a-f]{{8}})$', self.read('read-mem', hex(address)), re.M)
        if not found:
            raise Refuse('the security state could not be read')
        return int(found[1], 16)

    def read_flash(self, offset, size, path):
        write_private(path, b'')  # esptool keeps the mode of an existing file
        self.read('read-flash', '--no-progress', hex(offset), hex(size), str(path))
        sync(path)
        data = path.read_bytes()
        if len(data) != size:
            raise Refuse(f'the backup is cut off: {len(data)} of {size} bytes')
        return data

    def equals(self, path):
        """Compare the whole flash with a file."""
        return self.compare([(0, path)]) == [True]

    def compare(self, files):
        """Compare areas with files. The chip calculates each MD5, nothing is written."""
        result = self._connected(['verify-flash', *file_args(files)])
        answers = [found == 'successful' for found in
                   re.findall(r'^Verification (successful|failed) \(digest', result.stdout, re.M)]
        if len(answers) != len(files) or all(answers) != (result.returncode == 0):
            raise Refuse(f'the comparison did not finish. {esptool_error(result.stdout)}')
        return answers

    def write(self, files):
        """The only call that changes a board. Used by carry_out() after all checks."""
        result = self._connected(['write-flash', '--no-progress', *WRITE_OPTIONS, *file_args(files)])
        if result.returncode:
            raise Refuse(f'the write failed. {esptool_error(result.stdout)}')


def file_args(files):
    return [str(item) for offset, path in files for item in (hex(offset), path)]


def esptool_error(text):
    lines = [line.strip() for line in text.splitlines() if 'error' in line.lower() or 'failed' in line.lower()]
    return IDENTIFIER.sub('(hidden)', lines[-1])[:200] if lines else 'Check the cable and the port name.'


# --- backup -----------------------------------------------------------------------------------


def mac_tag(salt, mac):
    return hmac.new(salt, mac.encode(), 'sha256').digest()


class Backup:
    """A complete backup folder. Loading it checks permissions, size and SHA-256."""

    def __init__(self, name):
        if not re.fullmatch(r'esp32(s3)?-\d{8}-\d{6}', name):
            raise Refuse('this is not a backup name, it looks like esp32-20260102-030405')
        self.name, folder = name, BACKUPS / name
        self.path, self.plan = folder / 'flash.bin', folder / 'plan'
        for path, mode in ((folder, 0o700), (self.path, 0o600), (folder / 'backup.json', 0o600)):
            try:
                info = path.lstat()
            except FileNotFoundError:
                raise Refuse(f'backup {name} is missing or not complete') from None
            if stat.S_ISLNK(info.st_mode) or stat.S_IMODE(info.st_mode) != mode or info.st_uid != os.getuid():
                raise Refuse(f'backup {name} can be read or changed by others, its permissions are wrong')
        try:
            info = json.loads((folder / 'backup.json').read_text())
            self.chip, self.size, self.digest = CHIPS[info['chip']], int(info['flash_size']), str(info['sha256'])
            self.salt, self.mac_tag = bytes.fromhex(info['salt']), bytes.fromhex(info['mac_tag'])
        except (ValueError, KeyError, TypeError):
            raise Refuse(f'the description of backup {name} is damaged') from None
        self.image = self.path.read_bytes()
        if len(self.image) != self.size:
            raise Refuse(f'backup {name} is cut off: {len(self.image)} of {self.size} bytes')
        if sha256(self.image) != self.digest:
            raise Refuse(f'backup {name} was changed or is damaged (wrong SHA-256)')

    def check_board(self, board):
        if board.chip != self.chip:
            raise Refuse(f'the backup is from an {self.chip.name}, the connected board is an {board.chip.name}')
        if board.size != self.size:
            raise Refuse('the flash size of the board and the backup differ')
        if not hmac.compare_digest(mac_tag(self.salt, board.mac), self.mac_tag):
            raise Refuse('the backup is from another board of the same type')


def make_backup(board):
    board.inspect()
    need_space(board.size)
    name = f'{board.chip.target}-{time.strftime("%Y%m%d-%H%M%S")}'
    if (BACKUPS / name).exists():
        raise Refuse('a backup with this name exists, try again')
    minutes = board.size * 10 // board.baud // 60 + 1
    print(f'Reading {board.size >> 20} MiB. This takes about {minutes} minutes. Do not unplug the board.')
    with work_folder() as work:
        ready = work / name
        ready.mkdir(mode=0o700)
        image = board.read_flash(0, board.size, ready / 'flash.bin')
        print('Comparing the backup with the board.')
        if not board.equals(ready / 'flash.bin'):
            raise Refuse('the backup differs from the board, nothing was kept. Try again')
        salt = os.urandom(16)
        info = dict(chip=board.chip.name, flash_size=board.size, sha256=sha256(image), salt=salt.hex(),
                    mac_tag=mac_tag(salt, board.mac).hex(), esptool=ESPTOOL_VERSION)
        write_private(ready / 'backup.json', json.dumps(info, indent=2).encode())
        sync(ready)
        ready.rename(BACKUPS / name)
        sync(BACKUPS)
    return Backup(name)


# --- plans ------------------------------------------------------------------------------------


def plan_from_build(folder, chip, flash_size):
    """Bootloader, partition table and app from a PlatformIO build folder."""
    def load(name):
        try:
            return (Path(folder) / name).read_bytes()
        except OSError:
            raise Refuse(f'{name} is missing in the build folder, build the firmware first') from None
    try:
        config = json.loads(load('config/sdkconfig.json'))
        target, table_at = config['IDF_TARGET'], config['PARTITION_TABLE_OFFSET']
        protected = [config['SECURE_BOOT'], config['SECURE_FLASH_ENC_ENABLED']]
    except (ValueError, KeyError, TypeError):
        raise Refuse('config/sdkconfig.json in the build folder is damaged') from None
    if target != chip.target:
        raise Refuse(f'the build is for {target}, not {chip.target}')
    # These options burn eFuses at the first start. That can never be undone.
    if protected != [False, False] or any(config.get(key) for key in (
            'BOOTLOADER_APP_ANTI_ROLLBACK', 'NVS_ENCRYPTION', 'SECURE_SIGNED_APPS_NO_SECURE_BOOT')):
        raise Refuse('the build uses secure boot, encryption or anti-rollback, which can lock the board forever')
    if table_at != TABLE_OFFSET:
        raise Refuse('the build puts its partition table at an unknown place')
    boot, table_file, app = load('bootloader.bin'), load('partitions.bin'), load('firmware.bin')
    image_length(boot, chip, 'new bootloader')
    image_length(app, chip, 'new app')
    if FLASH_SIZE_CODE.get(boot[3] & 0xF0) != flash_size:
        raise Refuse('the build is for another flash size')
    if len(table_file) > SECTOR:
        raise Refuse('the new partition table is too large')
    table = parse_table(pad(table_file), flash_size)
    factory = [p for p in table if p.type == 0 and p.subtype == 0]
    if len(factory) != 1:
        raise Refuse('the new layout must have one factory app')
    return table, (Write('bootloader', chip.bootloader, pad(boot)), Write('partition table', TABLE_OFFSET,
                                                                       pad(table_file)),
                   Write('app', factory[0].offset, pad(app)))


def plan_from_original(original):
    """Bootloader, partition table and app from the first backup. Saved settings are not part of it."""
    chip, image = original.chip, original.image
    table = parse_table(image[TABLE_OFFSET:FIRST_PARTITION], original.size)
    app = boot_app(table, image)
    image_length(image[chip.bootloader:TABLE_OFFSET], chip, 'original bootloader')
    length = image_length(image[app.offset:app.end], chip, 'original app')
    return table, (Write('bootloader', chip.bootloader, image[chip.bootloader:TABLE_OFFSET]),
                   Write('partition table', TABLE_OFFSET, image[TABLE_OFFSET:FIRST_PARTITION]),
                   Write('app', app.offset, pad(image[app.offset:app.offset + length])))


def show_table(title, table):
    print(title)
    for p in sorted(table, key=lambda p: p.offset):
        print(f'  {p}')


def show_writes(writes):
    print('These areas would be erased and written:')
    for w in writes:
        print(f'  {w.name:<16} {span(w.offset, w.end)}  SHA-256 {sha256(w.data)}')


def approve(backup, table, writes):
    """Print the plan for a board that is equal to the backup. Refuse it if any rule fails."""
    show_table('Layout in the backup:', parse_table(backup.image[TABLE_OFFSET:FIRST_PARTITION], backup.size))
    show_table('Layout after writing:', table)
    show_writes(writes)
    problems, notes = check_plan(backup.chip, backup.image, table, writes)
    for note in notes:
        print(f'Note: {note}.')
    if problems:
        raise Refuse('this layout is not safe:\n' + '\n'.join(f'  - {p}' for p in problems))
    print('All other areas, including saved settings, stay as they are.')


def confirm(phrase):
    if not sys.stdin.isatty():
        raise Refuse('a person must type the confirmation in a terminal')
    if input(f'Type {phrase} to continue: ').strip() != phrase:
        raise Refuse('the confirmation was not typed')


# --- writing and recovery ---------------------------------------------------------------------


def save_plan(backup, writes):
    """Store what will be written beside the backup, before the first write. recover needs it."""
    with work_folder() as work:
        new = work / 'plan'
        new.mkdir(mode=0o700)
        for number, w in enumerate(writes):
            write_private(new / f'{number}.bin', w.data)
        info = dict(chip=backup.chip.name, flash_size=backup.size, backup_sha256=backup.digest,
                    writes=[dict(name=w.name, offset=w.offset, size=len(w.data), sha256=sha256(w.data))
                            for w in writes])
        write_private(new / 'plan.json', json.dumps(info, indent=2).encode())
        sync(new)
        if backup.plan.exists():  # from an earlier write, but the board is equal to the backup again
            backup.plan.rename(work / 'old')
        new.rename(backup.plan)
        sync(backup.plan.parent)


def load_plan(backup):
    """Load an unfinished plan and check it with the same rules as a new one."""
    try:
        info = json.loads((backup.plan / 'plan.json').read_text())
    except FileNotFoundError:
        raise Refuse(f'no unfinished write is stored with backup {backup.name}') from None
    except ValueError:
        raise Refuse('the stored plan is damaged') from None
    try:
        if (info['chip'], info['flash_size'], info['backup_sha256']) != (backup.chip.name, backup.size,
                                                                         backup.digest):
            raise Refuse('the stored plan belongs to another backup')
        writes = tuple(Write(w['name'], w['offset'], (backup.plan / f'{number}.bin').read_bytes())
                       for number, w in enumerate(info['writes']))
        stored = [(w['size'], w['sha256']) for w in info['writes']]
        if [(len(w.data), sha256(w.data)) for w in writes] != stored or len(writes) != 3:
            raise Refuse('the stored plan is damaged')
        table = parse_table(writes[1].data, backup.size)
        problems, _ = check_plan(backup.chip, backup.image, table, writes)
    except (OSError, KeyError, TypeError):
        raise Refuse('the stored plan is damaged') from None
    if problems:
        raise Refuse('the stored plan is not safe')
    return writes


def unfinished():
    return sorted(path.parent.name for path in BACKUPS.glob('esp32*/plan'))


def forget_plans(board):
    """Remove the stored plans of this board after its flash was proven complete."""
    for name in unfinished():
        with contextlib.suppress(Refuse):
            backup = Backup(name)
            backup.check_board(board)
            with work_folder() as work:
                backup.plan.rename(work / 'done')


def check_outside(board, backup, writes):
    """Prove that every byte outside the planned areas is equal to the backup."""
    board.inspect()
    backup.check_board(board)
    table = parse_table(backup.image[TABLE_OFFSET:FIRST_PARTITION], backup.size)
    planned = sorted((w.offset, w.end) for w in writes)
    edges = sorted({0, backup.size, *(edge for area in planned for edge in area),
                    *(edge for p in table for edge in (p.offset, p.end))})
    areas = [(start, end) for start, end in zip(edges, edges[1:])
             if not any(a <= start and end <= b for a, b in planned)]
    with work_folder() as work:
        files = []
        for start, end in areas:
            write_private(work / f'{start}.bin', backup.image[start:end])
            files.append((start, work / f'{start}.bin'))
        same = board.compare(files)
        if all(same):
            return
        raw = board.read_flash(TABLE_OFFSET, SECTOR, work / 'table.bin')
    changed = [next((p.label for p in table if p.offset <= start < p.end), 'no partition') + ' ' + span(start, end)
               for (start, end), equal in zip(areas, same) if not equal]
    message = 'other areas changed since the backup, nothing more was written: ' + ', '.join(changed)
    try:
        parse_table(raw, backup.size)
    except Refuse:
        raise Refuse(f'{message}. The partition table is damaged too. This tool cannot repair the board safely. '
                     'Keep all backups and ask the maintainer') from None
    raise Refuse(f'{message}. This is normal if a firmware ran in between. Make a new backup and use it with '
                 'flash or restore')


def write_steps(writes):
    """Order of writing: the first app sector is erased first and written last.

    An app without its first sector cannot start. So after a power cut no half-written firmware
    runs and changes saved settings, and recovery can prove that they are untouched.
    """
    boot, table, app = writes
    steps = [[(app.offset, b'\xff' * SECTOR)], [(boot.offset, boot.data), (table.offset, table.data)]]
    if len(app.data) > SECTOR:
        steps[1].insert(0, (app.offset + SECTOR, app.data[SECTOR:]))
    steps[1].append((app.offset, app.data[:SECTOR]))
    return steps


def check_revisions(board, writes):
    """Before the first write: esptool only checks this after the old app was made unusable."""
    boot, _, app = writes
    check_revision(boot.data, board.revision, 'bootloader')
    check_revision(app.data, board.revision, 'app')


def carry_out(board, backup, writes):
    """Write, prove the whole flash, and try once more by itself if the connection failed."""
    with work_folder() as work:
        steps = []
        for number, step in enumerate(write_steps(writes)):
            steps.append([(offset, work / f'{number}-{offset}.bin') for offset, _ in step])
            for (_, data), (_, path) in zip(step, steps[-1]):
                write_private(path, data)
        write_private(work / 'expected.bin', apply_writes(backup.image, writes))
        print('Writing. Do not unplug the board.')
        for last in (False, True):
            try:
                for files in steps:
                    board.write(files)
                if not board.equals(work / 'expected.bin'):
                    raise Refuse('the flash is not as expected after writing')
                break
            except Refuse as error:
                if last:
                    raise
                print(f'The write did not finish: {error}.\nChecking the board, then trying once more.')
                time.sleep(3)  # USB needs a moment after a loose contact
                check_outside(board, backup, writes)
    forget_plans(board)


def write_board(board, backup, table, writes, action):
    """Write an approved plan. `backup` must be equal to the whole flash right before the write."""
    approve(backup, table, writes)
    need_space(3 * backup.size)
    board.inspect()
    backup.check_board(board)
    check_revisions(board, writes)
    confirm(f'{action} {backup.chip.name}')
    print('Checking the board again.')
    board.inspect()
    backup.check_board(board)
    if not board.equals(backup.path):
        raise Refuse('the board changed after this backup')
    save_plan(backup, writes)
    carry_out(board, backup, writes)


def recover(board, backup, new):
    """Finish an interrupted write, or put the content of the backup back into the same areas."""
    planned = load_plan(backup)
    writes = planned if new else tuple(Write(w.name, w.offset, backup.image[w.offset:w.end]) for w in planned)
    need_space(3 * backup.size)
    board.inspect()
    backup.check_board(board)
    check_revisions(board, writes)
    with work_folder() as work:
        files = []
        for number, w in enumerate(writes):
            write_private(work / f'{number}.bin', w.data)
            files.append((w.offset, work / f'{number}.bin'))
        complete = all(board.compare(files))
    if complete:
        print('These areas are complete already. Nothing was written, other areas were not compared.')
        forget_plans(board)
        return
    check_outside(board, backup, planned)
    print('Saved settings, the outbox and all other areas are equal to the backup.')
    show_writes(writes)
    confirm(f'RECOVER {backup.chip.name}')
    check_outside(board, backup, planned)
    carry_out(board, backup, writes)


# --- commands ---------------------------------------------------------------------------------


def run(args):
    os.umask(0o077)
    prepare_root()

    def board():
        return Board(args.esptool, args.port, args.baud)

    if args.command == 'inspect':
        b = board()
        b.inspect()
        print(f'Chip: {b.chip.name}, flash: {b.size >> 20} MiB, secure boot: off, flash encryption: off')
        with work_folder() as work:
            raw = b.read_flash(TABLE_OFFSET, SECTOR, work / 'table.bin')
        show_table('Layout on the board:', parse_table(raw, b.size))
        print('Done. Nothing was written.')
    elif args.command == 'backup':
        saved = make_backup(board())
        print(f'Backup {saved.name} is complete and equal to the board.\nSHA-256 {saved.digest}')
        print('It contains passwords. Do not share it. Leave the board connected for the next step.')
    elif args.command == 'verify':
        saved = Backup(args.backup)
        print(f'Backup {saved.name}: {saved.chip.name}, {saved.size} bytes, SHA-256 {saved.digest}')
        if args.port:
            b = board()
            b.inspect()
            saved.check_board(b)
            if not b.equals(saved.path):
                raise Refuse('the file is good, but the board changed after this backup')
            print('The backup is equal to the connected board.')
        else:
            print('The file is complete and unchanged.')
    elif args.command == 'compare':
        saved = Backup(args.backup)
        approve(saved, *plan_from_build(args.build, saved.chip, saved.size))
        print('SAFE to flash. Nothing was written.')
    elif args.command == 'flash':
        saved = Backup(args.backup)
        write_board(board(), saved, *plan_from_build(args.build, saved.chip, saved.size), 'FLASH')
        print('Done and checked. The test firmware starts when you unplug the board and plug it in again.')
    elif args.command == 'recover':
        recover(board(), Backup(args.backup), args.to == 'new')
        print('Done. Unplug the board and plug it in again to start it.')
    else:
        original, saved = Backup(args.original), Backup(args.backup)
        b = board()
        b.inspect()
        original.check_board(b)
        write_board(b, saved, *plan_from_original(original), 'RESTORE')
        print('Done and checked. The original firmware starts when you unplug the board and plug it in again.')


def parse_args(argv):
    core = Path(os.environ.get('PLATFORMIO_CORE_DIR', Path.home() / '.platformio'))
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    commands = parser.add_subparsers(dest='command', required=True)

    def add(name, text, port=True, **options):
        p = commands.add_parser(name, help=text, description=text, allow_abbrev=False)
        for option, about in options.items():
            p.add_argument('--' + option, required=True, help=about)
        if port is not None:
            p.add_argument('--port', required=port, help='serial port of the board, for example /dev/cu.usbserial-10')
            p.add_argument('--baud', type=int, choices=(115200, 230400, 460800, 921600), default=115200)
            p.add_argument('--esptool', type=Path, default=core / 'packages' / 'tool-esptool' / 'esptool')

    backup, build = 'name printed by the backup step', 'PlatformIO build folder'
    add('inspect', 'show chip, flash size, security state and layout')
    add('backup', 'save the whole flash and check the copy')
    add('verify', 'check a backup file, and with --port also the board', port=False, backup=backup)
    add('compare', 'check if a build can be written safely, without a board', port=None, build=build, backup=backup)
    add('flash', 'write a test build after all checks and a typed confirmation', build=build, backup=backup)
    add('restore', 'write the original bootloader, layout and app back', original='name of the first backup',
        backup='name of a new backup of the board as it is now')
    add('recover', 'repair the board after an interrupted flash or restore',
        backup='name of the backup that was used for the interrupted write')
    commands.choices['recover'].add_argument('--to', required=True, choices=('new', 'old'),
                                             help='new: finish the write, old: put the content of the backup back')
    return parser.parse_args(argv)


def main(argv=None):
    try:
        run(parse_args(argv))
        return 0
    except Refuse as error:
        print(f'STOPPED: {error}.', file=sys.stderr)
    except KeyboardInterrupt:
        print('\nSTOPPED by you.', file=sys.stderr)
    for name in unfinished():
        print(f'A write with backup {name} was not finished. If this is that board, see "After a power cut"\n'
              f'in the README and use: recover --backup {name}', file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
