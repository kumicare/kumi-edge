"""Runs the README blocks for the VPS against real broker containers. See test_broker.py."""
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import time
from unittest import skipUnless

from .support import DEPLOY, account
from .test_broker import A, ACCEPTED, DENIED, IMAGE, OLD, READ, BrokerFiles, Client, docker, wait_for

HERE = Path(__file__).parent
ROOT = '/opt/kumi-care/mosquitto'
OLD_CONF = '''listener 8883 0.0.0.0
allow_anonymous false
password_file /mosquitto/config/passwords
acl_file /mosquitto/config/acl
certfile /mosquitto/certs/server.crt
keyfile /mosquitto/certs/server.key
persistence true
persistence_location /mosquitto/data/
'''
OLD_ACL = f'''user door-sensor
topic write {OLD}

user care-backend
topic read care/v1/home/main/device/+/event
'''


def documented(name):
    readme = (DEPLOY / 'README.md').read_text()
    return re.search(rf"<!-- test: {name} -->\n```sh\nbash[^\n]* <<'EOF'\n(.*?)^EOF$", readme, re.S | re.M)[1]


@skipUnless(IMAGE, 'Broker tests need Docker: set KUMI_MOSQUITTO_IMAGE to a local Mosquitto image')
class Migration(BrokerFiles):
    """The VPS before the migration: old listener, old accounts and an old event in the queue."""

    def setUp(self):
        self.prepare_root()
        self.sensor, self.backend = secrets.token_hex(32), secrets.token_hex(32)
        for name, text in {
                'config/mosquitto.conf': OLD_CONF, 'config/acl': OLD_ACL,
                'config/passwords': f'door-sensor:{account.hashed(self.sensor)}\n'
                                    f'care-backend:{account.hashed(self.backend)}\n',
                'admin/backend.env': f'MQTT_PORT=8883\nMQTT_USERNAME=care-backend\nMQTT_PASSWORD={self.backend}\n',
        }.items():
            (self.root / name).write_text(text)
        (self.root / 'data').mkdir()
        (self.root / 'compose.yaml').write_text('')  # vps.sh stands for it

        name = f'kumi-edge-test-{secrets.token_hex(6)}'
        self.helper, self.center, self.container = f'{name}-vps', f'{name}-center', f'{name}-broker'
        self.environment = {
            **os.environ, 'HELPER': self.helper, 'CENTER': self.center, 'BROKER': self.container,
            'VOLUME': name, 'IMAGE': IMAGE, 'PYTHON': sys.executable, 'TESTS': str(HERE)}
        docker('volume', 'create', name)
        self.addCleanup(docker, 'volume', 'rm', name)
        for container in (self.helper, self.center):
            docker('run', '--detach', '--pull=never', '--init', '--name', container, '--network', 'none',
                   '--user', '0:0', '--volume', f'{name}:{ROOT}', '--entrypoint', 'sleep', IMAGE, '3600')
            self.addCleanup(docker, 'rm', '--force', '--volumes', container)
        docker('cp', f'{self.root}/.', f'{self.helper}:{ROOT}')
        # What the unpack block leaves behind; test_release.py covers that block.
        self.vps('mkdir -p -m 700 /opt/kumi-care/packages/test')
        for file in ('acl', 'mosquitto.conf', 'gateway_account.py'):
            docker('cp', str(DEPLOY / file), f'{self.helper}:/opt/kumi-care/packages/test/')
        self.vps('chown -R 0:0 /opt/kumi-care/packages')
        self.vps('chown -R 0:0 . && chown -R 1883:1883 config certs data && chmod 640 config/* certs/*')

        self.addCleanup(lambda: subprocess.run(['docker', 'rm', '--force', '--volumes', self.container],
                                               capture_output=True))
        self.assertEqual(self.bash('create_broker; start_broker').returncode, 0)
        self.find_ports()
        old = self.old_center(self.port)
        old.subscribe(OLD)
        old.close()
        sensor = Client(self, 'door-sensor', self.sensor)
        self.assertEqual(sensor.publish(OLD, 'old event'), ACCEPTED)
        sensor.close()

    def vps(self, script):
        return docker('exec', '--workdir', ROOT, self.helper, 'sh', '-c', script).decode()

    def bash(self, script, **environment):
        """Like the operator: the script arrives on standard input."""
        return subprocess.run(['bash', '-s', 'test'], input=f'. "$TESTS/vps.sh"\n{script}', text=True,
                              capture_output=True, env={**self.environment, **environment})

    def follow(self, name):
        result = self.bash(documented(name))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for secret in (self.sensor, self.backend):
            self.assertNotIn(secret, result.stdout + result.stderr)
        return result.stdout

    def find_ports(self):
        self.port, self.backend_port = (int(docker('port', self.container, port).decode().split(':')[1])
                                        for port in ('8883', '9884'))
        self.assertTrue(wait_for(self.listening), docker('logs', self.container))

    def old_center(self, port):
        client = Client(self, 'care-backend', self.backend, port=port, client_id='kumi-center-main-v1',
                        keep_session=True, old_protocol=True)
        self.assertTrue(client.connected)
        return client

    def assert_no_old_event(self, port):
        old = self.old_center(port)
        old.subscribe(OLD)
        time.sleep(1)
        self.assertEqual(old.received, [])
        old.close()

    def migrate_and_verify(self):
        self.follow('migrate')
        self.assertEqual(docker('ps', '--quiet', '--filter', f'name={self.center}'), b'')
        printed = self.follow('start')
        self.assertEqual(printed.count('PASS'), 14, printed)
        self.find_ports()
        listening = docker('exec', self.container, 'netstat', '-lnt').decode()
        self.assertIn('0.0.0.0:8883 ', listening)
        self.assertIn('127.0.0.1:8884 ', listening)
        for port in (self.port, self.backend_port):
            self.assert_no_old_event(port)
        self.assertIn('MQTT_PORT=8884', self.vps('cat admin/backend.env'))
        for file in ('acl', 'mosquitto.conf', 'passwords'):
            self.assertEqual(self.vps(f'stat -c "%u:%g %a" config/{file}').strip(), '1883:1883 640')
        # The broker writes its queue to the new directory; the old one keeps the old event.
        center = Client(self, 'care-backend', self.backend, client_id='kumi-center-main-v2', keep_session=True)
        center.subscribe(READ)
        center.close()
        gateway = self.vps("sed -n 's/^MQTT_PASSWORD=//p' admin/gateway-a.env").strip()
        self.assertEqual(Client(self, 'gateway-a', gateway).publish(A, 'new event'), ACCEPTED)
        docker('stop', self.container)
        self.assertEqual(self.vps('grep -l "new event" data/mosquitto.db').strip(), 'data/mosquitto.db')
        self.assertEqual(self.vps('grep -c "old event" data/mosquitto.db || true').strip(), '0')
        self.assertEqual(self.vps('grep -c "old event" data.before-gateways/mosquitto.db').strip(), '1')

    def test_migration_from_a_running_broker_and_broker_rollback(self):
        self.migrate_and_verify()
        # The migration refuses a second run, which would overwrite the backups.
        before = self.vps('ls -lRn .')
        self.assertNotEqual(self.bash(documented('migrate')).returncode, 0)
        self.assertEqual(self.vps('ls -lRn .'), before)

        self.follow('rollback')
        self.find_ports()
        self.assertNotIn(':8884 ', docker('exec', self.container, 'netstat', '-lnt').decode())
        self.assertIn('MQTT_PORT=8883', self.vps('cat admin/backend.env'))
        self.assert_no_old_event(self.port)
        sensor = Client(self, 'door-sensor', self.sensor)
        self.assertNotEqual(sensor.publish(OLD), DENIED)
        gateway = self.vps("sed -n 's/^MQTT_PASSWORD=//p' admin/gateway-a.env").strip()
        self.assertFalse(Client(self, 'gateway-a', gateway).connected)

    def test_migration_from_a_stopped_broker(self):
        docker('stop', self.container)
        docker('stop', self.center)
        self.migrate_and_verify()

    def test_nothing_changes_while_a_container_still_runs(self):
        before = self.vps('ls -lRn .; cat config/* admin/*')
        for name in ('migrate', 'rollback'):
            if name == 'rollback':
                self.vps('mkdir config.before-gateways')
                before = self.vps('ls -lRn .; cat config/* admin/*')
            result = self.bash(documented(name), STOP_FAILS='1')
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn('仍在執行', result.stderr)
            self.assertIn('執行停止指令，沒有改任何檔案', result.stderr)
            self.assertEqual(self.vps('ls -lRn .; cat config/* admin/*'), before)

    def assert_both_run(self):
        for container in (self.center, self.container):
            self.assertNotEqual(docker('ps', '--quiet', '--filter', f'name={container}'), b'')

    def test_a_missing_backup_or_an_old_one_stops_nothing(self):
        self.assertNotEqual(self.bash(documented('rollback')).returncode, 0)
        self.assert_both_run()
        self.vps('mkdir config.before-gateways')
        self.assertNotEqual(self.bash(documented('migrate')).returncode, 0)
        self.assert_both_run()

    def test_a_failure_after_the_stop_says_so(self):
        self.vps('rm config/passwords; mkdir -m 700 config/passwords')  # sed cannot edit a directory
        result = self.bash(documented('migrate'))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('執行停止指令，檔案可能只更新了一部分', result.stderr)

    def test_nothing_changes_unless_the_backend_has_one_port(self):
        for edit in ("sed -i '/^MQTT_PORT=/d' admin/backend.env",
                     "printf 'MQTT_PORT=8883\\nMQTT_PORT=8883\\n' >> admin/backend.env"):
            with self.subTest(edit=edit):
                self.vps(edit)
                before = self.vps('ls -lRn .; cat config/* admin/*')
                result = self.bash(documented('migrate'))
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn('MQTT_PORT', result.stderr)
                self.assertNotIn(self.backend, result.stdout + result.stderr)
                self.assertEqual(self.vps('ls -lRn .; cat config/* admin/*'), before)
                self.assert_both_run()

    def test_start_stops_the_broker_when_a_listener_is_missing(self):
        # The old configuration has no 8884.
        result = self.bash(documented('start'))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn('8884', result.stderr)
        self.assertEqual(docker('ps', '--quiet', '--filter', f'name={self.container}'), b'')

    def test_start_stops_the_broker_when_a_check_cannot_run(self):
        self.follow('migrate')
        for failure, step in (('SS_FAILS', '讀取 listener'), ('CHECK_FAILS', '權限檢查')):
            with self.subTest(failure=failure):
                result = self.bash(documented('start'), **{failure: '1'})
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(step, result.stderr)
                self.assertEqual(docker('ps', '--quiet', '--filter', f'name={self.container}'), b'')
