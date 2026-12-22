"""Board backup and flash guard, with synthetic images and a fake esptool. No board is needed."""
import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'flash'))
import board as tool  # noqa: E402
import layout  # noqa: E402
from tests.flash_tools import fake_esptool  # noqa: E402

FAKE = Path(__file__).with_name('fake_esptool.py')
MIB = 1 << 20
MAC, OTHER_MAC = '02:00:00:00:00:01', '02:00:00:00:00:02'
SECRET = b'synthetic-wifi-password'
NVS = ('nvs', 1, 2, 0x9000, 0x6000)
PHY = ('phy_init', 1, 1, 0xF000, 0x1000)
OUTBOX = ('kumi_outbox', 1, 0x40, 0x210000, 0x20000)
OLD = [NVS, PHY, ('factory', 0, 0, 0x10000, 0x100000)]
NEW = [NVS, PHY, ('factory', 0, 0, 0x10000, 0x200000), OUTBOX]
CONFIG = {'PARTITION_TABLE_OFFSET': 0x8000, 'SECURE_BOOT': False, 'SECURE_FLASH_ENC_ENABLED': False}


def table_bytes(entries):
    raw = b''.join(struct.pack('<HBBII16sI', 0x50AA, kind, sub, offset, size, name.encode(), 0)
                   for name, kind, sub, offset, size in entries)
    raw += b'\xeb\xeb' + b'\xff' * 14 + hashlib.md5(raw).digest()
    return raw.ljust(0xC00, b'\xff')


def app_image(chip_id, size_code=0x20, fill=b'app', length=9000, revisions=(0, 0, 0)):
    body = (fill * length)[:length & ~3]
    data = struct.pack('<BBBBI', 0xE9, 1, 2, size_code, 0x40080000) + bytes(4) + struct.pack('<H', chip_id)
    data += struct.pack('<BHH', *revisions) + bytes(4) + b'\x01' + struct.pack('<II', 0x3F400020, len(body)) + body
    checksum = 0xEF
    for byte in body:
        checksum ^= byte
    data += bytes(15 - len(data) % 16) + bytes([checksum])
    return data + hashlib.sha256(data).digest()


def record(key, state, sequence, payload=b'{}'):
    body = struct.pack('<QBBH', sequence, state, len(key), len(payload)) + b'\xff' * 4
    body += key.ljust(36, b'\xff') + payload
    return (b'OBX2' + struct.pack('<I', zlib.crc32(body)) + body).ljust(1023, b'\xff') + b'\xc3'


def outbox(*slots, second=()):
    def bank(items, generation):
        number = struct.pack('<I', generation)
        head = b'KBN2' + number + struct.pack('<I', zlib.crc32(number)) + b'\xc3\0\0\0'
        return (head + b''.join(items)).ljust(0x10000, b'\xff')
    return bank(slots, 1) + (bank(second, 2) if second else b'\xff' * 0x10000)


def otadata(sequence, state=0xFFFFFFFF):
    number = struct.pack('<I', sequence)
    return number + b'\xff' * 20 + struct.pack('<II', state, zlib.crc32(number, 0xFFFFFFFF))


class Lab(unittest.TestCase):
    """A temporary repository folder with a fake esptool, one simulated board and one build."""

    chip, size, boot = 'ESP32', 4 * MIB, 0x1000
    own_process = False

    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.home = Path(folder.name).resolve()
        self.repo = self.home / 'repo'
        self.repo.mkdir()
        subprocess.run(['git', 'init', '-q', str(self.repo)], check=True)
        (self.repo / '.gitignore').write_text('.local/\n')
        self.esptool = Path(shutil.copy(FAKE, self.home / 'esptool'))
        self.esptool.chmod(0o755)
        self.backups = self.repo / '.local' / 'board-backups'
        for name, value in (('REPO', self.repo), ('BACKUPS', self.backups)):
            patch = mock.patch.object(tool, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        patches = [mock.patch.object(tool.time, 'sleep')]
        if not self.own_process:
            patches += [mock.patch.object(tool.Board, '_call', self.call_fake), mock.patch.object(tool, 'sync')]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)
        self.addCleanup(os.umask, os.umask(0o022))
        self.chip_id = layout.CHIPS[self.chip].image_id
        self.size_code = 0x20 if self.size == 4 * MIB else 0x30
        self.state(version='5.4.0', chip=self.chip, mac=MAC, size=f'{self.size // MIB}MB', words={})
        self.set_flash(self.old_flash())
        self.build = self.home / 'build'
        self.make_build()

    def call_fake(self, args):
        out = io.StringIO()
        code = 0
        with contextlib.redirect_stdout(out):
            try:
                fake_esptool.main(list(args), self.home)
            except SystemExit as stop:
                code = stop.code
        if isinstance(code, str):
            raise AssertionError(code)
        return subprocess.CompletedProcess(args, code, out.getvalue())

    def state(self, **changes):
        path = self.home / 'state.json'
        state = json.loads(path.read_text()) if path.exists() else {}
        path.write_text(json.dumps({**state, **changes}))

    def old_flash(self, entries=OLD, **contents):
        flash = bytearray(b'\xff' * self.size)

        def put(offset, data):
            flash[offset:offset + len(data)] = data
        put(self.boot, app_image(self.chip_id, self.size_code, b'old boot'))
        put(0x8000, table_bytes(entries))
        put(0x9000, SECRET)
        put(0xF000, b'phy')
        put(0x10000, app_image(self.chip_id, self.size_code, b'old app', 50000))
        for offset, data in contents.items():
            put(int(offset[1:], 16), data)
        return bytes(flash)

    def set_flash(self, data):
        (self.home / 'flash.img').write_bytes(data)

    def flash(self):
        return (self.home / 'flash.img').read_bytes()

    def make_build(self, entries=NEW, chip_id=None, size_code=None, length=20000, **config):
        chip_id = self.chip_id if chip_id is None else chip_id
        (self.build / 'config').mkdir(parents=True, exist_ok=True)
        target = layout.CHIPS[self.chip].target
        (self.build / 'config' / 'sdkconfig.json').write_text(json.dumps({'IDF_TARGET': target, **CONFIG, **config}))
        code = size_code or self.size_code
        (self.build / 'bootloader.bin').write_bytes(app_image(chip_id, code, b'new boot'))
        (self.build / 'partitions.bin').write_bytes(table_bytes(entries))
        (self.build / 'firmware.bin').write_bytes(app_image(chip_id, code, b'new app', length))

    def run_tool(self, *args, typed=None):
        if args[0] not in ('compare', 'verify') or '--port' in args:
            args = (*args, *(() if '--port' in args else ('--port', '/dev/null-board')), '--esptool', str(self.esptool))
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out), \
                mock.patch('builtins.input', side_effect=[typed]), \
                mock.patch.object(tool.sys, 'stdin', mock.Mock(isatty=lambda: typed is not None)):
            code = tool.main(list(args))
        text = out.getvalue()
        for private in (MAC, OTHER_MAC, MAC.replace(':', ''), SECRET.decode()):
            self.assertNotIn(private, text)
        return code, text

    def backup(self):
        # One second passes between two backups.
        self.clock = getattr(self, 'clock', 0) + 1
        stamp = f'20260101-{self.clock:06}'
        with mock.patch.object(tool.time, 'strftime', return_value=stamp):
            code, text = self.run_tool('backup')
        self.assertEqual(code, 0, text)
        return f'{layout.CHIPS[self.chip].target}-{stamp}'

    def saved(self):
        return sorted(p.name for p in self.backups.glob('esp32*') if p.is_dir()) if self.backups.exists() else []

    def calls(self):
        path = self.home / 'calls.jsonl'
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    def writes(self):
        return [call for call in self.calls() if 'write-flash' in call]

    def refused(self, reason, *args, typed=None):
        """The command stops with this reason, writes nothing to the board and leaves no work files."""
        before = self.flash()
        code, text = self.run_tool(*args, typed=typed)
        self.assertEqual(code, 1, text)
        self.assertIn(reason, text)
        self.assertEqual(self.writes(), [])
        self.assertEqual(self.flash(), before)
        self.assertEqual(list(self.backups.glob('.work-*')) if self.backups.exists() else [], [])
        return text

    def flash_args(self, name):
        return 'flash', '--build', str(self.build), '--backup', name


class ReadOnlySteps(Lab):
    own_process = True

    def test_inspect_only_reads(self):
        before = self.flash()
        code, text = self.run_tool('inspect')
        self.assertEqual(code, 0, text)
        self.assertIn(f'Chip: {self.chip}, flash: {self.size // MIB} MiB', text)
        self.assertIn('0x009000-0x00f000', text)
        self.assertEqual(self.flash(), before)
        for call in self.calls():
            self.assertIn(call[10], tool.READ_COMMANDS)

    def test_backup_is_private_complete_and_verified(self):
        name = self.backup()
        folder = self.backups / name
        self.assertEqual((folder / 'flash.bin').read_bytes(), self.flash())
        for path in (self.backups, folder):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o700)
        for path in folder.iterdir():
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        self.assertNotIn(MAC, (folder / 'backup.json').read_text())
        self.assertEqual([c[10] for c in self.calls()][-2:], ['read-flash', 'verify-flash'])
        self.assertEqual(self.run_tool('verify', '--backup', name)[0], 0)
        self.assertEqual(self.run_tool('verify', '--backup', name, '--port', 'x')[0], 0)
        self.assertEqual(self.writes(), [])

    def test_bad_reads_leave_no_backup(self):
        for change, reason in (({'read_limit': 0x3000}, 'cut off'), ({'fail': ['read-flash']}, 'read-flash failed'),
                               ({'events': {'verify-flash': {'flash': {'40960': 1}}}}, 'differs from the board')):
            with self.subTest(reason):
                self.state(read_limit=None, fail=[], events={})
                self.state(**change)
                code, text = self.run_tool('backup')
                self.assertEqual((code, self.saved()), (1, []), text)
                self.assertIn(reason, text)
                self.assertEqual(list(self.backups.glob('.work-*')), [])

    def test_low_disk_space(self):
        with mock.patch.object(tool.shutil, 'disk_usage', return_value=mock.Mock(free=self.size)):
            self.refused('not enough disk space', 'backup')
        self.assertEqual(self.saved(), [])
        name = self.backup()
        with mock.patch.object(tool.shutil, 'disk_usage', return_value=mock.Mock(free=self.size)):
            self.refused('not enough disk space', *self.flash_args(name), typed=f'FLASH {self.chip}')

    def test_changed_backups_are_refused(self):
        name = self.backup()
        path = self.backups / name / 'flash.bin'
        good = path.read_bytes()
        path.write_bytes(good[:-1])
        self.refused('cut off', *self.flash_args(name), typed=f'FLASH {self.chip}')
        path.write_bytes(good[:-1] + b'\0')
        self.refused('wrong SHA-256', *self.flash_args(name), typed=f'FLASH {self.chip}')
        path.write_bytes(good)
        path.chmod(0o644)
        self.refused('permissions', 'verify', '--backup', name)
        path.chmod(0o600)
        (self.backups / name / 'backup.json').write_text('{}')
        self.refused('damaged', 'verify', '--backup', name)
        (self.backups / name / 'backup.json').unlink()
        self.refused('not complete', 'verify', '--backup', name)
        self.refused('not a backup name', 'verify', '--backup', '../x')

    def test_folder_must_stay_ignored_and_inside(self):
        (self.repo / '.gitignore').write_text('')
        self.refused('git does not ignore', 'backup')
        (self.repo / '.gitignore').write_text('.local\n')
        outside = self.home / 'outside'
        outside.mkdir()
        (self.repo / '.local').symlink_to(outside)
        self.refused('real folder', 'backup')
        self.assertEqual(list(outside.iterdir()), [])

    def test_esptool_version_and_settings(self):
        self.state(version='5.5.0')
        self.refused('only works with esptool v5.4.0', 'inspect')
        self.assertEqual(self.calls(), [])
        self.state(version='5.4.0')
        with mock.patch.dict(os.environ, ESPTOOL_AFTER='hard-reset', ESPTOOL_FS='detect'), \
                mock.patch.object(tool.subprocess, 'run', wraps=subprocess.run) as run:
            self.assertEqual(self.run_tool('inspect')[0], 0)
        for call in run.call_args_list:
            env = call.kwargs.get('env')
            if env:
                self.assertEqual([k for k in env if k.startswith('ESPTOOL')], ['ESPTOOL_CFGFILE'])

    def test_protected_or_unknown_chips(self):
        for change, reason in self.protected():
            with self.subTest(change):
                self.state(words={}, flags=0, crypt=0)
                name = self.backup()
                self.state(**change)
                self.refused(reason, 'inspect')
                self.refused(reason, *self.flash_args(name), typed=f'FLASH {self.chip}')
        self.state(chip='ESP32-C3', flags=0)
        self.refused('only ESP32 and ESP32-S3', 'inspect')

    def protected(self):
        return (({'words': {'0x3ff5a000': 1 << 20}}, 'flash encryption'),
                ({'words': {'0x3ff5a000': 3 << 25}}, 'flash encryption'),
                ({'words': {'0x3ff5a018': 1 << 4}}, 'secure boot'),
                ({'words': {'0x3ff5a018': 1 << 5}}, 'secure boot'))

    def test_only_expected_commands_exist(self):
        source = (ROOT / 'tools' / 'flash' / 'board.py').read_text()
        for word in ('erase-flash', 'erase-region', 'erase_flash', 'erase_region', '--erase-all', '--force', "'-e'",
                     'hard-reset\''):
            self.assertNotIn(word, source)
        self.assertEqual(source.count("'write-flash'"), 1)
        self.assertEqual(source.count('.write(files)'), 1)
        with self.assertRaises(layout.Refuse):
            tool.Board.read(mock.Mock(), 'write-flash')


class ReadOnlyStepsS3(ReadOnlySteps):
    chip, size, boot = 'ESP32-S3', 8 * MIB, 0x0

    def protected(self):
        return (({'crypt': 1}, 'flash encryption'), ({'crypt': 3}, 'flash encryption'), ({'flags': 1}, 'secure boot'),
                ({'flags': 4}, 'secure download mode'))


class FlashSteps(Lab):
    def test_flash_and_restore(self):
        original_flash = self.flash()
        first = self.backup()
        code, text = self.run_tool('compare', '--build', str(self.build), '--backup', first)
        self.assertEqual(code, 0, text)
        self.assertIn('SAFE', text)
        self.assertEqual(self.writes(), [])

        code, text = self.run_tool(*self.flash_args(first), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)
        flash = self.flash()
        for offset, name in ((self.boot, 'bootloader.bin'), (0x8000, 'partitions.bin'), (0x10000, 'firmware.bin')):
            data = (self.build / name).read_bytes()
            self.assertEqual(flash[offset:offset + len(data)], data)
        self.assertEqual(flash[0x9000:0x10000], original_flash[0x9000:0x10000])
        self.assertEqual([c[10] for c in self.calls()][-4:], ['verify-flash', 'write-flash', 'write-flash',
                                                              'verify-flash'])
        self.assertEqual([c[c.index('--after') + 1] for c in self.calls()], ['no-reset-stub'] * len(self.calls()))

        # The test firmware ran: it changed its settings and delivered one record.
        changed = bytearray(flash)
        changed[0xA000:0xA004] = b'test'
        changed[0x210000:0x230000] = outbox(record(b'a', 1, 1), record(b'a', 2, 1))
        self.set_flash(bytes(changed))
        self.refused_after_write('changed after this backup', *self.flash_args(first), typed=f'FLASH {self.chip}')
        second = self.backup()
        code, text = self.run_tool('restore', '--original', first, '--backup', second, typed=f'RESTORE {self.chip}')
        self.assertEqual(code, 0, text)
        flash = self.flash()
        self.assertEqual(flash[self.boot:0x9000], original_flash[self.boot:0x9000])
        self.assertEqual(flash[0x10000:0x10000 + 50000], original_flash[0x10000:0x10000 + 50000])
        self.assertEqual(flash[0x9000:0x10000], bytes(changed[0x9000:0x10000]))
        self.assertEqual(flash[0x210000:], bytes(changed[0x210000:]))

        # The original is running again. The empty outbox that stayed does not block the next test.
        third = self.backup()
        code, text = self.run_tool(*self.flash_args(third), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)

    def refused_after_write(self, reason, *args, typed):
        count, before = len(self.writes()), self.flash()
        code, text = self.run_tool(*args, typed=typed)
        self.assertEqual((code, len(self.writes()), self.flash()), (1, count, before), text)
        self.assertIn(reason, text)

    def test_needs_a_person(self):
        name = self.backup()
        self.refused('a person must type', *self.flash_args(name))
        for typed in ('', 'yes', 'FLASH', f'flash {self.chip}', f'RESTORE {self.chip}'):
            self.refused('was not typed', *self.flash_args(name), typed=typed)
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            tool.main(['flash', '--build', str(self.build), '--port', 'x', '--yes'])

    def test_other_board_or_changed_board(self):
        name, phrase = self.backup(), f'FLASH {self.chip}'
        self.state(mac=OTHER_MAC)
        self.refused('another board of the same type', *self.flash_args(name), typed=phrase)
        self.refused('another board of the same type', 'verify', '--backup', name, '--port', 'x')
        self.state(mac=MAC, size='16MB')
        self.refused('flash size of the board and the backup differ', *self.flash_args(name), typed=phrase)
        other = 'ESP32-S3' if self.chip == 'ESP32' else 'ESP32'
        self.state(chip=other, size=f'{self.size // MIB}MB')
        self.refused(f'the connected board is an {other}', *self.flash_args(name), typed=phrase)
        # Another board is connected while the person types.
        self.state(chip=self.chip, events={'verify-flash': {'state': {'mac': OTHER_MAC}}})
        self.refused('another board was connected', *self.flash_args(name), typed=phrase)
        self.state(events={})
        changed = bytearray(self.flash())
        changed[0x9100] ^= 1
        self.set_flash(bytes(changed))
        self.refused('the board changed after this backup', *self.flash_args(name), typed=phrase)

    def test_restore_needs_the_same_board(self):
        first = self.backup()
        self.state(mac=OTHER_MAC)
        second = self.backup()
        self.refused('another board', 'restore', '--original', first, '--backup', second,
                     typed=f'RESTORE {self.chip}')

    def test_wrong_result_is_reported(self):
        name = self.backup()
        self.state(damage=0x9000)
        code, text = self.run_tool(*self.flash_args(name), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 1)
        self.assertIn('other areas changed since the backup, nothing more was written: nvs 0x009000-0x00f000', text)
        self.assertEqual(len(self.writes()), 2)

    def test_chip_revision_is_checked_before_any_write(self):
        name = self.backup()
        for file, what in (('bootloader.bin', 'bootloader'), ('firmware.bin', 'app')):
            for revisions, good, bad in (((0, 301, 0xFFFF), 'v3.1', 'v3.0'), ((0, 0, 199), 'v1.99', 'v2.0'),
                                         ((3, 0, 0), 'v3.0', 'v2.99'), ((3, 0, 0xFFFF), 'v3.0', 'v2.99')):
                with self.subTest(what, revisions=revisions):
                    self.make_build()
                    (self.build / file).write_bytes(app_image(self.chip_id, self.size_code, revisions=revisions))
                    before = self.flash()
                    self.state(revision=bad)
                    code, text = self.run_tool(*self.flash_args(name), typed=f'FLASH {self.chip}')
                    self.assertEqual((code, self.flash()), (1, before), text)
                    self.assertIn(f'the {what} does not run on this chip revision, {bad}', text)
                    self.assertEqual(self.writes(), [])
                    self.state(revision=good)
                    code, text = self.run_tool(*self.flash_args(name), typed='no')
                    self.assertIn('the confirmation was not typed', text)
        self.state(revision='unknown')
        code, text = self.run_tool('inspect')
        self.assertEqual(code, 1)
        self.assertIn('the chip revision could not be read', text)

    def test_builds_that_do_not_fit_the_board(self):
        name = self.backup()
        wrong = 9 if self.chip_id == 0 else 0
        for change, reason in (
                ({'chip_id': wrong}, 'another chip'), ({'IDF_TARGET': 'esp32c3'}, 'the build is for esp32c3'),
                ({'size_code': 0x40}, 'another flash size'), ({'SECURE_BOOT': True}, 'lock the board'),
                ({'SECURE_FLASH_ENC_ENABLED': True}, 'lock the board'), ({'NVS_ENCRYPTION': True}, 'lock the board'),
                ({'BOOTLOADER_APP_ANTI_ROLLBACK': True}, 'lock the board'),
                ({'PARTITION_TABLE_OFFSET': 0x10000}, 'unknown place'),
                ({'entries': [NVS, ('ota_0', 0, 16, 0x10000, 0x100000)]}, 'one factory app')):
            with self.subTest(change):
                self.make_build(**change)
                self.refused(reason, *self.flash_args(name), typed=f'FLASH {self.chip}')
        self.make_build()
        app = (self.build / 'firmware.bin').read_bytes()
        for data, reason in ((app[:-40], 'cut off'), (app[:200] + b'\0' + app[201:], 'damaged')):
            (self.build / 'firmware.bin').write_bytes(data)
            self.refused(reason, *self.flash_args(name), typed=f'FLASH {self.chip}')
        (self.build / 'firmware.bin').unlink()
        self.refused('firmware.bin is missing', *self.flash_args(name), typed=f'FLASH {self.chip}')


class FlashStepsS3(FlashSteps):
    chip, size, boot = 'ESP32-S3', 8 * MIB, 0x0


class Recovery(Lab):
    """Power cuts and unplugged cables while the tool writes."""

    def setUp(self):
        super().setUp()
        self.outbox = outbox(record(b'a', 1, 5))
        self.old = self.old_flash(NEW, x210000=self.outbox)
        self.set_flash(self.old)
        self.name = self.backup()
        self.writes_new = tool.plan_from_build(self.build, layout.CHIPS[self.chip], self.size)[1]
        self.new = layout.apply_writes(self.old, self.writes_new)
        self.total = sum(len(w.data) for w in self.writes_new) // 4096 + 1

    def cut(self, sector, how, unplug=True):
        """Run flash, stop at this sector, and return the output. The board is then connected again."""
        self.state(tear=[sector, how, unplug], sectors=0)
        code, text = self.run_tool(*self.flash_args(self.name), typed=f'FLASH {self.chip}')
        self.state(unplugged=False)
        return code, text

    def recover(self, to, typed=None):
        return self.run_tool('recover', '--backup', self.name, '--to', to, '--port', 'x',
                             typed=typed or f'RECOVER {self.chip}')

    def assert_saved_data(self, flash):
        self.assertEqual(flash[0x9000:0x10000], self.old[0x9000:0x10000])
        self.assertEqual(flash[0x210000:], self.old[0x210000:])

    def can_start(self, flash):
        try:
            layout.image_length(flash[0x10000:0x210000], layout.CHIPS[self.chip], 'app')
        except layout.Refuse:
            return False
        return True

    def test_every_sector_forward_and_back(self):
        plan, damaged = self.backups / self.name / 'plan', 0
        for sector in range(self.total):
            for how in ('before', 'erasing', 'writing'):
                with self.subTest(sector=sector, how=how):
                    self.set_flash(self.old)
                    code, text = self.cut(sector, how)
                    self.assertEqual(code, 1, text)
                    self.assertIn(f'recover --backup {self.name}', text)
                    torn = self.flash()
                    self.assert_saved_data(torn)
                    self.assertEqual(self.can_start(torn), torn == self.old)
                    try:
                        layout.parse_table(torn[0x8000:0x9000], self.size)
                    except layout.Refuse:
                        damaged += 1
                        self.assertIn('STOPPED: ', self.run_tool('inspect')[1])
                    kept = self.home / 'plan'
                    shutil.copytree(plan, kept)
                    for to, expected in (('new', self.new), ('old', self.old)):
                        self.set_flash(torn)
                        if not plan.exists():
                            shutil.copytree(kept, plan)
                        code, text = self.recover(to)
                        self.assertEqual(code, 0, text)
                        self.assertEqual(self.flash(), expected)
                        self.assertFalse(plan.exists())
                    shutil.rmtree(kept)
        self.assertEqual(damaged, 2)  # the table sector, half erased and half written

    def test_recovery_can_be_interrupted_too(self):
        for first, second in (('new', 'old'), ('old', 'new')):
            for sector in range(self.total + 5):
                with self.subTest(first=first, sector=sector):
                    self.set_flash(self.old)
                    self.cut(self.total - 2, 'writing')
                    self.state(tear=[sector, 'writing', True], sectors=0)
                    code, text = self.recover(first)
                    self.state(unplugged=False, tear=None)
                    self.assert_saved_data(self.flash())
                    if code:
                        self.assertFalse(self.can_start(self.flash()))
                        code, text = self.recover(second)
                        self.assertEqual(code, 0, text)
                        self.assertEqual(self.flash(), self.new if second == 'new' else self.old)
                    else:
                        self.assertGreaterEqual(sector, self.total)

    def test_loose_contact_is_repaired_in_the_same_command(self):
        for sector in (0, 1, self.total - 2, self.total - 1):
            self.set_flash(self.old)
            code, text = self.cut(sector, 'writing', unplug=False)
            self.assertEqual(code, 0, text)
            self.assertIn('trying once more', text)
            self.assertEqual(self.flash(), self.new)
            self.assertFalse((self.backups / self.name / 'plan').exists())

    def test_retry_needs_the_same_board(self):
        self.cut(3, 'writing')
        torn = self.flash()
        self.state(mac=OTHER_MAC)
        code, text = self.recover('new')
        self.assertEqual((code, self.flash()), (1, torn))
        self.assertIn('another board of the same type', text)
        self.state(mac=MAC, words={'0x3ff5a018': 1 << 4}, flags=1)
        code, text = self.recover('new')
        self.assertEqual((code, self.flash()), (1, torn))
        self.assertIn('secure boot', text)

    def test_other_changes_stop_recovery(self):
        table_sector = self.total - 2
        for offset, label in ((0x9100, 'nvs'), (0xF800, 'phy_init'), (0x210100, 'kumi_outbox'),
                              (self.size - 1, 'no partition')):
            for sector, advice in ((table_sector, 'ask the maintainer'), (2, 'Make a new backup and use it')):
                with self.subTest(label, sector=sector):
                    self.set_flash(self.old)
                    self.cut(sector, 'writing')
                    changed = bytearray(self.flash())
                    changed[offset] ^= 1
                    self.set_flash(bytes(changed))
                    for to in ('new', 'old'):
                        code, text = self.recover(to)
                        self.assertEqual((code, self.flash()), (1, bytes(changed)), text)
                        self.assertIn(f'nothing more was written: {label} ', text)
                        self.assertIn(advice, text)
                    # Known before anybody is asked to type something.
                    code, text = self.run_tool('recover', '--backup', self.name, '--to', 'new')
                    self.assertIn('other areas changed', text)

    def test_change_while_the_person_types(self):
        self.cut(3, 'writing')
        torn = bytearray(self.flash())
        torn[0x9100] ^= 1

        def confirm(_):
            self.set_flash(bytes(torn))
        with mock.patch.object(tool, 'confirm', confirm):
            code, text = self.recover('new')
        self.assertEqual((code, self.flash()), (1, bytes(torn)), text)

    def test_settings_changed_by_a_firmware_use_a_new_backup(self):
        """The advice of the refusal works: new backup, then flash. Old plans are then forgotten."""
        self.cut(2, 'writing')
        changed = bytearray(self.flash())
        changed[0x9100] ^= 1
        self.set_flash(bytes(changed))
        self.assertEqual(self.recover('new')[0], 1)
        code, text = self.run_tool(*self.flash_args(self.backup()), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)
        self.assertEqual(self.flash()[0x9000:0x10000], bytes(changed[0x9000:0x10000]))
        self.assertEqual(tool.unfinished(), [])

    def test_unfinished_plan_of_another_board_is_kept(self):
        self.cut(3, 'writing')
        self.set_flash(self.old)
        self.state(mac=OTHER_MAC)
        code, text = self.run_tool(*self.flash_args(self.backup()), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)
        self.assertEqual(tool.unfinished(), [self.name])

    def test_unclear_comparison_is_refused(self):
        good, bad = ('Verification %s (digest matched).\n' % word for word in ('successful', 'failed'))
        for code, text in ((0, good), (0, good * 3), (2, good * 2), (0, good + bad), (2, ''), (0, '')):
            board = mock.Mock(_connected=lambda args: mock.Mock(returncode=code, stdout=text))
            with self.subTest(code=code, text=text), self.assertRaises(layout.Refuse):
                tool.Board.compare(board, [(0, 'a'), (4096, 'b')])

    def test_complete_write_is_recognized(self):
        """The cable failed after the last sector, so the new firmware started and saved settings."""
        self.cut(3, 'writing')
        flash = bytearray(self.new)
        flash[0x9100] ^= 1
        self.set_flash(bytes(flash))
        count = len(self.writes())
        code, text = self.recover('new')
        self.assertEqual((code, len(self.writes()), self.flash()), (0, count, bytes(flash)), text)
        self.assertIn('complete already', text)

    def test_recovery_needs_a_person_and_a_good_plan(self):
        code, text = self.recover('new')
        self.assertIn('no unfinished write', text)
        self.cut(3, 'writing')
        torn, plan = self.flash(), self.backups / self.name / 'plan'
        for path in (plan, *plan.iterdir()):
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o700 if path == plan else 0o600)
        self.assertIn('was not typed', self.recover('new', typed='yes')[1])
        info = json.loads((plan / 'plan.json').read_text())

        def damage(reason, **changes):
            (plan / 'plan.json').write_text(json.dumps({**info, **changes}))
            code, text = self.recover('new')
            self.assertEqual((code, self.flash()), (1, torn), text)
            self.assertIn(reason, text)
        damage('belongs to another backup', backup_sha256='0' * 64)
        damage('damaged', writes=info['writes'][:2])
        # A plan that was changed to write over saved settings, with a correct hash.
        app = (plan / '2.bin').read_bytes()
        damage('not safe', writes=[*info['writes'][:2], {**info['writes'][2], 'offset': 0x9000}])
        (plan / '2.bin').write_bytes(app[:-1] + b'x')
        damage('damaged')
        (plan / '2.bin').write_bytes(app)
        damage('damaged', writes=[{}] * 3)
        (plan / 'plan.json').write_text('x')
        self.assertIn('damaged', self.recover('new')[1])

    def test_plan_is_stored_before_the_first_write(self):
        seen, plan = [], self.backups / self.name / 'plan'
        tool.sync.reset_mock()

        def write(board, files):
            seen.append(tool.unfinished())
            synced = [call.args[0] for call in tool.sync.call_args_list]
            self.assertEqual(synced[:4] + synced[5:6], [synced[4] / f for f in ('0.bin', '1.bin', '2.bin', 'plan.json')]
                             + [plan.parent])
            raise KeyboardInterrupt
        with mock.patch.object(tool.Board, 'write', write):
            code, text = self.run_tool(*self.flash_args(self.name), typed=f'FLASH {self.chip}')
        self.assertEqual((code, seen), (1, [[self.name]]))
        self.assertIn(f'recover --backup {self.name}', text)
        # Nothing was written, so the same backup still works and replaces the stored plan.
        code, text = self.run_tool(*self.flash_args(self.name), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)

    def test_interrupted_restore(self):
        self.set_flash(self.old_flash())
        first = self.backup()
        original = self.flash()
        code, text = self.run_tool(*self.flash_args(first), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)
        self.name = self.backup()
        self.state(tear=[self.total + 9, 'erasing', True], sectors=0)
        code, text = self.run_tool('restore', '--original', first, '--backup', self.name,
                                   typed=f'RESTORE {self.chip}')
        self.assertEqual(code, 1, text)
        self.state(unplugged=False)
        code, text = self.recover('new')
        self.assertEqual(code, 0, text)
        self.assertEqual(self.flash(), original)


class RecoveryS3(Recovery):
    chip, size, boot = 'ESP32-S3', 8 * MIB, 0x0


class LayoutRules(Lab):
    def check_layout(self, reason, old=OLD, new=NEW, length=20000, **contents):
        """Flash refuses this layout before anything is asked or written."""
        self.set_flash(self.old_flash(old, **contents))
        self.make_build(new, length=length)
        name = self.backup()
        self.refused(reason, *self.flash_args(name), typed=f'FLASH {self.chip}')

    def test_saved_settings_must_not_move(self):
        factory = NEW[2]
        for name, entries, reason in (
                ('moved', [('nvs', 1, 2, 0xA000, 0x6000), factory], 'would move from 0x9000 to 0xa000'),
                ('smaller', [('nvs', 1, 2, 0x9000, 0x5000), factory], 'would change size'),
                ('larger', [('nvs', 1, 2, 0x9000, 0x7000), factory], 'would change size'),
                ('missing', [PHY, factory], 'are missing'),
                ('type', [('nvs', 1, 6, 0x9000, 0x6000), factory], 'would change type'),
                ('covered', [('nvs', 1, 2, 0xE000, 0x1000), ('data', 1, 6, 0x9000, 0x5000), factory],
                 'overlaps saved settings')):
            with self.subTest(name):
                self.check_layout(reason, new=entries)
        name = self.backup()
        self.refused('overlaps saved settings', 'compare', '--build', str(self.build), '--backup', name)
        with self.subTest('second settings area under the app'):
            self.check_layout('would overwrite saved settings (more)', length=0x110000,
                              old=[*OLD, ('more', 1, 2, 0x110000, 0x3000)])

    def test_other_data_must_not_be_overwritten(self):
        files = ('files', 1, 0x82, 0x110000, 0x10000)
        self.check_layout('overwrite existing data at 0x110000-0x111000 (files)', old=[*OLD, files],
                          length=0x110000, x110000=b'x')
        self.check_layout('take over files', old=[*OLD, files], x110000=b'x')
        self.check_layout('overwrite existing data at 0x110000-0x111000 (no partition)', length=0x110000,
                          x110000=b'x')
        self.check_layout('kumi_outbox would take over existing data', x220000=b'x')

    def test_unused_old_data_gives_a_note(self):
        self.set_flash(self.old_flash(x150000=b'x'))
        code, text = self.run_tool('compare', '--build', str(self.build), '--backup', self.backup())
        self.assertEqual(code, 0, text)
        self.assertIn('old data without a partition stays at 0x150000-0x151000', text)

    def test_damaged_tables_are_refused(self):
        good = table_bytes(OLD)
        for name, raw, reason in (('none', b'\xff' * 0xC00, 'no valid partition table'),
                                  ('changed', good[:4] + b'\1' + good[5:], 'wrong checksum'),
                                  ('no checksum', good[:96].ljust(0xC00, b'\xff'), 'no valid partition table'),
                                  ('extra', good[:0x200] + b'x' + good[0x201:], 'unknown data after'),
                                  ('overlap', table_bytes([NVS, ('app', 0, 0, 0x10000, MIB),
                                                           ('b', 1, 6, 0x20000, 0x1000)]), 'overlaps'),
                                  ('too big', table_bytes([NVS, ('app', 0, 0, 0x10000, 16 * MIB)]), 'does not fit'),
                                  ('low', table_bytes([('nvs', 1, 2, 0x8000, 0x6000)]), 'overlaps')):
            with self.subTest(name):
                self.check_layout(reason, x8000=raw)
        self.check_layout('overlaps another area',
                          new=[NVS, ('factory', 0, 0, 0x10000, 0x200000), ('kumi_outbox', 1, 0x40, 0x200000, 0x20000)])

    def test_app_must_fit(self):
        self.check_layout('does not fit in partition factory',
                          new=[NVS, PHY, ('factory', 0, 0, 0x10000, 0x10000)], length=0x18000)

    def test_ota_selection(self):
        ota = ('otadata', 1, 0, 0x210000, 0x2000)
        slots = [('ota_0', 0, 16, 0x220000, 0x40000), ('ota_1', 0, 17, 0x260000, 0x40000)]
        old, new = [*OLD, ota, *slots], [*NEW[:3], ota, *slots]
        # An active OTA slot: the board would start it and not the new factory app.
        self.check_layout('would start ota_1', old=old, new=new, x210000=otadata(2), x10000=b'\xff' * 60000)
        self.check_layout('overwrite existing data at 0x010000', old=old, new=new, x210000=otadata(1))
        for name, data in (('damaged', otadata(2)[:-1] + b'\0'), ('trial', otadata(2, 1))):
            with self.subTest(name):
                self.check_layout('OTA data is damaged or an update is not finished', old=old, new=new, x210000=data)
        self.set_flash(self.old_flash(old, x210000=otadata(2, 4)))
        self.make_build(new)
        code, text = self.run_tool(*self.flash_args(self.backup()), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)

    def test_ota_app_choice(self):
        table = [layout.Partition(*p) for p in (('ota_0', 0, 16, 0x10000, 0x10000), ('ota_1', 0, 17, 0x20000, 0x10000),
                                                ('otadata', 1, 0, 0x30000, 0x2000))]
        for first, second, label in ((b'', b'', 'ota_0'), (otadata(1), b'', 'ota_0'), (otadata(1), otadata(2), 'ota_1'),
                                     (otadata(3), otadata(2), 'ota_0'), (otadata(3), otadata(4, 3), 'ota_0')):
            flash = b'\xff' * 0x30000 + first.ljust(0x1000, b'\xff') + second.ljust(0x1000, b'\xff')
            self.assertEqual(layout.boot_app(table, flash).label, label)

    def test_unsent_records_are_kept_in_place(self):
        unsent, sent, again = record(b'a', 1, 5), record(b'a', 2, 5), record(b'a', 1, 6)
        for name, data, count in (
                ('pending', outbox(unsent), 1), ('queued again', outbox(unsent, sent, again), 1),
                ('two of three', outbox(unsent, sent, record(b'b', 1, 7), record(b'c', 1, 8)), 2),
                ('second bank', outbox(sent, second=[again]), 1), ('copied', outbox(unsent, second=[unsent]), 1),
                ('no header', outbox(unsent)[16:].rjust(0x20000, b'\xff'), 1)):
            with self.subTest(name):
                self.set_flash(self.old_flash(NEW, x210000=data))
                code, text = self.run_tool(*self.flash_args(self.backup()), typed=f'FLASH {self.chip}')
                self.assertEqual(code, 0, text)
                self.assertIn(f'{count} unsent records were found in the outbox (kumi_outbox). They are kept', text)
                self.assertEqual(self.flash()[0x210000:0x230000], data)

    def test_unsent_records_block_a_changed_outbox(self):
        data, blocked = outbox(record(b'a', 1, 5)), 'holds 1 unsent records, but the new layout moves'
        for name, entry in (('moved', ('kumi_outbox', 1, 0x40, 0x220000, 0x20000)),
                            ('smaller', ('kumi_outbox', 1, 0x40, 0x210000, 0x10000)),
                            ('larger', ('kumi_outbox', 1, 0x40, 0x210000, 0x40000)),
                            ('renamed', ('outbox', 1, 0x40, 0x210000, 0x20000)),
                            ('type', ('kumi_outbox', 1, 0x41, 0x210000, 0x20000)), ('missing', None)):
            with self.subTest(name):
                self.check_layout(blocked, old=NEW, new=[*NEW[:3], *([entry] if entry else [])], x210000=data)
        old = [*OLD, ('kumi_outbox', 1, 0x40, 0x110000, 0x20000)]
        self.check_layout(blocked, old=old, x110000=data)
        self.check_layout('writing the app would overwrite 1 unsent records', old=old, length=0x110000, x110000=data)

    def test_unreadable_outbox_is_refused(self):
        sent = record(b'a', 2, 5)
        for name, data in (('old format', b'KBNK'), ('half written', outbox(sent[:-1] + b'\xff')),
                           ('changed', outbox(sent[:60] + b'\0' + sent[61:])),
                           ('with a good record', outbox(record(b'b', 1, 6), sent[:60] + b'\0' + sent[61:]))):
            with self.subTest(name):
                self.check_layout('cannot read, so it may hold unsent records', old=NEW, x210000=data)

    def test_restore_and_unsent_records(self):
        """Restore keeps the outbox of today. It never brings back the one in the first backup."""
        old_data, new_data = outbox(record(b'old', 1, 1)), outbox(record(b'old', 1, 1), record(b'old', 2, 1),
                                                                  record(b'new', 1, 2))
        self.set_flash(self.old_flash(NEW, x210000=old_data))
        first = self.backup()
        self.set_flash(self.old_flash(NEW, x210000=new_data, x11000=b'test app was here'))
        second = self.backup()
        code, text = self.run_tool('restore', '--original', first, '--backup', second, typed=f'RESTORE {self.chip}')
        self.assertEqual(code, 0, text)
        self.assertIn('1 unsent records were found', text)
        self.assertEqual(self.flash()[0x210000:0x230000], new_data)

    def test_restore_to_a_layout_without_outbox(self):
        first = self.backup()
        self.set_flash(self.old_flash(NEW, x210000=outbox(record(b'a', 1, 1))))
        self.refused('holds 1 unsent records', 'restore', '--original', first, '--backup', self.backup(),
                     typed=f'RESTORE {self.chip}')

    def test_outbox_without_unsent_records(self):
        stats = bytes(24)
        stats = (b'TAT2' + struct.pack('<I', zlib.crc32(stats)) + stats).ljust(1023, b'\xff') + b'\xc3'
        data = outbox(stats, record(b'a', 1, 5), record(b'a', 2, 5), second=[record(b'a', 2, 5), record(b'a', 4, 5)])
        self.set_flash(self.old_flash(NEW, x210000=data))
        code, text = self.run_tool(*self.flash_args(self.backup()), typed=f'FLASH {self.chip}')
        self.assertEqual(code, 0, text)
        self.assertEqual(self.flash()[0x210000:0x230000], data)


if __name__ == '__main__':
    unittest.main()
