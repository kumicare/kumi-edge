"""Real Mosquitto in a throwaway container on 127.0.0.1, with generated accounts and certificates.

Runs only when KUMI_MOSQUITTO_IMAGE names a local image, for example
eclipse-mosquitto@sha256:... from the .env file next to compose.yaml.
"""
import hashlib
import io
import os
from pathlib import Path
import secrets
import socket
import ssl
import subprocess
import tarfile
import tempfile
import time
from unittest import TestCase, skipUnless
from unittest.mock import patch

import paho.mqtt.client as mqtt
from paho.mqtt.packettypes import PacketTypes
from paho.mqtt.properties import Properties

from .support import DEPLOY, account, make_root, password, run

IMAGE = os.environ.get('KUMI_MOSQUITTO_IMAGE')
OLD = 'care/v1/home/main/device/front-door/event'
READ = 'care/observation/v1/home/main/gateway/+/device/+'
A, B = account.topic('gateway-a'), account.topic('gateway-b')
ACCEPTED, NO_SUBSCRIBER, DENIED = 0, 16, 135
RELOAD = account.reload_broker  # run() replaces the module attribute


def docker(*args, **options):
    return subprocess.run(['docker', *args], check=True, capture_output=True, **options).stdout


def wait_for(condition, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if condition():
            return True
        time.sleep(0.05)
    return False


class Client:
    def __init__(self, test, user, secret, port=None, client_id=None, keep_session=False, will=None,
                 old_protocol=False):
        self.received, self.acks, self.granted, self.connected, self.lost = [], {}, {}, None, False
        self.mqtt = client = mqtt.Client(
            mqtt.CallbackAPIVersion.VERSION2, client_id=client_id or f'{user}-{secrets.token_hex(4)}',
            protocol=mqtt.MQTTv311 if old_protocol else mqtt.MQTTv5,
            clean_session=not keep_session if old_protocol else None)
        client.tls_set_context(ssl.create_default_context(cafile=str(test.root / 'ca/ca.crt')))
        if user:
            client.username_pw_set(user, secret)
        if will:
            client.will_set(will, b'will', 1)
        client.on_connect = lambda _c, _u, _f, reason, _p: setattr(self, 'connected', not reason.is_failure)
        client.on_disconnect = lambda *_: setattr(self, 'lost', True)
        client.on_message = lambda _c, _u, m: self.received.append((m.topic, m.payload.decode()))
        client.on_publish = lambda _c, _u, mid, reason, _p: self.acks.__setitem__(mid, reason.value)
        client.on_subscribe = lambda _c, _u, mid, reasons, _p: self.granted.__setitem__(mid, reasons[0].value)
        client.reconnect_delay_set(600, 600)
        options = {}
        if not old_protocol:
            properties = Properties(PacketTypes.CONNECT)
            properties.SessionExpiryInterval = 60 if keep_session else 0
            options = {'clean_start': not keep_session, 'properties': properties}
        # As on the VPS: kumi-center uses the loopback listener, everything else the board listener.
        port = port or (test.backend_port if user == 'care-backend' else test.port)
        client.connect('127.0.0.1', port, **options)
        client.loop_start()
        test.addCleanup(self.close)
        test.assertTrue(wait_for(lambda: self.connected is not None), 'no CONNACK')

    def close(self):
        self.mqtt.disconnect()
        self.mqtt.loop_stop()

    def publish(self, topic, payload='x'):
        mid = self.mqtt.publish(topic, payload, qos=1).mid
        assert wait_for(lambda: mid in self.acks), 'no PUBACK'
        return self.acks[mid]

    def subscribe(self, topic):
        mid = self.mqtt.subscribe(topic, 1)[1]
        assert wait_for(lambda: mid in self.granted), 'no SUBACK'
        return self.granted[mid]


class BrokerFiles(TestCase):
    """A generated broker directory with certificates, and a TLS probe."""

    def prepare_root(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        make_root(self.root)
        (self.root / '.env').write_text(f'MOSQUITTO_IMAGE={IMAGE}\n')
        self.make_certificates()

    def make_certificates(self):
        def openssl(*args):
            subprocess.run(['openssl', *args], check=True, capture_output=True, cwd=self.root)
        self.openssl = openssl
        openssl('req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=Test CA',
                '-addext', 'keyUsage=critical,keyCertSign', '-keyout', 'ca/ca.key', '-out', 'ca/ca.crt')
        openssl('req', '-newkey', 'rsa:2048', '-nodes', '-subj', '/CN=test',
                '-keyout', 'certs/server.key', '-out', 'ca/server.csr')
        (self.root / 'ca/server.ext').write_text(
            f'subjectAltName=DNS:{account.HOST},IP:127.0.0.1\nbasicConstraints=critical,CA:FALSE\n'
            'keyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n'
            'authorityKeyIdentifier=keyid\n')
        self.sign_server_certificate()

    def sign_server_certificate(self):
        """The renewal command of README.md."""
        self.openssl('x509', '-req', '-in', 'ca/server.csr', '-CA', 'ca/ca.crt', '-CAkey', 'ca/ca.key',
                     '-CAcreateserial', '-days', '2', '-sha256', '-extfile', 'ca/server.ext',
                     '-out', 'certs/server.crt')

    def listening(self, port=None):
        try:
            with socket.create_connection(('127.0.0.1', port or self.port), 1) as sock, \
                    ssl.create_default_context(cafile=str(self.root / 'ca/ca.crt')).wrap_socket(
                        sock, server_hostname='127.0.0.1') as tls:
                self.certificate = hashlib.sha256(tls.getpeercert(True)).hexdigest()
                return True
        except OSError:
            return False


@skipUnless(IMAGE, 'Broker tests need Docker: set KUMI_MOSQUITTO_IMAGE to a local Mosquitto image')
class Broker(BrokerFiles):
    def setUp(self):
        self.prepare_root()
        (self.root / 'config/mosquitto.conf').write_text((DEPLOY / 'mosquitto.conf').read_text())
        # Stands in for the retired Mac publisher, to prove the rollback read rule.
        acl = self.root / 'config/acl'
        acl.write_text(f'{acl.read_text()}\nuser test-writer\ntopic write {OLD}\n')
        self.writer_password = secrets.token_hex(32)
        with (self.root / 'config/passwords').open('a') as out:
            out.write(f'test-writer:{account.hashed(self.writer_password)}\n')

        self.container = f'kumi-edge-test-{secrets.token_hex(6)}'
        docker('create', '--pull=never', '--name', self.container, '--user', '1883:1883',
               '--cap-drop', 'ALL', '--security-opt', 'no-new-privileges:true',
               '--publish', '127.0.0.1::8883', '--publish', '127.0.0.1::8884',
               '--publish', '127.0.0.1::9884', IMAGE)
        self.addCleanup(docker, 'rm', '--force', '--volumes', self.container)
        patcher = patch.object(account, 'CONTAINER', self.container)
        patcher.start()
        self.addCleanup(patcher.stop)
        for gateway in ('gateway-a', 'gateway-b'):
            self.script('add', gateway, reload=lambda: None)
        self.copy_files()
        docker('start', self.container)
        self.port, self.unforwarded_port, self.backend_port = (
            int(docker('port', self.container, port).decode().split(':')[1])
            for port in ('8883', '8884', '9884'))
        # Docker cannot publish a loopback listener, so a forwarder inside the container does.
        docker('exec', '--detach', self.container, 'nc', '-lk', '-p', '9884',
               '-e', 'nc', '127.0.0.1', '8884')
        for name, port in (('PORT', self.port), ('BACKEND_PORT', self.backend_port)):
            patcher = patch.object(account, name, port)
            patcher.start()
            self.addCleanup(patcher.stop)
        self.assertTrue(wait_for(lambda: self.listening() and self.listening(self.backend_port)),
                        docker('logs', self.container))

    def copy_files(self):
        """Replaces the files in the container. The VPS uses a directory mount instead."""
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w') as archive:
            for path in [*self.root.glob('config/*'), *self.root.glob('certs/*')]:
                entry = tarfile.TarInfo(str(path.relative_to(self.root)))
                entry.size, entry.mode, entry.uid, entry.gid = path.stat().st_size, 0o640, 1883, 1883
                archive.addfile(entry, io.BytesIO(path.read_bytes()))
        docker('cp', '--archive', '-', f'{self.container}:/mosquitto', input=data.getvalue())

    def reload(self):
        self.copy_files()
        RELOAD()

    def script(self, *argv, reload=None, expected=0):
        code, printed = run(self.root, *argv, reload=reload or self.reload)
        self.assertEqual(code, expected, printed)
        for path in (self.root / 'admin').glob('*.env'):
            self.assertNotIn(account.read_env(path)['MQTT_PASSWORD'], printed)
        return printed

    def client(self, user, **options):
        secret = self.writer_password if user == 'test-writer' else password(self.root, user)
        client = Client(self, user, secret, **options)
        self.assertTrue(client.connected)
        return client

    def rejected(self, user, secret):
        return Client(self, user, secret).connected is False

    def test_each_board_writes_only_its_own_topic(self):
        backend, a, b = self.client('care-backend'), self.client('gateway-a'), self.client('gateway-b')
        backend.subscribe(READ)
        backend.subscribe('care/v1/home/main/device/+/event')
        for board, own, other in ((a, A, B), (b, B, A)):
            for topic in (other, OLD, own + '/x', own.replace('front-door', 'back-door'),
                          own.replace('/main/', '/other/'), 'x', '$SYS/x'):
                self.assertEqual(board.publish(topic), DENIED, topic)
        for topic in (A, B, OLD):
            self.assertEqual(backend.publish(topic), DENIED, topic)
        self.assertEqual((a.publish(A, 'from a'), b.publish(B, 'from b')), (ACCEPTED, ACCEPTED))
        self.assertTrue(wait_for(lambda: len(backend.received) == 2))
        self.assertEqual(sorted(backend.received), [(A, 'from a'), (B, 'from b')])

    def test_boards_read_nothing_although_the_broker_grants_the_subscription(self):
        backend, a, b = self.client('care-backend'), self.client('gateway-a'), self.client('gateway-b')
        writer = self.client('test-writer')
        for topic in ('#', '$SYS/#', A, B, READ, OLD):
            # Mosquitto answers "granted" and then delivers nothing.
            self.assertEqual(a.subscribe(topic), 1)
        for topic in (READ, OLD, '#'):
            self.assertEqual(backend.subscribe(topic), 1)
        self.assertEqual((a.publish(A), b.publish(B), writer.publish(OLD)), (ACCEPTED,) * 3)
        self.assertTrue(wait_for(lambda: {t for t, _ in backend.received} == {A, B, OLD}))
        time.sleep(1)
        self.assertEqual(a.received, [])

    def test_wills_follow_the_same_rules(self):
        backend = self.client('care-backend')
        backend.subscribe(READ)
        backend.subscribe(OLD)
        for topic in (OLD, B, A):
            # Closing the socket without DISCONNECT makes the broker send the will.
            board = self.client('gateway-a', will=topic)
            board.mqtt.socket().shutdown(socket.SHUT_RDWR)
        self.assertTrue(wait_for(lambda: backend.received))
        time.sleep(1)
        self.assertEqual(backend.received, [(A, 'will')])

    def test_nobody_can_take_over_another_session(self):
        center = self.client('care-backend', client_id='center-v2', keep_session=True)
        center.subscribe(READ)
        b = self.client('gateway-b', client_id='gateway-b')
        backend = password(self.root, 'care-backend')

        def attack():
            for client_id in ('center-v2', 'gateway-b', 'care-backend'):
                for keep_session in (True, False):
                    board = self.client('gateway-a', client_id=client_id, keep_session=keep_session)
                    board.subscribe('#')
                    time.sleep(0.2)
                    self.assertEqual(board.received, [])
                    board.close()
                    Client(self, 'care-backend', backend, port=self.port, client_id=client_id,
                           keep_session=keep_session).close()
            self.assertTrue(self.rejected('gateway-b', 'wrong'))

        attack()
        self.assertFalse(center.lost)
        self.assertFalse(b.lost)
        center.close()
        self.assertEqual(b.publish(B, 'queued'), ACCEPTED)
        attack()
        center = self.client('care-backend', client_id='center-v2', keep_session=True)
        self.assertTrue(wait_for(lambda: center.received))
        self.assertEqual(center.received, [(B, 'queued')])

    def test_rollback_release_works_on_the_board_listener(self):
        """The previous kumi-center: MQTT 3.1.1, port 8883, its old client ID, v1 topic."""
        def old_center(port):
            return self.client('care-backend', port=port, client_id='kumi-center-main-v1',
                               keep_session=True, old_protocol=True)
        new = self.client('care-backend', client_id='kumi-center-main-v2', keep_session=True)
        new.subscribe(READ)
        new.close()
        # A session left by the old broker configuration, with an old event in its queue.
        stale = old_center(self.backend_port)
        stale.subscribe(OLD)
        stale.close()
        writer = self.client('test-writer')
        writer.publish(OLD, 'stale')

        old = old_center(self.port)
        old.subscribe(OLD)
        old.close()
        writer.publish(OLD, 'after rollback')
        self.client('gateway-a').publish(A, 'kept')
        old = old_center(self.port)
        self.assertTrue(wait_for(lambda: old.received))
        time.sleep(0.5)
        self.assertEqual(old.received, [(OLD, 'after rollback')])
        new = self.client('care-backend', client_id='kumi-center-main-v2', keep_session=True)
        self.assertTrue(wait_for(lambda: new.received))
        self.assertEqual(new.received, [(A, 'kept')])

    def test_backend_listener_is_loopback_only(self):
        self.assertTrue(self.listening(self.backend_port))
        self.assertFalse(self.listening(self.unforwarded_port))

    def test_logins(self):
        self.assertTrue(self.rejected(None, None))
        self.assertTrue(self.rejected('gateway-a', password(self.root, 'gateway-b')))
        self.assertTrue(self.rejected('door-sensor', 'x'))

    def test_account_changes_reach_only_their_own_client(self):
        backend, a, b = self.client('care-backend'), self.client('gateway-a'), self.client('gateway-b')
        backend.subscribe(READ)
        self.script('add', 'gateway-c')
        self.script('add', 'gateway-a')
        self.assertTrue(wait_for(lambda: not self.rejected('gateway-c', password(self.root, 'gateway-c'))))
        self.assertEqual(self.client('gateway-c').publish(account.topic('gateway-c')), ACCEPTED)
        self.assertFalse(a.lost)

        old = password(self.root, 'gateway-a')
        self.script('rotate', 'gateway-a')
        self.assertTrue(wait_for(lambda: a.lost))
        self.assertTrue(self.rejected('gateway-a', old))
        self.assertEqual(self.client('gateway-a').publish(A), ACCEPTED)

        old = password(self.root, 'gateway-b')
        self.assertFalse(b.lost)
        self.script('revoke', 'gateway-b')
        self.assertTrue(wait_for(lambda: b.lost))
        self.assertTrue(self.rejected('gateway-b', old))
        self.assertFalse(backend.lost)
        self.assertTrue(wait_for(lambda: len(backend.received) == 2))

    def test_renewed_certificate_is_loaded_without_a_restart(self):
        a, old = self.client('gateway-a'), self.certificate
        self.sign_server_certificate()
        self.copy_files()
        docker('kill', '--signal', 'HUP', self.container)
        self.assertTrue(wait_for(lambda: self.listening() and self.certificate != old))
        self.assertEqual(a.publish(A), NO_SUBSCRIBER)
        self.assertFalse(a.lost)

    def check_with(self, change, gateways=('gateway-a', 'gateway-b')):
        """Failed lines of `check` after an ACL change that the broker has loaded."""
        acl = self.root / 'config/acl'
        original = acl.read_text()
        acl.write_text(change(original))
        self.assertNotEqual(acl.read_text(), original)
        self.copy_files()
        docker('kill', '--signal', 'HUP', self.container)
        printed = self.script('check', *gateways, expected=1)
        acl.write_text(original)
        return {line[5:] for line in printed.splitlines() if line.startswith('FAIL')}

    def test_check_passes_and_needs_the_backend_read_rule(self):
        printed = self.script('check', 'gateway-a', 'gateway-b')
        self.assertEqual((printed.count('PASS'), printed.count('FAIL')), (14, 0), printed)
        # Without a delivered message, silence proves nothing.
        self.assertEqual(self.check_with(lambda acl: acl.replace(f'topic read {READ}\n', ''), ['gateway-a']),
                         {'gateway-a own topic reaches care-backend', 'gateway-a reads nothing'})

    def test_check_finds_extra_grants(self):
        def grant(gateway, rule):
            own = f'topic write {account.topic(gateway)}\n'
            return lambda acl: acl.replace(own, f'{own}topic {rule}\n')
        file_line = 'acl file has exactly the expected rule'
        for gateway, rule, found in (
                ('gateway-a', 'read #', 'reads nothing'),
                ('gateway-b', 'read #', 'reads nothing'),
                ('gateway-a', f'read {A}', 'reads nothing'),
                ('gateway-b', f'read {A}', 'reads nothing'),
                ('gateway-a', 'read $SYS/#', 'reads nothing'),
                ('gateway-a', 'write care/observation/v1/home/main/gateway/+/device/front-door',
                 'topic of another board denied'),
                ('gateway-b', 'write care/observation/v1/home/main/gateway/gateway-b/#', 'other device denied'),
                ('gateway-b', f'write {OLD}', 'old v1 topic denied')):
            with self.subTest(gateway=gateway, rule=rule):
                self.assertEqual(self.check_with(grant(gateway, rule)),
                                 {f'{gateway} {file_line}', f'{gateway} {found}'})
        # Unknown topics produce no traffic, so only the file inspection can find these.
        self.assertEqual(self.check_with(grant('gateway-a', 'write unrelated/x')), {f'gateway-a {file_line}'})

    def test_check_finds_missing_client_id_binding(self):
        conf = self.root / 'config/mosquitto.conf'
        conf.write_text(conf.read_text().replace('use_username_as_clientid true\n', ''))
        self.copy_files()
        docker('restart', self.container)
        docker('exec', '--detach', self.container, 'nc', '-lk', '-p', '9884',
               '-e', 'nc', '127.0.0.1', '8884')
        self.port, self.backend_port = (int(docker('port', self.container, port).decode().split(':')[1])
                                        for port in ('8883', '9884'))
        with patch.object(account, 'PORT', self.port), patch.object(account, 'BACKEND_PORT', self.backend_port):
            self.assertTrue(wait_for(lambda: self.listening() and self.listening(self.backend_port)))
            printed = self.script('check', 'gateway-a', expected=1)
        self.assertIn('FAIL gateway-a own topic reaches care-backend', printed)
