"""Builds the files of an invented acceptance run. Nothing here comes from a real door or board."""
import csv
from datetime import datetime, timedelta, timezone
import io
import json

TAIPEI = timezone(timedelta(hours=8))
START = datetime(2030, 1, 2, 20, 0, 0, tzinfo=TAIPEI).timestamp()
STATE_S = 15
PRIVATE = ('synthetic-gateway-name', 'synthetic-wifi', '02:00:00:00:00:01', 'gateway-a', 'gateway-b',
           'synthetic-board', 'synthetic message')


def clock(at, pattern='%Y/%m/%d %H:%M:%S'):
    return datetime.fromtimestamp(at, TAIPEI).strftime(pattern)


class Run:
    """A run without any fault. Tests change one thing before they write it."""

    def __init__(self, cycles=10, boards='AB', start=START):
        self.start, self.end, self.exported = start - 60, start + 2 * cycles * STATE_S + 400, start + 5000
        self.door = [(start + index * STATE_S, ('OPEN', 'CLOSED')[index % 2]) for index in range(2 * cycles)]
        self.transitions, self.observations, self.notifications, self.phone = [], [], [], []
        for ref, (at, state) in enumerate(self.door, 1):
            heard = at + 1
            self.transitions.append(
                dict(ref=ref, source='XIAOMI_BLE', state=state, occurred=heard, created=heard + 0.4))
            for board in boards:
                self.hear(board, ref, heard, heard + 0.4)
            self.notifications.append(dict(kind='EVENT', ref=ref, status='ACCEPTED', accepted=heard + 1.5))
            self.phone.append((clock(heard), state))
        self.watched = clock(self.door[-1][0] + 330)
        self.boards = {board: dict(first=start - 100, last=self.end + 60, pending=0, gateway='gateway-' + board.lower(),
                                   skip=None, reboot=None) for board in boards}

    def hear(self, board, ref, observed, received, source='XIAOMI_BLE'):
        self.observations.append(dict(board=board, source=source, ref=ref, observed=observed, received=received))

    def forget(self, ref, *names):
        for name in names:
            rows = getattr(self, name)
            setattr(self, name, [row for row in rows if row['ref'] != ref])

    def export(self):
        return dict(format=1, start=self.start, end=self.end, exported=self.exported, transitions=self.transitions,
                    observations=self.observations, notifications=self.notifications)

    def log(self, board):
        """The lines that firmware/edge_receiver prints, with the prefix of the PlatformIO time filter."""
        setup, at, lines, base = self.boards[board], self.boards[board]['first'], [], 0
        lines.append((at, f'BOOT target=esp32 build=0123abc{board.lower()} reset_code=1 time_server=default'))
        while at <= setup['last']:
            at += 5
            if setup['skip'] and setup['skip'][0] <= at < setup['skip'][1]:
                continue
            count = sum(row['board'] == board and row['received'] <= at for row in self.observations)
            if setup['reboot'] and at >= setup['reboot'] and not base:
                base = count
                lines.append((at, 'BOOT target=esp32 build=0123abcd reset_code=4 time_server=default'))
            waiting = setup['pending'] if at > setup['last'] - 60 else 0
            lines.append((at, f'PIPELINE mode=lab_network capture=running pending={waiting}/16 stored={count - base} '
                              f'lost_full=0 radio_dropped=0 acked={count - base} retries=0'))
            lines.append((at, f'HEARTBEAT board_id=synthetic-board gateway_id={setup["gateway"]} scanner=scanning'))
        return ''.join(f'{clock(at, "%H:%M:%S")}.000 > {text}\n' for at, text in lines)

    def write(self, folder):
        (folder / 'door.csv').write_text(''.join(f'{clock(at)},{state}\n' for at, state in self.door))
        (folder / 'phone.csv').write_text(
            ''.join(f'{at},{state}\n' for at, state in self.phone) + f'{self.watched},END\n')
        (folder / 'export.csv').write_text(as_csv(json.dumps(self.export())))
        (folder / 'logs').mkdir()
        for index, board in enumerate(self.boards):
            name = clock(self.boards[board]['first'] - 1 - index, 'device-monitor-%y%m%d-%H%M%S.log')
            (folder / 'logs' / name).write_text(self.log(board))


def as_csv(value):
    out = io.StringIO()
    csv.writer(out).writerows([['evidence'], [value]])
    return out.getvalue()
