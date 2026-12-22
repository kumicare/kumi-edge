"""Runs gateway_account.py on the files of the stand-in VPS volume. Used by vps.sh."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from support import account

VPS = '/opt/kumi-care/mosquitto'
FILES = ['.env', 'ca/ca.crt', 'config/acl', 'config/passwords',
         'admin/backend.env', 'admin/gateway-a.env', 'admin/gateway-b.env']


def shell(script, data=b''):  # never the caller's stdin, which holds the README block
    return subprocess.run(['docker', 'exec', '-i', os.environ['HELPER'], 'sh', '-c', script],
                          input=data, capture_output=True)


def main():
    broker = os.environ['BROKER']
    with tempfile.TemporaryDirectory() as directory:
        root = account.ROOT = Path(directory)
        account.CONTAINER = broker
        for name in FILES:
            (root / name).parent.mkdir(exist_ok=True)
            found = shell(f'cat {VPS}/{name}')
            if found.returncode == 0:
                (root / name).write_bytes(found.stdout)
        if sys.argv[1] == 'check':
            for constant, port in (('PORT', '8883'), ('BACKEND_PORT', '9884')):
                line = subprocess.run(['docker', 'port', broker, port], check=True,
                                      capture_output=True, text=True).stdout
                setattr(account, constant, int(line.split(':')[1]))
        code = account.main(sys.argv[1:])
        for name in FILES:
            if (root / name).exists():
                shell(f'cat > {VPS}/{name}', (root / name).read_bytes()).check_returncode()
    return code


if __name__ == '__main__':
    sys.exit(main())
