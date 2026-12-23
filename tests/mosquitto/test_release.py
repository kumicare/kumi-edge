"""Packing, checking and installing the broker files, as root on a stand-in VPS.

The stand-in is a throwaway container without network. install.sh, gateway_account.py and the
README blocks run there unchanged, with their real paths. Only docker, apt-get, systemctl and ss
are replaced. Runs only when KUMI_DEPLOY_TEST_IMAGE names a local Debian or Ubuntu image with
bash, Python 3 and OpenSSL.
"""
import contextlib
import os
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import tempfile
from unittest import TestCase, skipUnless

from .support import DEPLOY

IMAGE = os.environ.get('KUMI_DEPLOY_TEST_IMAGE')
ROOT = '/opt/kumi-care/mosquitto'
PACKAGES = '/opt/kumi-care/packages'
FILES = {'acl', 'compose.yaml', 'gateway_account.py', 'install.sh', 'mosquitto.conf'}
# Every call is logged, so an empty log proves that nothing was stopped or installed.
SETUP = r'''
set -eu
old=$(getent passwd 1000 | cut -d: -f1)
if [ -n "$old" ]; then usermod -l che -d /home/che "$old"; else useradd -u 1000 -d /home/che che; fi
mkdir -p /home/che /fake/bin /evil
for name in docker apt-get systemctl ss; do
  printf '#!/bin/sh\necho "%s $*" >> /fake/log\n' "$name" > "/fake/bin/$name"
done
cat >> /fake/bin/docker <<'EOF'
case "$1 $2" in 'image inspect') echo eclipse-mosquitto@sha256:0 ;; 'ps --format') cat /fake/running ;; esac
EOF
chmod 755 /fake/bin/*
# Modules that somebody else planted where the operator happens to stand.
for name in argparse base64 fcntl hashlib pathlib re secrets subprocess; do
  echo "open('/fake/planted', 'w').close()" > "/evil/$name.py"
done
chown -R 1000:1000 /home/che /evil
chmod 755 /home/che
: > /fake/log
: > /fake/running
'''
SNAPSHOT = ('cd /opt && find kumi-care -printf "%p %U:%G %m %l\\n" | sort; '
            'find kumi-care -type f | sort | xargs -r sha256sum; cat /fake/log')


def block(name):
    readme = (DEPLOY / 'README.md').read_text()
    return re.search(rf'<!-- test: {name} -->\n```sh\n(.*?)^```$', readme, re.S | re.M)[1]


@skipUnless(IMAGE, 'Release tests need Docker: set KUMI_DEPLOY_TEST_IMAGE to a local Debian or Ubuntu image')
class Release(TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        repo = Path(directory.name)
        shutil.copytree(DEPLOY, repo / 'deploy/mosquitto')
        printed = subprocess.run(['bash', repo / 'deploy/mosquitto/build_release.sh'], check=True,
                                 capture_output=True, text=True).stdout
        cls.hash = printed.split()[0]
        cls.archive = (repo / '.local/kumi-broker.tar').read_bytes()
        assert [path.name for path in (repo / '.local').iterdir()] == ['kumi-broker.tar']

    def setUp(self):
        self.name = f'kumi-edge-test-{secrets.token_hex(6)}'
        subprocess.run(['docker', 'run', '--detach', '--pull=never', '--init', '--name', self.name,
                        '--network', 'none', '--user', '0:0', '--entrypoint', 'sleep', IMAGE, '3600'],
                       check=True, capture_output=True)
        self.addCleanup(subprocess.run, ['docker', 'rm', '--force', '--volumes', self.name],
                        check=True, capture_output=True)
        self.ok(SETUP, cwd='/')
        self.upload(self.archive)

    def bash(self, script, cwd='/evil', user='0:0'):
        """Like the operator: a root shell in a directory that somebody else controls."""
        result = subprocess.run(
            ['docker', 'exec', '-i', '--user', user, '--workdir', cwd, '--env',
             'PATH=/fake/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',
             self.name, 'bash'], input=script.encode(), capture_output=True)
        return result.returncode, (result.stdout + result.stderr).decode()

    def ok(self, script, **options):
        code, output = self.bash(script, **options)
        self.assertEqual(code, 0, output)
        return output

    def upload(self, data):
        subprocess.run(['docker', 'exec', '-i', '--user', '1000:1000', self.name, 'sh', '-c',
                        'cat > /home/che/kumi-broker.tar'], input=data, check=True)

    def unpack(self, value=None):
        return self.bash(f'umask 077\nhash={self.hash if value is None else value}\n{block("unpack")}')

    def package(self):
        code, output = self.unpack()
        self.assertEqual(code, 0, output)
        return f'{PACKAGES}/{self.hash}'

    def refused(self, script, reason=None):
        before = self.ok(SNAPSHOT)
        code, output = self.bash(script)
        self.assertNotEqual(code, 0, output)
        self.assertEqual(self.ok(SNAPSHOT), before, output)
        if reason:
            self.assertIn(reason, output)

    def existing_broker(self):
        """The least that the migration block looks at."""
        self.ok(f'mkdir -p {ROOT} && cd {ROOT} && mkdir config admin data certs ca && '
                'echo MQTT_PORT=8883 > admin/backend.env && touch .env compose.yaml admin/gateway-a.env ca/ca.crt '
                'config/acl config/mosquitto.conf config/passwords certs/server.crt data/mosquitto.db && '
                'chmod 666 data/mosquitto.db && chown -R 1883:1883 config certs data')

    def child_changes(self, files):
        """A file that others can write, that belongs to them, or that is a link."""
        for file in files:
            path = f'{ROOT}/{file}'
            yield f'chmod o+w {path}'
            yield f'chmod g+w {path}'
            yield f'chown 1000 {path}'
            yield f'mv {path} /home/che/moved && ln -s /home/che/moved {path}'

    @contextlib.contextmanager
    def changed(self, change):
        """Every case starts from the same good state."""
        self.ok(f'cp -a /opt/kumi-care /good; {change}')
        with self.subTest(change=change):
            yield
        self.ok('rm -r /opt/kumi-care && mv /good /opt/kumi-care; chown 0:0 /opt; '
                'for left in package admin moved; do [ ! -e /home/che/$left ] || rm -r /home/che/$left; done')

    def tampered(self, package):
        """Every way in which somebody else could change what root runs or reads."""
        for change in (
                f'chmod o+w {package}', f'chown 1000 {package}', f'chmod g+w {PACKAGES}',
                'chmod o+w /opt/kumi-care', 'chown 1000 /opt',
                *(f'chmod o+w {package}/{file}' for file in sorted(FILES)),
                f'chown 1000 {package}/gateway_account.py',
                f'mv {package}/acl /home/che/ && ln -s /home/che/acl {package}/acl',
                f'mv {package} /home/che/package && ln -s /home/che/package {package}',
                f'ln -s /home/che {package}/extra',
                f'rm {package}/mosquitto.conf', f': > {package}/acl'):
            with self.changed(change):
                yield

    def test_unpack_gives_root_the_exact_files(self):
        package = self.package()
        self.assertEqual(self.unpack()[0], 0)  # the same archive again is harmless
        self.assertEqual(self.ok(f'ls -A {PACKAGES}').split(), [self.hash])
        self.assertEqual(set(self.ok(f'ls -A {package}').split()), FILES)
        for file in FILES:
            self.assertEqual(self.ok(f'cat {package}/{file}'), (DEPLOY / file).read_text())
        self.assertEqual(self.ok(f'stat -c "%u %a" {PACKAGES} {package}/*').split('\n')[:-1],
                         ['0 700'] + ['0 644'] * len(FILES))

    def test_changed_archive_or_wrong_hash_is_refused(self):
        for value in ("''", 'x', '0' * 64):
            self.assertNotEqual(self.unpack(value)[0], 0)
        self.upload(self.archive.replace(b'user gateway-a', b'user gateway-x', 1))
        code, output = self.unpack()
        self.assertNotEqual(code, 0)
        self.assertIn('FAILED', output)
        self.assertEqual(self.ok(f'ls -A {PACKAGES}'), '')

    def test_migration_checks_its_files_before_it_stops_anything(self):
        self.existing_broker()
        migrate = f'hash={self.hash}\n{block("migrate")}'
        self.refused(migrate, '沒有改任何檔案')  # nothing unpacked
        package = self.package()
        self.refused(f"hash=''\n{block('migrate')}")
        for _ in self.tampered(package):
            self.refused(migrate, '沒有改任何檔案')
        files = ('compose.yaml', '.env', 'admin', 'admin/backend.env', 'admin/gateway-a.env', 'ca', 'config',
                 'config/acl', 'config/mosquitto.conf', 'config/passwords', 'certs', 'certs/server.crt', 'data')
        for change in (f'chmod o+w {ROOT}', *(f'rm {ROOT}/{file}' for file in (
                           '.env', 'compose.yaml', 'admin/backend.env', 'config/passwords')),
                       f'mkdir {ROOT}/config.before-gateways', f'mkdir {ROOT}/data.before-gateways',
                       f'echo MQTT_PORT=8883 >> {ROOT}/admin/backend.env', f': > {ROOT}/admin/backend.env',
                       *self.child_changes(files)):
            with self.changed(change):
                self.refused(migrate, '沒有改任何檔案')
        # The good files get past the check: the first thing that then happens is the stop.
        self.bash(migrate)
        self.assertTrue(self.ok('cat /fake/log').startswith('docker stop kumi-center\ndocker compose stop\n'))

    def test_installer_checks_its_files_before_it_changes_anything(self):
        package = self.package()
        for _ in self.tampered(package):
            self.refused(f'bash {package}/install.sh', 'nothing was changed')
        self.ok(f'cp -r {package} /home/che/copy')
        self.refused('bash /home/che/copy/install.sh', 'nothing was changed')

    def install(self):
        self.ok(f'bash {self.package()}/install.sh')

    def test_new_vps(self):
        self.install()
        log = self.ok('cat /fake/log')
        self.assertIn('docker pull eclipse-mosquitto:2\n', log)
        self.assertNotIn('compose up', log)
        self.assertEqual(self.ok(f'cut -d: -f1 {ROOT}/config/passwords').split(),
                         ['care-backend', 'gateway-a', 'gateway-b'])
        self.assertEqual(self.ok(f'stat -c "%u %a" {ROOT} {ROOT}/gateway_account.py {ROOT}/admin/gateway-a.env '
                                 f'{ROOT}/config/acl').split('\n')[:-1], ['0 750', '0 644', '0 600', '1883 640'])
        self.assertEqual(self.ok('stat -c "%u %a" /home/che/.config/kumi-care/ca.crt'), '1000 644\n')
        self.ok(f'cmp /home/che/.config/kumi-care/ca.crt {ROOT}/ca/ca.crt')
        for name in ('gateway-a', 'gateway-b'):
            self.assertIn('unchanged', self.ok(f'python3 -I {ROOT}/gateway_account.py add {name}'))
        self.ok('test ! -e /fake/planted')
        # The planted modules do work: this is what -I prevents.
        self.bash("echo 'import secrets' | python3 -")
        self.ok('test -e /fake/planted')

    def test_installer_never_writes_through_a_link_of_che(self):
        self.ok('ln -s /etc /home/che/.config', user='1000:1000')
        self.assertIn('Warning', self.ok(f'bash {self.package()}/install.sh'))
        self.ok('test ! -e /etc/kumi-care')

    def test_account_script_refuses_what_somebody_else_can_change(self):
        self.install()
        script = f'{ROOT}/gateway_account.py'
        files = ('gateway_account.py', '.env', 'admin', 'admin/backend.env', 'admin/gateway-a.env', 'ca/ca.crt',
                 'config', 'config/acl', 'config/passwords')
        for change in (f'chmod o+w {ROOT}', 'chmod o+w /opt/kumi-care', f'rm {ROOT}/.env',
                       f'rm {ROOT}/config/passwords; ln -s {ROOT}/ca/ca.key {ROOT}/config/passwords',
                       *self.child_changes(files)):
            with self.changed(change):
                for action in ('add', 'rotate', 'revoke', 'check'):
                    self.refused(f'python3 -I {script} {action} gateway-a', 'Refused')
        self.ok(f'cp {script} /home/che/')
        self.refused('python3 -I /home/che/gateway_account.py add gateway-a', 'Refused')
        code, _ = self.bash('python3 -I /home/che/gateway_account.py add gateway-a', user='1000:1000')
        self.assertNotEqual(code, 0)

    def test_certificate_renewal(self):
        self.install()
        renew = block('renew')
        old = self.ok(f'cat {ROOT}/certs/server.crt')
        # Links that the broker user could plant in its own directory.
        self.ok('echo canary > /root/canary; for name in server.crt.next server.crt.previous; do '
                f'ln -s /root/canary {ROOT}/certs/$name; done; chown -h 1883 {ROOT}/certs/server.crt.*')
        for running in ('caddy', 'kumi-care-mosquitto'):
            self.ok(f': > /fake/log; echo {running} > /fake/running')
            before = self.ok(f'cat {ROOT}/certs/server.crt')
            self.ok(renew)
            self.assertNotEqual(self.ok(f'cat {ROOT}/certs/server.crt'), before)
            self.assertEqual(self.ok(f'cat {ROOT}/ca/server.crt.previous'), before)
            self.assertEqual('--signal HUP' in self.ok('cat /fake/log'), running == 'kumi-care-mosquitto')
        self.assertNotEqual(before, old)
        self.assertEqual(self.ok(f'stat -c "%u:%g %a %F" {ROOT}/certs/server.crt'), '1883:1883 640 regular file\n')
        self.assertEqual(self.ok('cat /root/canary; stat -c "%u %a" /root/canary'), 'canary\n0 644\n')
        # A certificate for another name never replaces the current one, nor does a link.
        before = self.ok(f'cat {ROOT}/certs/server.crt')
        self.ok(f'cp {ROOT}/ca/server.ext /good-ext; echo subjectAltName=DNS:wrong > {ROOT}/ca/server.ext')
        self.assertNotEqual(self.bash(renew)[0], 0)
        self.assertEqual(self.ok(f'cat {ROOT}/certs/server.crt'), before)
        self.ok(f'cp /good-ext {ROOT}/ca/server.ext; ln -sf /root/canary {ROOT}/certs/server.crt')
        self.assertNotEqual(self.bash(renew)[0], 0)
        self.assertEqual(self.ok('cat /root/canary'), 'canary\n')
