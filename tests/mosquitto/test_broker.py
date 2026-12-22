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
    def __init__(self, test, user, secret, client_id=None, keep_session=False, will=None):
        self.received, self.acks, self.granted, self.connected, self.lost = [], {}, {}, None, False
        self.mqtt = client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, protocol=mqtt.MQTTv5,
                                         client_id=client_id or f'{user}-{secrets.token_hex(4)}')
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
        properties = Properties(PacketTypes.CONNECT)
        properties.SessionExpiryInterval = 60 if keep_session else 0
        client.connect('127.0.0.1', test.port, clean_start=not keep_session, properties=properties)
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


@skipUnless(IMAGE, 'Broker tests need Docker: set KUMI_MOSQUITTO_IMAGE to a local Mosquitto image')
class Broker(TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        make_root(self.root)
        (self.root / 'config/mosquitto.conf').write_text((DEPLOY / 'mosquitto.conf').read_text())
        (self.root / '.env').write_text(f'MOSQUITTO_IMAGE={IMAGE}\n')
        # Stands in for the retired Mac publisher, to prove the rollback read rule.
        acl = self.root / 'config/acl'
        acl.write_text(f'{acl.read_text()}\nuser test-writer\ntopic write {OLD}\n')
        self.writer_password = secrets.token_hex(32)
        with (self.root / 'config/passwords').open('a') as out:
            out.write(f'test-writer:{account.hashed(self.writer_password)}\n')
        self.make_certificates()

        self.container = f'kumi-edge-test-{secrets.token_hex(6)}'
        docker('create', '--pull=never', '--name', self.container, '--user', '1883:1883',
               '--cap-drop', 'ALL', '--security-opt', 'no-new-privileges:true',
               '--publish', '127.0.0.1::8883', IMAGE)
        self.addCleanup(docker, 'rm', '--force', '--volumes', self.container)
        patcher = patch.object(account, 'CONTAINER', self.container)
        patcher.start()
        self.addCleanup(patcher.stop)
        for gateway in ('gateway-a', 'gateway-b'):
            self.script('add', gateway, reload=lambda: None)
        self.copy_files()
        docker('start', self.container)
        self.port = int(docker('port', self.container, '8883').decode().split(':')[1])
        patcher = patch.object(account, 'PORT', self.port)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.assertTrue(wait_for(self.listening), docker('logs', self.container))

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

    def copy_files(self):
        """Replaces the files in the container. The VPS uses a directory mount instead."""
        data = io.BytesIO()
        with tarfile.open(fileobj=data, mode='w') as archive:
            for path in [*self.root.glob('config/*'), *self.root.glob('certs/*')]:
                entry = tarfile.TarInfo(str(path.relative_to(self.root)))
                entry.size, entry.mode, entry.uid, entry.gid = path.stat().st_size, 0o640, 1883, 1883
                archive.addfile(entry, io.BytesIO(path.read_bytes()))
        docker('cp', '--archive', '-', f'{self.container}:/mosquitto', input=data.getvalue())

    def listening(self):
        try:
            with socket.create_connection(('127.0.0.1', self.port), 1) as sock, \
                    ssl.create_default_context(cafile=str(self.root / 'ca/ca.crt')).wrap_socket(
                        sock, server_hostname='127.0.0.1') as tls:
                self.certificate = hashlib.sha256(tls.getpeercert(True)).hexdigest()
                return True
        except OSError:
            return False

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

    def test_board_cannot_read_the_backend_queue_by_taking_its_client_id(self):
        backend = self.client('care-backend', client_id='center', keep_session=True)
        backend.subscribe(READ)
        backend.close()
        self.assertEqual(self.client('gateway-b').publish(B, 'private'), ACCEPTED)
        board = self.client('gateway-a', client_id='center', keep_session=True)
        time.sleep(1)
        self.assertEqual(board.received, [])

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

    def test_check_command_finds_a_missing_read_rule(self):
        printed = self.script('check', 'gateway-a', 'gateway-b')
        self.assertEqual((printed.count('PASS'), printed.count('FAIL')), (8, 0))
        acl = self.root / 'config/acl'
        acl.write_text(acl.read_text().replace(f'topic read {READ}\n', ''))
        self.copy_files()
        docker('kill', '--signal', 'HUP', self.container)
        printed = self.script('check', 'gateway-a', expected=1)
        self.assertIn('PASS gateway-a own topic accepted', printed)
        self.assertIn('FAIL gateway-a own topic reaches care-backend', printed)
