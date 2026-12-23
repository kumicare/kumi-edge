#!/usr/bin/env python3
"""Manage the MQTT account of one board. Run on the VPS with `sudo python3 -I`.

    add      create the account, or repair its ACL rule; keeps an existing password
    rotate   replace the password of an existing account
    revoke   remove the account, its ACL rule and its credentials file
    check    prove with a running broker what the listed accounts can and cannot do

Passwords go only to root-only files, never to arguments, output or logs.
The broker is reloaded if it runs and is never started.
Refuses to run if anybody but root can change this file or the broker directory.
"""
import argparse
import base64
import fcntl
import hashlib
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys

ROOT = Path('/opt/kumi-care/mosquitto')
CONTAINER = 'kumi-care-mosquitto'
HOST = 'kumi.kumiland.cloud'
PORT = 8883  # boards
BACKEND_PORT = 8884  # kumi-center, loopback only
HOME_ID = 'main'
DEVICE_ID = 'front-door'
OLD_TOPIC = 'care/v1/home/main/device/front-door/event'
# The prefix keeps every other account out of reach. 48 is the firmware client ID limit.
GATEWAY_ID = re.compile(r'gateway-[a-z0-9-]{1,40}')


class Refused(Exception):
    """Nothing was changed."""


def unsafe_path():
    """The first file or directory that somebody else could change, or None.

    Links count as unsafe, because their mode is always 777. The broker user 1883 has config/,
    since Mosquitto wants to own these files; its container mounts them read-only.
    """
    script, config = Path(os.path.abspath(__file__)), ROOT / 'config'
    places = [(path, (0,)) for path in (
        *reversed(script.parents), script, *reversed(ROOT.parents), ROOT, ROOT / '.env',
        ROOT / 'ca', ROOT / 'ca/ca.crt', ROOT / 'admin', ROOT / 'admin/backend.env', *(ROOT / 'admin').glob('*'))]
    places += [(path, (0, 1883)) for path in (config, config / 'acl', config / 'passwords')]
    for path, owners in places:
        try:
            info = path.lstat()
        except OSError:
            return path
        if info.st_uid not in owners or info.st_mode & 0o022:
            return path
    return None


def topic(gateway):
    return f'care/observation/v1/home/{HOME_ID}/gateway/{gateway}/device/{DEVICE_ID}'


def replace_file(path, text, like=None):
    """Atomic replace. Owner and mode come from `like`, otherwise private to root."""
    temporary = path.with_name(f'.{path.name}.next')
    temporary.unlink(missing_ok=True)
    fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, 'w') as out:
            if like:
                info = like.stat()
                os.fchown(fd, info.st_uid, info.st_gid)
                os.fchmod(fd, info.st_mode & 0o777)
            out.write(text)
            out.flush()
            os.fsync(fd)
        os.replace(temporary, path)
    finally:
        temporary.unlink(missing_ok=True)


def hashed(password, salt=None, iterations=1000):
    """Mosquitto's PBKDF2-SHA512 password format."""
    salt = salt or secrets.token_bytes(12)
    digest = hashlib.pbkdf2_hmac('sha512', password.encode(), salt, iterations)
    return f'$7${iterations}${base64.b64encode(salt).decode()}${base64.b64encode(digest).decode()}'


def matches(password, stored):
    try:
        _, kind, iterations, salt, _ = stored.split('$')
        return kind == '7' and secrets.compare_digest(
            hashed(password, base64.b64decode(salt), int(iterations)), stored)
    except ValueError:
        return False


def read_env(path):
    return dict(line.split('=', 1) for line in path.read_text().splitlines() if '=' in line)


def without_rule(acl, gateway):
    """ACL text without this gateway's block. Refuses a block that this script did not write."""
    lines = acl.splitlines()
    names = [line.split() for line in lines]
    starts = [i for i, words in enumerate(names) if words == ['user', gateway]]
    if not starts:
        return acl
    start = starts[0]
    end = next((i for i in range(start + 1, len(lines)) if names[i][:1] == ['user']), len(lines))
    rules = [line for line in lines[start + 1:end] if line.strip() and not line.startswith('#')]
    if len(starts) > 1 or rules != [f'topic write {topic(gateway)}'] or lines[start + 1] != rules[0]:
        raise Refused(f'Unexpected ACL rules for {gateway}; inspect the acl file.')
    # Drops only the two lines and the blank line after them, so comments stay.
    after = start + 2
    if after < len(lines) and not lines[after].strip():
        after += 1
    return '\n'.join(lines[:start] + lines[after:]).rstrip('\n') + '\n'


def with_rule(acl, gateway):
    if without_rule(acl, gateway) != acl:
        return acl
    return f'{acl.rstrip()}\n\nuser {gateway}\ntopic write {topic(gateway)}\n'


def only_expected_rule(acl, gateway):
    """True if this gateway has its one rule and no `pattern` applies to every account."""
    try:
        return without_rule(acl, gateway) != acl and not re.search(r'^\s*pattern\b', acl, re.M)
    except Refused:
        return False


def reload_broker():
    names = subprocess.run(['docker', 'ps', '--format', '{{.Names}}'], check=True,
                           capture_output=True, text=True).stdout.split()
    if CONTAINER not in names:
        print('Broker is not running and was not started. It reads the files at its next start.')
        return
    # Mosquitto disconnects only clients whose password is no longer valid.
    subprocess.run(['docker', 'kill', '--signal', 'HUP', CONTAINER], check=True, capture_output=True)
    print('Broker reloaded.')


def change(action, gateway):
    passwords, acl = ROOT / 'config/passwords', ROOT / 'config/acl'
    credentials = ROOT / f'admin/{gateway}.env'
    lines = passwords.read_text().splitlines()
    stored = [line.split(':', 1)[1] for line in lines if line.split(':', 1)[0] == gateway]
    others = [line for line in lines if line.split(':', 1)[0] != gateway]
    old_acl = acl.read_text()
    if len(stored) > 1:
        raise Refused(f'{gateway} is listed twice in the password file; inspect it.')

    if action == 'revoke':
        new_acl = without_rule(old_acl, gateway)
        replace_file(passwords, ''.join(f'{line}\n' for line in others), like=passwords)
        replace_file(acl, new_acl, like=acl)
        credentials.unlink(missing_ok=True)
        reload_broker()
        print(f'{gateway} revoked.')
        return

    new_acl = with_rule(old_acl, gateway)
    if action == 'rotate' and not stored:
        raise Refused(f'{gateway} does not exist; use add.')
    keep = action == 'add' and stored
    if keep and not (credentials.exists() and
                     matches(read_env(credentials).get('MQTT_PASSWORD', ''), stored[0])):
        raise Refused(f'{gateway} exists but {credentials} does not match it; use rotate.')
    if not keep:
        password = secrets.token_hex(32)  # 64 characters, the firmware limit
        replace_file(credentials, (
            f'MQTT_HOST={HOST}\nMQTT_PORT={PORT}\nMQTT_CLIENT_ID={gateway}\n'
            f'MQTT_USERNAME={gateway}\nMQTT_PASSWORD={password}\n'
            f'CARE_HOME_ID={HOME_ID}\nCARE_GATEWAY_ID={gateway}\nCARE_DEVICE_ID={DEVICE_ID}\n'))
        lines = others + [f'{gateway}:{hashed(password)}']
    replace_file(acl, new_acl, like=acl)
    replace_file(passwords, ''.join(f'{line}\n' for line in lines), like=passwords)
    reload_broker()
    print(f'{gateway} ready. ' + ('Password unchanged.' if keep else f'Credentials: {credentials}'))


# Runs in a throwaway container. Passwords arrive on stdin and stay in its memory.
# Readers leave a persistent session first, so nothing depends on timing, and collect it
# afterwards. They use the loopback listener, which keeps their client IDs. Writers use the
# board listener and offer the client ID of kumi-center's stand-in: if the broker accepted
# that ID, the stand-in would lose its session and every "reaches care-backend" line fails.
CHECK = r'''
set -eu
umask 077
common="-V 5 -q 1 -h $HOST --cafile /tmp/ca.crt"
printf '%s' "$CA" > /tmp/ca.crt
users=''
while read -r user password; do
  mkdir "/tmp/$user"
  for tool in pub sub; do
    printf -- '-u %s\n-P %s\n' "$user" "$password" > "/tmp/$user/mosquitto_$tool"
  done
  users="$users $user"
done
reader() {
  user=$1; shift
  filters="-t # -t \$SYS/#"
  [ "$user" != care-backend ] || filters="-t $READ"
  XDG_CONFIG_HOME="/tmp/$user" mosquitto_sub $common -p "$BACKEND_PORT" -i "acl-check-$user" -c $filters "$@"
}
for user in $users; do
  if reader "$user" -x 60 -E >/dev/null 2>&1; then echo "subscribed $user"; fi
done
for user in $users; do
  [ "$user" != care-backend ] || continue
  for topic in $(echo "$TOPICS" | sed "s/GATEWAY/$user/g"); do
    if out=$(XDG_CONFIG_HOME="/tmp/$user" mosquitto_pub $common -p "$PORT" -i acl-check-care-backend \
        -t "$topic" -m "acl-check-$user" 2>&1)
    then code=0; else code=$?; fi
    case "$out" in *'ot authorized'*) result=denied;; '') result=accepted;; *) result=error;; esac
    [ "$code" = 0 ] || [ "$result" = denied ] || result=error
    echo "write $user $topic $result"
  done
done
for user in $users; do
  if reader "$user" -x 0 -W 3 -F "read $user %t %p" 2>/dev/null; then code=0; else code=$?; fi
  echo "listened $user $code"  # 27: connected and waited until the timeout
done
'''


def check(gateways):
    """Prints one line per rule and board. Every rule needs positive evidence to pass."""
    accounts = {'care-backend': 'backend', **{gateway: gateway for gateway in gateways}}
    secrets_in = ''.join(f"{user} {read_env(ROOT / f'admin/{name}.env')['MQTT_PASSWORD']}\n"
                         for user, name in accounts.items())
    denied = {'topic of another board': topic('gateway-not-this-one'),
              'other device': f'{topic("GATEWAY")}-other',
              'old v1 topic': OLD_TOPIC}
    env = {'HOST': HOST, 'PORT': PORT, 'BACKEND_PORT': BACKEND_PORT,
           'CA': (ROOT / 'ca/ca.crt').read_text(),
           'READ': f'care/observation/v1/home/{HOME_ID}/gateway/+/device/+',
           'TOPICS': ' '.join([topic('GATEWAY'), *denied.values()])}
    command = ['docker', 'run', '--rm', '-i', '--pull=never', '--network', 'host', '--read-only',
               '--tmpfs', '/tmp', '--add-host', f'{HOST}:127.0.0.1', '--entrypoint', 'sh']
    for name, value in env.items():
        command += ['-e', f'{name}={value}']
    seen = subprocess.run(command + [read_env(ROOT / '.env')['MOSQUITTO_IMAGE'], '-c', CHECK],
                          input=secrets_in, capture_output=True, text=True, timeout=120
                          ).stdout.splitlines()
    acl = (ROOT / 'config/acl').read_text()

    delivered = {g: f'read care-backend {topic(g)} acl-check-{g}' in seen for g in gateways}
    passed = True
    for gateway in gateways:
        results = {
            'acl file has exactly the expected rule': only_expected_rule(acl, gateway),
            'own topic accepted': f'write {gateway} {topic(gateway)} accepted' in seen,
            'own topic reaches care-backend': delivered[gateway],
            # Valid only if the messages existed and this board really listened.
            'reads nothing': (all(delivered.values()) and f'subscribed {gateway}' in seen
                              and f'listened {gateway} 27' in seen
                              and not any(line.startswith(f'read {gateway} ') for line in seen))}
        for name, target in denied.items():
            target = target.replace('GATEWAY', gateway)
            results[f'{name} denied'] = f'write {gateway} {target} denied' in seen
        for name, good in results.items():
            print('PASS' if good else 'FAIL', gateway, name)
            passed = passed and good
    if not passed:
        print('Inspect: sudo docker logs --since 5m ' + CONTAINER)
    return passed


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('action', choices=('add', 'rotate', 'revoke', 'check'))
    parser.add_argument('gateway', nargs='+', help='for example gateway-a')
    args = parser.parse_args(argv)
    try:
        if not all(GATEWAY_ID.fullmatch(gateway) for gateway in args.gateway):
            raise Refused('A gateway ID is gateway- plus 1 to 40 of a-z, 0-9 and "-".')
        if args.action == 'check':
            return 0 if check(args.gateway) else 1
        if len(args.gateway) != 1:
            raise Refused(f'{args.action} takes exactly one gateway.')
        with open(ROOT / 'admin/gateway-account.lock', 'w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            change(args.action, args.gateway[0])
    except Refused as error:
        print(f'Refused: {error}', file=sys.stderr)
        return 1
    except BlockingIOError:
        print('Refused: another account change is running.', file=sys.stderr)
        return 1
    except subprocess.CalledProcessError:
        print('Files are updated but the broker was not reloaded. Repeat with add (or revoke).',
              file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    if os.geteuid() != 0:
        sys.exit('Run with sudo.')
    if unsafe := unsafe_path():
        sys.exit(f'Refused: {unsafe} is missing, a link, or somebody else can change it.')
    os.umask(0o077)
    sys.exit(main())
