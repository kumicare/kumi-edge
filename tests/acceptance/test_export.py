"""export.sql: the text always, and the result on a throwaway local PostgreSQL if a schema is given.

KUMI_CENTER_MIGRATIONS=/path/to/kumi-center/sql/supabase/migrations python -m unittest tests.acceptance.test_export
"""
import contextlib
import io
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'acceptance'))
import report  # noqa: E402
from tests.acceptance.synthetic import START, Run, as_csv  # noqa: E402

SQL = (ROOT / 'tools' / 'acceptance' / 'export.sql').read_text()
MIGRATIONS = os.environ.get('KUMI_CENTER_MIGRATIONS')
IMAGE = os.environ.get('KUMI_POSTGRES_IMAGE', 'public.ecr.aws/supabase/postgres:17.6.1.113')
TIME = "timestamptz '2000-01-01 00:00:00+08'"


def with_times(start, end):
    first, middle, last = SQL.split(TIME)
    return f'{first}to_timestamp({start!r}){middle}to_timestamp({end!r}){last}'


class ExportText(unittest.TestCase):
    def test_one_read_only_statement(self):
        code = re.sub('--.*', '', SQL)
        self.assertEqual(code.strip().count(';'), 1)
        self.assertTrue(code.strip().startswith('with span as (') and code.strip().endswith(';'))
        self.assertIsNone(re.search(r'\b(insert|update|delete|alter|drop|grant|call|do|set|into|for)\b', code, re.I))

    def test_no_private_column(self):
        code = re.sub('--.*', '', SQL)
        self.assertIsNone(re.search(r'payload|request_body|retry_key|digest|rssi|boot_id|last_result|lease|\*', code))
        # Used to join and to name the board A or B, but not selected into the result.
        result = code[code.index('select json_build_object'):]
        self.assertIsNone(re.search(r'_id\b|counter|gateway', result))


@unittest.skipUnless(MIGRATIONS, 'set KUMI_CENTER_MIGRATIONS to test with a throwaway PostgreSQL')
class ExportResult(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.password = secrets.token_hex(16)
        cls.container = subprocess.run(
            ['docker', 'run', '-d', '--rm', '--pull=never', '--network', 'none', '-e',
             'POSTGRES_PASSWORD=' + cls.password, IMAGE], check=True, capture_output=True, text=True).stdout.strip()
        cls.addClassCleanup(subprocess.run, ['docker', 'stop', cls.container], check=True, capture_output=True)
        for _ in range(60):  # the image first starts a temporary server without TCP
            if cls.psql('select 1', check=False).returncode == 0:
                break
            time.sleep(1)
        for path in sorted(Path(MIGRATIONS).glob('*.sql')):
            cls.psql(path.read_text(), '--single-transaction')
        cls.psql('grant kumi_center_runtime to postgres')

    @classmethod
    def psql(cls, text, *options, check=True):
        done = subprocess.run(
            ['docker', 'exec', '-i', '-e', 'PGPASSWORD=' + cls.password, cls.container, 'psql', '-XqAt', '-v',
             'ON_ERROR_STOP=1', '-h', '127.0.0.1', '-U', 'postgres', *options, '-f', '-'],
            input=text, capture_output=True, text=True)
        if check and done.returncode:
            raise AssertionError(done.stderr)
        return done

    def store(self, run, source='XIAOMI_BLE', epoch=1):
        """Writes a run as kumi-center does: a transition, its frame, one record per board, a notification."""
        out = []
        key = '{:08d}-0000-4000-8000-{:012d}'.format
        for index, item in enumerate(run.transitions):
            transition, digest = key(epoch, index), f'{epoch * 1000 + index:064x}'
            out.append(f"insert into kumi_care.door_transition values ('{transition}', 'main', 'front-door', "
                       f"'{source}', {epoch}, {index}, '{item['state']}', to_timestamp({item['occurred']!r}), "
                       f"to_timestamp({item['created']!r}));")
            out.append(f"insert into kumi_care.sensor_frame values ('main', 'front-door', '{source}', {epoch}, "
                       f"{index}, '{digest}', '{transition}');")
            for number, board in enumerate('ab', 1):
                out.append(
                    'insert into kumi_care.observation (observation_id, home_id, gateway_id, device_id, boot_id, '
                    'boot_counter, sequence, event_type, clock_quality, observed_at, monotonic_ms, rssi, digest, '
                    'authenticated, sensor_frame_counter, sensor_extended_counter, source, payload, received_at, '
                    f"outcome, epoch) values ('{key(epoch + 100 * number, index)}', 'main', 'gateway-{board}', "
                    f"'front-door', '{key(number, 0)}', 1, {index + 1}, '{item['state']}', 'SYNCED', "
                    f"to_timestamp({item['occurred']!r}), 1, -50, '{digest}', true, {index}, 0, '{source}', "
                    f"'{{\"secret\": \"synthetic-wifi\"}}', to_timestamp({item['created']!r}), "
                    f"'{'NEW_TRANSITION' if board == 'a' else 'SAME_FRAME'}', {epoch});")
            if source == 'XIAOMI_BLE':
                out.append(
                    'insert into kumi_care.notification (event_id, home_id, retry_key, request_body, kind, '
                    f"transition_id, status, accepted_at, created_at) values ('{transition}', 'main', "
                    f"gen_random_uuid(), 'synthetic message', 'EVENT', '{transition}', 'ACCEPTED', "
                    f"to_timestamp({item['created'] + 1!r}), to_timestamp({item['created']!r}));")
        self.psql('\n'.join(out), '--single-transaction')

    def test_the_export_of_a_stored_run_passes(self):
        run = Run(start=time.time() // 1 - 5000)
        self.store(run)
        self.store(run, 'SYNTHETIC_OBSERVATION', epoch=3)
        self.store(Run(1, start=run.start - 3000), epoch=2)  # another day, outside the times
        changes = 'select count(*), sum(xmin::text::bigint) from kumi_care.observation'
        before = self.psql(changes).stdout
        text = with_times(run.start, run.end)
        for role in ('postgres', 'kumi_center_runtime'):
            value = self.psql(f'set role {role};\nset default_transaction_read_only = on;\n{text}').stdout.strip()
            self.assertIsNone(re.search('secret|synthetic-wifi|message|gateway|0000-4000', value))
            with tempfile.TemporaryDirectory() as name:
                run.write(Path(name))
                (Path(name) / 'export.csv').write_text(as_csv(value))
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    code = report.main(['both', name])
            self.assertEqual(code, 0, out.getvalue())
            self.assertRegex(out.getvalue(), r'Records in kumi-center +20 +20\n')
            self.assertIn('Note: 40 test records were not counted', out.getvalue())
        self.assertEqual(before, self.psql(changes).stdout)

    def test_unlinked_rows_and_an_empty_time_span(self):
        at = START + 86400
        self.psql(f"""
insert into kumi_care.observation (observation_id, home_id, gateway_id, device_id, boot_id, boot_counter, sequence,
  event_type, clock_quality, monotonic_ms, rssi, digest, authenticated, sensor_frame_counter, sensor_extended_counter,
  source, payload, received_at, outcome)
values ('99999999-0000-4000-8000-000000000001', 'main', 'synthetic-gateway-name', 'front-door',
  '99999999-0000-4000-8000-000000000002', 1, 1, 'OPEN', 'UNSYNCED', 1, -50, repeat('f', 64), true, 1, 0,
  'XIAOMI_BLE', '{{}}', to_timestamp({at!r}), 'AMBIGUOUS');
insert into kumi_care.notification (event_id, home_id, retry_key, request_body, kind, created_at)
values ('99999999-0000-4000-8000-000000000001', 'main', gen_random_uuid(), 'x', 'CHECK_DOOR', to_timestamp({at!r}));""")
        path = Path(self.enterContext(tempfile.TemporaryDirectory())) / 'export.csv'
        path.write_text(self.psql(with_times(at - 1.0, at + 1.0)).stdout)
        export = report.read_export(path)
        self.assertEqual(export.observations, [report.Observation('other', 'XIAOMI_BLE', None, None, at)])
        self.assertEqual(export.notifications, [report.Notification('CHECK_DOOR', None, 'PENDING', None)])
        path.write_text(self.psql(SQL).stdout)
        export = report.read_export(path)
        self.assertEqual((export.transitions, export.observations, export.notifications), ([], [], []))


if __name__ == '__main__':
    unittest.main()
