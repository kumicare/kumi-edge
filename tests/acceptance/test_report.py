"""The acceptance report with invented runs. No board, database or phone is involved."""
import contextlib
import io
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools' / 'acceptance'))
import report  # noqa: E402
from tests.acceptance.synthetic import PRIVATE, START, Run, clock  # noqa: E402


class ReportTest(unittest.TestCase):
    def report(self, run, step='both', change=None):
        with tempfile.TemporaryDirectory() as name:
            folder = Path(name)
            run.write(folder)
            if change:
                change(folder)
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = report.main([step, name])
        text = out.getvalue()
        for word in PRIVATE + (name, '2030'):
            self.assertNotIn(word, text)
        self.assertIsNone(re.search(r'[0-9a-f]{8}-[0-9a-f]{4}|\d\d:\d\d', text), text)
        self.assertEqual({0: 'PASSED', 1: 'NOT PASSED', 3: 'INCOMPLETE'}[code], text.splitlines()[-1][len('Result: '):])
        return code, text

    def check(self, run, code, *expected, step='both', change=None):
        got, text = self.report(run, step, change)
        self.assertEqual(got, code, text)
        for part in expected:
            self.assertRegex(text, part)
        if code == 0:
            self.assertNotIn('Problem', text)
        return text

    # Complete runs

    def test_ten_cycles_pass(self):
        self.check(Run(), 0, r'Changes in kumi-center +20 +20 +0 +0 +0\n', r'Messages on the phone +20 +20 +0 +0 +0\n',
                   r'Door changes heard +20/20 +20/20\n', r'confirmed by the broker +20 +20\n', r'Restarts +0 +0\n',
                   r'Firmware build +0123abca +0123abcb\n', 'from the door to LINE: 2 s')

    def test_one_board_can_miss_changes(self):
        run = Run()
        run.observations = [row for row in run.observations if row['board'] == 'A' or row['ref'] > 2]
        self.check(run, 0, r'Door changes heard +20/20 +18/20')

    def test_a_run_over_midnight(self):
        self.check(Run(start=START + 4 * 3600 - 60), 0)

    def test_one_board_alone(self):
        self.check(Run(1, 'A'), 0, r'phone +2 +2', step='single-A')
        self.check(Run(1, 'B'), 0, step='single-B')

    def test_json_export_and_several_logs_of_one_board(self):
        def change(folder):
            run = Run()
            (folder / 'export.csv').write_text(json.dumps(run.export()))
            run.boards['A'].update(first=START + 100)
            old = min((folder / 'logs').iterdir(), key=lambda path: 'gateway-a' not in path.read_text())
            lines = old.read_text().splitlines(True)
            old.write_text(''.join(line for line in lines if line < clock(START + 90, '%H:%M:%S')))
            (folder / 'logs' / clock(START + 99, 'device-monitor-%y%m%d-%H%M%S.log')).write_text(run.log('A'))
        self.check(Run(), 0, r'Restarts +1 +0', change=change)

    # Notifications and messages

    def test_missing_notification(self):
        run = Run()
        run.forget(7, 'notifications')
        del run.phone[6]
        self.check(run, 1, r'Changes in kumi-center +20 +20 +0', r'Notifications created +20 +19 +1 +0 +0',
                   r'Messages on the phone +20 +19 +1 +0 +0')

    def test_missing_message_on_the_phone(self):
        run = Run()
        del run.phone[19]
        self.check(run, 1, r'Accepted by LINE +20 +20 +0', r'Messages on the phone +20 +19 +1 +0 +0')

    def test_duplicate_message(self):
        run = Run()
        run.phone.append(run.phone[3])
        self.check(run, 1, r'Messages on the phone +20 +20 +0 +1 +0')

    def test_a_duplicate_does_not_hide_a_missing_message(self):
        run = Run()
        run.phone[4] = run.phone[2]
        self.check(run, 1, r'Messages on the phone +20 +19 +1 +1 +0')

    def test_message_with_the_wrong_state(self):
        run = Run()
        run.phone[6] = (run.phone[6][0], 'CLOSED')
        self.check(run, 1, r'Messages on the phone +20 +19 +1 +0 +1')

    def test_duplicate_notification(self):
        run = Run()
        run.notifications.append(dict(run.notifications[0]))
        self.check(run, 1, r'Notifications created +20 +20 +0 +1 +0')

    def test_two_transitions_for_one_change(self):
        run = Run()
        run.transitions.append(dict(run.transitions[4], ref=99))
        self.check(run, 1, r'Changes in kumi-center +20 +20 +0 +1 +0')

    def test_unexpected_transition(self):
        for at, state in ((START - 30, 'CLOSED'), (START + 380, 'OPEN'), (START + 40, 'LEFT_OPEN')):
            with self.subTest(state=state):
                run = Run()
                run.transitions.append(dict(ref=99, source='XIAOMI_BLE', state=state, occurred=at, created=at))
                self.check(run, 1, r'Changes in kumi-center +20 +20 +0 +0 +1')

    def test_message_or_notice_without_a_change(self):
        run = Run()
        run.phone.append((clock(START + 99), 'OTHER'))
        run.notifications.append(dict(kind='CHECK_DOOR', ref=None, status='ACCEPTED', accepted=START + 99))
        self.check(run, 1, r'Notifications created +20 +20 +0 +0 +1', r'Messages on the phone +20 +20 +0 +0 +1')
        run = Run()
        run.phone[5] = (clock(START + 9999), 'CLOSED')
        self.check(run, 1, r'Messages on the phone +20 +19 +1 +0 +1')

    def test_refused_by_line(self):
        for status in ('FAILED', 'EXPIRED'):
            run = Run()
            run.notifications[2].update(status=status, accepted=None)
            self.check(run, 1, r'Accepted by LINE +20 +19 +1', '1 notifications were not accepted')

    # Late delivery

    def test_late_message_about_the_right_change(self):
        run = Run()
        run.transitions[8]['created'] += 190
        run.notifications[8]['accepted'] += 190
        for row in run.observations:
            if row['ref'] == 9:
                row['received'] += 190
        run.phone[8] = (clock(run.transitions[8]['occurred'], '%Y/%m/%d %H:%M'), 'OPEN')
        self.check(run, 0, r'Records over 60 s late +1 +1', 'from the door to LINE: 192 s')

    def test_order_of_the_list_does_not_matter(self):
        run = Run()  # Changes 1 and 3 are both openings in the first minute.
        run.phone[2] = (clock(START + 31, '%Y/%m/%d %H:%M'), 'OPEN')
        run.phone.reverse()
        self.check(run, 0)

    def test_old_change_told_as_news(self):
        run = Run()
        run.transitions[8]['created'] = run.transitions[10]['created'] + 1
        self.check(run, 1, '1 messages told an old change as if it were new')
        run = Run()
        run.transitions[19]['created'] += 301
        self.check(run, 1, '1 messages told an old change as if it were new')

    def test_message_time_is_from_the_first_report(self):
        run = Run()  # The other board heard the change earlier, but its record came later.
        run.transitions[3]['occurred'] -= 1
        self.check(run, 0)

    def test_message_without_a_time(self):
        run = Run()
        run.transitions[3]['occurred'] = None
        for row in run.observations:
            if row['ref'] == 4:
                row['observed'] = None
        run.phone[3] = ('?', 'CLOSED')
        self.check(run, 0)
        run.phone[3] = (clock(run.transitions[3]['created'], '%Y-%m-%d %H:%M'), 'CLOSED')
        self.check(run, 0)

    # One board offline

    def offline(self):
        run = Run(1, 'A')
        for ref in (1, 2):
            run.hear('B', ref, None, START + 200)
        run.boards['B'] = dict(run.boards['A'], first=START + 190, gateway='gateway-b')
        run.end, run.watched = START + 510, clock(START + 510)
        return run

    def test_board_offline_and_back(self):
        self.check(self.offline(), 0, r'Door changes heard +2/2 +2/2', r'60 s late +0 +2', step='offline-B')

    def test_offline_board_must_send_its_old_records(self):
        run = self.offline()
        for row in run.observations:
            row['received'] = START + 30
        self.check(run, 3, 'board B sent no late record', step='offline-B')
        run = self.offline()
        run.boards['B']['pending'] = 2
        self.check(run, 3, 'board B still has unsent records', step='offline-B')
        run = self.offline()
        del run.boards['B']
        self.check(run, 3, 'log of board B is missing', step='offline-B')

    def test_an_offline_board_is_not_the_full_check(self):
        run = Run(10, 'A')
        self.check(run, 3, 'log of board B', 'board B reported no door change')
        run.boards['B'] = dict(run.boards['A'], gateway='gateway-b')
        self.check(run, 3, 'board B reported no door change')

    def test_the_other_board_must_be_off_for_the_single_check(self):
        self.check(Run(1), 3, 'board B also sent records', step='single-A')

    # Synthetic records

    def test_synthetic_records_do_not_count(self):
        run = Run()
        for row in run.transitions + run.observations:
            row['source'] = 'SYNTHETIC_OBSERVATION'
        self.check(run, 3, r'Changes in kumi-center +20 +0 +20', '40 test records were not counted')
        run = Run()
        run.transitions[0]['source'] = 'SYNTHETIC_OBSERVATION'
        self.check(run, 1, r'Changes in kumi-center +20 +19 +1')

    def test_synthetic_records_beside_a_good_run(self):
        run = Run()
        run.transitions.append(
            dict(ref=99, source='SYNTHETIC_OBSERVATION', state='OPEN', occurred=START, created=START))
        run.hear('A', 99, START, START, 'SYNTHETIC_OBSERVATION')
        self.check(run, 0, 'Note: 1 test records were not counted')

    # Incomplete input

    def test_missing_files(self):
        for name in ('door.csv', 'phone.csv', 'export.csv'):
            self.check(Run(), 3, name + ' is missing', change=lambda folder: (folder / name).unlink())

    def test_missing_or_short_log(self):
        run = Run()
        del run.boards['B']
        self.check(run, 3, 'the log of board B is missing')
        for change in (dict(first=START + 10), dict(last=START + 200), dict(skip=(START + 50, START + 150))):
            run = Run()
            run.boards['A'].update(change)
            self.check(run, 3, 'the log of board A does not cover the whole run')

    def test_log_of_another_board(self):
        for gateway in ('synthetic-gateway-name', 'gateway-a'):
            run = Run()
            run.boards['B']['gateway'] = gateway
            self.check(run, 3, 'does not show the reports of|log of board B is missing')

    def test_renamed_log(self):
        def rename(folder):
            next((folder / 'logs').iterdir()).rename(folder / 'logs' / 'synthetic-board.log')
        self.check(Run(), 3, r'file \d in logs/ does not have the name', change=rename)

    def test_unsent_records(self):
        run = Run()
        run.boards['A']['pending'] = 1
        self.check(run, 3, 'board A still has unsent records')

    def test_notification_without_a_final_status(self):
        for status in ('PENDING', 'SENDING'):
            run = Run()
            run.notifications[5].update(status=status, accepted=None)
            self.check(run, 3, 'no final status')

    def test_wrong_number_of_cycles(self):
        for cycles in (9, 11):
            self.check(Run(cycles), 3, 'needs exactly 10')

    def test_export_that_misses_a_part(self):
        for change in (dict(start=START + 1), dict(end=START + 300), dict(exported=START + 690)):
            run = Run()
            vars(run).update(change)
            self.check(run, 3, 'export.csv does not cover|made before its end time')

    def test_a_late_record_needs_more_time(self):
        run = self.offline()
        run.watched = clock(START + 499)
        self.check(run, 3, 'the phone was not watched', step='offline-B')
        run = self.offline()
        run.end = START + 499
        self.check(run, 3, 'export.csv does not cover', step='offline-B')

    def test_phone_not_watched_long_enough(self):
        run = Run()
        run.watched = clock(run.door[-1][0] + 299)
        self.check(run, 3, 'the phone was not watched')

    def test_unknown_board(self):
        run = Run()
        run.hear('other', 1, START, START)
        self.check(run, 3, 'unknown board')

    def test_damaged_door_log(self):
        for number, line, reason in (
                (3, '', 'line 3: the log must be'), (20, '', 'complete cycle'), (2, 'closed', 'line 2 is not'),
                (2, '2030/01/02 20:00,CLOSED', 'with seconds'),
                (2, '2030/01/02 20:00:04,CLOSED', 'less than 5 seconds'),
                (4, 'synthetic-wifi,synthetic-wifi', 'line 4 is not')):
            def damage(folder):
                lines = (folder / 'door.csv').read_text().splitlines()
                lines[number - 1] = line
                (folder / 'door.csv').write_text('\n'.join(entry for entry in lines if entry))
            self.check(Run(), 3, reason, change=damage)
        self.check(Run(), 3, 'complete cycle', change=lambda folder: (folder / 'door.csv').write_text(''))

    def test_damaged_phone_list(self):
        for old, new, reason in (('END', 'OPEN', 'no END line'), ('END\n', 'END\n?,OPEN\n', 'after END'),
                                 ('OPEN', 'synthetic message', 'line 1 is not'), ('2030', 'x', 'no valid time')):
            def damage(folder):
                path = folder / 'phone.csv'
                path.write_text(path.read_text().replace(old, new))
            self.check(Run(), 3, reason, change=damage)

    def test_damaged_export(self):
        def cut(folder):
            path = folder / 'export.csv'
            path.write_text(path.read_text()[:-300])
        self.check(Run(), 3, 'not a complete result', change=cut)
        for change in (
                lambda data: data.pop('notifications'), lambda data: data.update(format=2),
                lambda data: data.update(payload='synthetic message'), lambda data: data.update(end=float('nan')),
                lambda data: data['transitions'].pop(), lambda data: data['transitions'].append(data['transitions'][0]),
                lambda data: data['transitions'][0].update(state='synthetic message'),
                lambda data: data['transitions'][0].update(source='OTHER'),
                lambda data: data['transitions'][0].update(created=None),
                lambda data: data['observations'][0].update(received='now'),
                lambda data: data['observations'][0].pop('board'),
                lambda data: data['observations'][0].update(board='synthetic-gateway-name'),
                lambda data: data['notifications'][0].update(status='sent'),
                lambda data: data['notifications'][0].update(kind=None),
                lambda data: data['notifications'][0].update(accepted=None)):
            def damage(folder):
                data = Run().export()
                change(data)
                (folder / 'export.csv').write_text(json.dumps(data))
            self.check(Run(), 3, 'not a complete result', change=damage)

    # Boards

    def test_the_firmware_still_prints_what_the_report_reads(self):
        firmware = ROOT / 'firmware'
        status = (firmware / 'components/pipeline/pipeline.cpp').read_text()
        self.assertIn('"PIPELINE ', status)
        self.assertIn('pending=%lu/%lu ', status)
        for name in report.COUNTERS:
            self.assertRegex(status, rf'[" ]{name}=%lu')
        self.assertIn('gateway_id=%s ', (firmware / 'components/device/device.cpp').read_text())
        self.assertIn('BOOT target=%s build=%.8s ', (firmware / 'edge_receiver/src/main.cpp').read_text())

    def test_restart_during_the_run(self):
        run = Run()
        run.boards['B']['reboot'] = START + 100
        self.check(run, 0, r'stored on the board +20 +20\n', r'Restarts +0 +1')

    def test_records_that_the_center_does_not_have(self):
        run = Run()

        def change(folder):
            path = folder / 'export.csv'
            run.observations = [row for row in run.observations if row['board'] == 'A' or row['ref'] != 5]
            path.write_text(json.dumps(run.export()))
        self.check(run, 0, 'board B: the broker confirmed 1 more records', r'heard +20/20 +19/20', change=change)


if __name__ == '__main__':
    unittest.main()
