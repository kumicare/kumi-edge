"""Loads the account script and prepares a generated broker directory."""
import contextlib
import importlib.util
import io
from pathlib import Path
import secrets
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[2]
DEPLOY = REPO / 'deploy/mosquitto'

spec = importlib.util.spec_from_file_location('gateway_account', DEPLOY / 'gateway_account.py')
account = importlib.util.module_from_spec(spec)
spec.loader.exec_module(account)


def make_root(root):
    """The files that install.sh leaves behind, with generated test passwords."""
    for name in ('config', 'certs', 'ca', 'admin'):
        (root / name).mkdir()
    backend = secrets.token_hex(32)
    (root / 'config/acl').write_text((DEPLOY / 'acl').read_text())
    (root / 'config/passwords').write_text(f'care-backend:{account.hashed(backend)}\n')
    (root / 'admin/backend.env').write_text(f'MQTT_USERNAME=care-backend\nMQTT_PASSWORD={backend}\n')
    for name in ('acl', 'passwords'):
        (root / 'config' / name).chmod(0o640)


def run(root, *argv, reload=None):
    """Returns the exit code and everything the script printed."""
    printed = io.StringIO()
    with patch.object(account, 'ROOT', root), \
            patch.object(account, 'reload_broker', reload or (lambda: None)), \
            contextlib.redirect_stdout(printed), contextlib.redirect_stderr(printed):
        code = account.main(argv)
    return code, printed.getvalue()


def password(root, gateway):
    name = 'backend' if gateway == 'care-backend' else gateway
    return account.read_env(root / f'admin/{name}.env')['MQTT_PASSWORD']
