"""ACL file and account script. Needs no Docker, broker or network."""
import contextlib
import fcntl
import io
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import time
from unittest import TestCase
from unittest.mock import patch

from .support import DEPLOY, REPO, account, make_root, password, run

RELOAD = account.reload_broker  # run() replaces the module attribute
OBSERVATION = 'care/observation/v1/home/main/gateway/{}/device/{}'


def parse(text):
    """Every rule as (user, access, topic). Fails on anything the deployment does not use."""
    rules, user = [], None
    for line in text.splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        keyword, value = line.split(' ', 1)
        if keyword == 'user':
            user = value
        elif keyword == 'topic' and user and value.split(' ')[0] in ('read', 'write'):
            rules.append((user, *value.split(' ', 1)))
        else:
            raise AssertionError(f'Unexpected ACL line: {line}')
    return rules


class AclFile(TestCase):
    def test_exact_rules(self):
        self.assertEqual(parse((DEPLOY / 'acl').read_text()), [
            ('gateway-a', 'write', OBSERVATION.format('gateway-a', 'front-door')),
            ('gateway-b', 'write', OBSERVATION.format('gateway-b', 'front-door')),
            ('care-backend', 'read', OBSERVATION.format('+', '+')),
            ('care-backend', 'read', 'care/v1/home/main/device/+/event'),
        ])

    def test_topic_and_limits_match_the_firmware(self):
        header = (REPO / 'firmware/components/publisher/include/publisher.hpp').read_text()
        home, gateway, device = (re.search(rf'{name}\[\] = "(.*?)"', header)[1]
                                 for name in ('kTopicHome', 'kTopicGateway', 'kTopicDevice'))
        self.assertEqual(account.topic('gateway-a'), f'{home}main{gateway}gateway-a{device}front-door')
        limit = int(re.search(r'kMaxClientIdLen = (\d+)', header)[1])
        self.assertTrue(account.GATEWAY_ID.fullmatch('gateway-'.ljust(limit, 'x')))
        self.assertFalse(account.GATEWAY_ID.fullmatch('gateway-'.ljust(limit + 1, 'x')))

    def test_installer_needs_no_hermes_and_starts_no_broker(self):
        installer = (DEPLOY / 'install.sh').read_text()
        for text in ('hermes', 'door-sensor', 'compose up', 'docker start'):
            self.assertNotIn(text, installer)

    def test_only_the_board_listener_replaces_client_ids(self):
        lines = (DEPLOY / 'mosquitto.conf').read_text().splitlines()
        listeners = {}
        for line in lines:
            if line.startswith('listener '):
                options = listeners[line] = []
            elif listeners:
                options.append(line)
        self.assertEqual(list(listeners), [f'listener {account.PORT} 0.0.0.0',
                                           f'listener {account.BACKEND_PORT} 127.0.0.1'])
        boards, backend = listeners.values()
        self.assertIn('use_username_as_clientid true', boards)
        self.assertNotIn('use_username_as_clientid true', backend)
        self.assertIn('allow_anonymous false', lines)


class AccountScript(TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        make_root(self.root)
        self.passwords, self.acl = self.root / 'config/passwords', self.root / 'config/acl'

    def ok(self, *argv):
        code, printed = run(self.root, *argv)
        self.assertEqual(code, 0, printed)
        for path in (self.root / 'admin').glob('*.env'):
            self.assertNotIn(account.read_env(path)['MQTT_PASSWORD'], printed)
        return printed

    def refused(self, *argv):
        before = self.files()
        code, printed = run(self.root, *argv)
        self.assertEqual(code, 1)
        self.assertIn('Refused', printed)
        self.assertEqual(self.files(), before)

    def files(self):
        return {path: path.read_text() for path in self.root.rglob('*')
                if path.is_file() and path.suffix != '.lock'}

    def stored(self, gateway):
        return dict(line.split(':', 1) for line in self.passwords.read_text().splitlines())[gateway]

    def test_add_writes_a_private_file_and_keeps_other_accounts(self):
        backend = self.passwords.read_text()
        self.ok('add', 'gateway-a')
        credentials = self.root / 'admin/gateway-a.env'
        self.assertEqual(credentials.stat().st_mode & 0o777, 0o600)
        self.assertEqual(self.passwords.stat().st_mode & 0o777, 0o640)
        self.assertEqual(self.acl.stat().st_mode & 0o777, 0o640)
        self.assertTrue(self.passwords.read_text().startswith(backend))
        self.assertEqual(self.acl.read_text(), (DEPLOY / 'acl').read_text())
        env = account.read_env(credentials)
        self.assertEqual((env['MQTT_CLIENT_ID'], env['MQTT_USERNAME'], env['CARE_GATEWAY_ID']),
                         ('gateway-a',) * 3)
        self.assertRegex(env['MQTT_PASSWORD'], r'\A[0-9a-f]{64}\Z')
        self.assertTrue(account.matches(env['MQTT_PASSWORD'], self.stored('gateway-a')))
        self.assertNotIn(env['MQTT_PASSWORD'], self.passwords.read_text())

    def test_a_new_board_gets_one_exact_rule(self):
        self.ok('add', 'gateway-c')
        rules = parse(self.acl.read_text())
        self.assertEqual(rules[:-1], parse((DEPLOY / 'acl').read_text()))
        self.assertEqual(rules[-1], ('gateway-c', 'write', OBSERVATION.format('gateway-c', 'front-door')))
        self.ok('revoke', 'gateway-c')
        self.assertEqual(self.acl.read_text(), (DEPLOY / 'acl').read_text())

    def test_repeated_add_changes_nothing(self):
        self.ok('add', 'gateway-a')
        before = self.files()
        self.ok('add', 'gateway-a')
        self.assertEqual(self.files(), before)

    def test_rotate_replaces_only_its_own_password(self):
        self.ok('add', 'gateway-a')
        self.ok('add', 'gateway-b')
        old, other = password(self.root, 'gateway-a'), self.stored('gateway-b')
        self.ok('rotate', 'gateway-a')
        self.assertNotEqual(password(self.root, 'gateway-a'), old)
        self.assertFalse(account.matches(old, self.stored('gateway-a')))
        self.assertEqual(self.stored('gateway-b'), other)

    def test_revoke_removes_everything_and_can_be_repeated(self):
        backend = self.passwords.read_text()
        self.ok('add', 'gateway-a')
        for _ in range(2):
            self.ok('revoke', 'gateway-a')
            self.assertEqual(self.passwords.read_text(), backend)
            self.assertNotIn('gateway-a', self.acl.read_text())
            self.assertFalse((self.root / 'admin/gateway-a.env').exists())
        self.assertEqual(len(parse(self.acl.read_text())), 3)

    def test_other_accounts_and_bad_names_are_refused(self):
        for name in ('care-backend', 'door-sensor', 'care-observer', 'gateway-', 'gateway-A', 'gateway-+',
                     'gateway-a\n', 'gateway-a:x', 'gateway-a/x', '../gateway-a'):
            for action in ('add', 'rotate', 'revoke', 'check'):
                with self.subTest(name=name, action=action):
                    self.refused(action, name)

    def test_unclear_state_is_refused(self):
        self.refused('rotate', 'gateway-a')
        self.ok('add', 'gateway-a')
        env = self.root / 'admin/gateway-a.env'
        text = env.read_text()
        env.write_text(text.replace('MQTT_PASSWORD=', 'MQTT_PASSWORD=0'))
        self.refused('add', 'gateway-a')
        env.unlink()
        self.refused('add', 'gateway-a')
        self.ok('rotate', 'gateway-a')
        self.acl.write_text(self.acl.read_text().replace(
            'user gateway-b', 'topic read #\n\nuser gateway-b'))
        for action in ('add', 'rotate', 'revoke'):
            self.refused(action, 'gateway-a')

    def test_interrupted_change_can_be_repeated(self):
        self.ok('add', 'gateway-a')
        replace = os.replace
        for failing in ('gateway-a.env', 'acl', 'passwords'):
            with self.subTest(failing=failing):
                hashes = self.passwords.read_text()

                def fail(source, target):
                    if Path(target).name == failing:
                        raise OSError('disk')
                    replace(source, target)

                with patch.object(account.os, 'replace', fail), self.assertRaises(OSError):
                    run(self.root, 'rotate', 'gateway-a')
                self.assertEqual(self.passwords.read_text(), hashes)
                self.assertEqual(list(self.root.rglob('.*.next')), [])
                self.ok('rotate', 'gateway-a')
                self.ok('add', 'gateway-a')

    def test_only_one_change_at_a_time(self):
        with open(self.root / 'admin/gateway-account.lock', 'w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.refused('add', 'gateway-a')


class FetchAccount(TestCase):
    """fetch_account.sh with a stand-in for ssh."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.mac = Path(directory.name) / 'mac'
        vps = Path(directory.name) / 'vps'
        for path in (vps, self.mac / 'deploy/mosquitto', self.mac / '.local'):
            path.mkdir(parents=True)
        shutil.copy(DEPLOY / 'fetch_account.sh', self.mac / 'deploy/mosquitto')
        make_root(vps)
        self.assertEqual(run(vps, 'add', 'gateway-a')[0], 0)
        self.account = (vps / 'admin/gateway-a.env').read_text()
        self.secret = password(vps, 'gateway-a')
        self.file = self.mac / '.local/gateway-a.env'

    def fetch(self, body, exit_code=0, gateway='gateway-a'):
        bin_ = self.mac / 'bin'
        bin_.mkdir(exist_ok=True)
        # A terminal session mixes the sudo prompt and CR line ends into the output.
        sent = '[sudo] password for che: \nSorry, try again.\n' + body
        (bin_ / 'sent').write_bytes(sent.replace('\n', '\r\n').encode())
        (bin_ / 'ssh').write_text(
            f'#!/bin/sh\ntouch "{bin_}/called"\n'
            '[ "$*" = "-t kumi sudo cat /opt/kumi-care/mosquitto/admin/gateway-a.env" ] || exit 9\n'
            f'cat "{bin_}/sent"; exit {exit_code}\n')
        (bin_ / 'ssh').chmod(0o755)
        result = subprocess.run(['bash', self.mac / 'deploy/mosquitto/fetch_account.sh', gateway],
                                capture_output=True, text=True, cwd='/',
                                env={**os.environ, 'PATH': f'{bin_}:{os.environ["PATH"]}'})
        self.assertNotIn(self.secret[:20], result.stdout + result.stderr)
        # Nothing but the final file, whatever happened.
        self.assertLessEqual({path.name for path in (self.mac / '.local').iterdir()}, {'gateway-a.env'})
        return result.returncode

    def assert_saved(self):
        self.assertFalse(self.file.is_symlink())
        self.assertEqual(self.file.read_bytes(), self.account.encode())
        self.assertEqual(self.file.stat().st_mode & 0o777, 0o600)

    def test_saves_the_complete_account_in_a_private_file(self):
        self.assertEqual(self.fetch(self.account), 0)
        self.assert_saved()

    def test_replaces_an_open_file_or_a_link(self):
        self.file.write_text('old')
        self.file.chmod(0o644)
        self.assertEqual(self.fetch(self.account), 0)
        self.assert_saved()
        self.file.unlink()
        other = self.mac / 'other'
        other.write_text('other')
        other.chmod(0o666)
        self.file.symlink_to(other)
        self.assertEqual(self.fetch(self.account), 0)
        self.assert_saved()
        self.assertEqual(other.read_text(), 'other')

    def test_a_failure_keeps_the_previous_file_and_leaves_no_new_one(self):
        lines = self.account.splitlines(keepends=True)
        short = self.account.replace(self.secret, self.secret[:-1])
        cases = [('', 1), ('', 0), (self.account, 255), (short, 0), (self.account[20:], 0), (self.account[:-3], 0),
                 (self.account + lines[0], 0), (self.account.replace('gateway-a', 'gateway-b'), 0),
                 *((''.join(lines[:i] + lines[i + 1:]), 0) for i in range(8)),
                 (self.account.replace('CARE_HOME_ID=main', 'CARE_HOME_ID='), 0)]
        for before in (None, 'good'):
            for body, code in cases:
                with self.subTest(before=before, body=body.replace(self.secret[:-1], '...'), code=code):
                    if before:
                        self.file.write_text(before)
                    self.assertNotEqual(self.fetch(body, code), 0)
                    self.assertEqual(self.file.read_text() if self.file.exists() else None, before)

    def test_an_interruption_keeps_the_previous_file(self):
        self.assertEqual(self.fetch(self.account), 0)
        ssh = self.mac / 'bin/ssh'
        ssh.write_text(f'#!/bin/sh\ncat "{self.mac}/bin/sent"; touch "{self.mac}/started"; exec sleep 30\n')
        for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            with self.subTest(signal=number):
                process = subprocess.Popen(
                    ['bash', self.mac / 'deploy/mosquitto/fetch_account.sh', 'gateway-a'], start_new_session=True,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    # A background job of a script inherits an ignored SIGINT.
                    preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_DFL),
                    env={**os.environ, 'PATH': f'{self.mac}/bin:{os.environ["PATH"]}'})
                while not (self.mac / 'started').exists():
                    time.sleep(0.05)
                os.killpg(process.pid, number)
                self.assertNotEqual(process.wait(10), 0)
                self.assert_saved()
                self.assertEqual([path.name for path in (self.mac / '.local').iterdir()], ['gateway-a.env'])
                (self.mac / 'started').unlink()

    def test_refuses_a_directory_and_a_bad_name(self):
        self.assertNotEqual(self.fetch(self.account, gateway='x; true'), 0)
        self.assertFalse((self.mac / 'bin/called').exists())
        self.file.mkdir()
        self.assertNotEqual(self.fetch(self.account), 0)
        self.assertEqual(list(self.file.iterdir()), [])


class AclInspection(TestCase):
    def test_only_the_exact_rule_passes(self):
        acl = (DEPLOY / 'acl').read_text()
        rule = f'topic write {account.topic("gateway-a")}\n'
        self.assertTrue(account.only_expected_rule(acl, 'gateway-a'))
        self.assertFalse(account.only_expected_rule(acl, 'gateway-c'))
        for bad in (acl.replace(rule, f'{rule}topic read #\n'), acl.replace(rule, ''),
                    acl.replace(rule, f'{rule}topic write care/v1/#\n'),
                    f'{acl}\nuser gateway-a\ntopic read #\n', f'{acl}\npattern read #\n'):
            self.assertFalse(account.only_expected_rule(bad, 'gateway-a'))


class Reload(TestCase):
    def reload(self, names, kill_fails=False):
        calls = []

        def docker(command, **_):
            calls.append(command[1:])
            if kill_fails and command[1] == 'kill':
                raise subprocess.CalledProcessError(1, command)
            return subprocess.CompletedProcess(command, 0, stdout=names)

        with patch.object(account.subprocess, 'run', docker), \
                contextlib.redirect_stdout(io.StringIO()):
            RELOAD()
        return calls

    def test_running_broker_gets_hup_and_a_stopped_one_is_not_started(self):
        listing = ['ps', '--format', '{{.Names}}']
        self.assertEqual(self.reload('caddy\nkumi-care-mosquitto\n'),
                         [listing, ['kill', '--signal', 'HUP', 'kumi-care-mosquitto']])
        self.assertEqual(self.reload('caddy\nold-kumi-care-mosquitto\n'), [listing])

    def test_failed_reload_is_an_error(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            make_root(root)
            code, printed = run(root, 'add', 'gateway-a',
                                reload=lambda: self.reload('kumi-care-mosquitto', kill_fails=True))
        self.assertEqual(code, 1)
        self.assertIn('not reloaded', printed)
