#!/usr/bin/env python3
"""Compares the evidence of one acceptance run and prints counts only. Opens no port and no network."""
import argparse
from collections import Counter, namedtuple
import csv
from datetime import datetime, timedelta, timezone
import io
import json
import math
from pathlib import Path
import re
import sys

TAIPEI = timezone(timedelta(hours=8))
STEPS = {
    'single-A': 'board A alone (#12)', 'single-B': 'board B alone (#12)',
    'both': 'both boards, 10 cycles (#13)',
    'offline-A': 'board A offline, then back (#13, extra test)',
    'offline-B': 'board B offline, then back (#13, extra test)',
}
CYCLES = 10
MIN_STATE_S = 5      # docs/TESTING.md: at least five seconds per state
EARLY_S = 5          # the log line may be written this long after the door moved
MATCH_S = 60         # a change that is reported later than this counts as missed
LATE_S = 60          # a record that arrives later than this is a late arrival
SETTLE_S = 300       # how long to wait for more messages after the last change
LOG_GAP_S = 90       # a board reports every 5 s and may hold for 60 s after a crash
STALE_S = 300        # kumi-center words older events as late ones
REAL, SYNTHETIC = 'XIAOMI_BLE', 'SYNTHETIC_OBSERVATION'
STATES = ('OPEN', 'CLOSED', 'LEFT_OPEN')
COUNTERS = ('stored', 'acked', 'lost_full', 'radio_dropped')

Change = namedtuple('Change', 'at state')
Receipt = namedtuple('Receipt', 'at precise state')
Transition = namedtuple('Transition', 'ref source state occurred created')
Observation = namedtuple('Observation', 'board source ref observed received')
Notification = namedtuple('Notification', 'kind ref status accepted')
Export = namedtuple('Export', 'start end exported transitions observations notifications')
Sample = namedtuple('Sample', 'at booted pending counters')
EXPORT_LISTS = {'transitions': Transition, 'observations': Observation, 'notifications': Notification}


class Incomplete(Exception):
    """The input cannot be judged. The text never repeats file content."""


def read_text(path):
    try:
        return path.read_text(encoding='utf-8-sig')
    except FileNotFoundError:
        raise Incomplete(f'{path.name} is missing') from None
    except (OSError, UnicodeDecodeError):
        raise Incomplete(f'{path.name} cannot be read') from None


def parse_time(text):
    text = text.strip().replace('/', '-')
    for pattern, precise in (('%Y-%m-%d %H:%M:%S', True), ('%Y-%m-%d %H:%M', False)):
        try:
            return datetime.strptime(text, pattern).replace(tzinfo=TAIPEI).timestamp(), precise
        except ValueError:
            pass
    return None


def read_rows(path, states):
    """Lines of `time,state` as (line number, time text, state)."""
    rows = []
    for number, line in enumerate(read_text(path).splitlines(), 1):
        if not line.strip():
            continue
        parts = [part.strip() for part in line.split(',')]
        if len(parts) != 2 or parts[1].upper() not in states:
            raise Incomplete(f'{path.name} line {number} is not "time,STATE"')
        rows.append((number, parts[0], parts[1].upper()))
    return rows


def read_door(path):
    changes = []
    for number, text, state in read_rows(path, ('OPEN', 'CLOSED')):
        time = parse_time(text)
        if not time or not time[1]:
            raise Incomplete(f'{path.name} line {number} needs a time with seconds')
        if state != ('OPEN', 'CLOSED')[len(changes) % 2]:
            raise Incomplete(f'{path.name} line {number}: the log must be OPEN, CLOSED, OPEN, CLOSED and so on')
        if changes and time[0] - changes[-1].at < MIN_STATE_S:
            raise Incomplete(f'{path.name} line {number}: less than {MIN_STATE_S} seconds after the line before')
        changes.append(Change(time[0], state))
    if not changes or len(changes) % 2:
        raise Incomplete(f'{path.name} does not end with a complete cycle')
    return changes


def read_phone(path):
    """The messages, and the time when the person stopped watching."""
    receipts, rows = [], read_rows(path, ('OPEN', 'CLOSED', 'OTHER', 'END'))
    for number, text, state in rows:
        time = (None, False) if text == '?' and state != 'END' else parse_time(text)
        if not time:
            raise Incomplete(f'{path.name} line {number} has no valid time')
        if state == 'END':
            if number != rows[-1][0]:
                raise Incomplete(f'{path.name} has lines after END')
            return receipts, time[0]
        receipts.append(Receipt(*time, state))
    raise Incomplete(f'{path.name} has no END line')


def is_time(value):
    return type(value) in (int, float) and math.isfinite(value)


def valid_entry(entry):
    good = is_time(getattr(entry, 'created', 0)) and is_time(getattr(entry, 'received', 0))
    good = good and all(getattr(entry, name, None) is None or is_time(getattr(entry, name))
                        for name in ('occurred', 'observed', 'accepted'))
    good = good and getattr(entry, 'source', REAL) in (REAL, SYNTHETIC)
    good = good and getattr(entry, 'state', 'OPEN') in STATES
    good = good and getattr(entry, 'board', 'A') in ('A', 'B', 'other')
    good = good and getattr(entry, 'kind', 'EVENT') in ('EVENT', 'CHECK_DOOR', 'SYSTEM')
    good = good and getattr(entry, 'status', 'SENDING') in ('PENDING', 'SENDING', 'ACCEPTED', 'FAILED', 'EXPIRED')
    good = good and (getattr(entry, 'status', None) != 'ACCEPTED' or entry.accepted is not None)
    return good and (type(entry.ref) is int or entry.ref is None and not isinstance(entry, Transition))


def read_export(path):
    """The one value of export.sql, as JSON or as the CSV file of the SQL editor."""
    text = read_text(path)
    broken = Incomplete(f'{path.name} is not a complete result of export.sql')
    try:
        if not text.lstrip().startswith('{'):
            csv.field_size_limit(1 << 26)
            (header, (text,)) = [row for row in csv.reader(io.StringIO(text), strict=True) if row]
            if header != ['evidence']:
                raise broken
        data = json.loads(text)
        if type(data) is not dict or data.pop('format') != 1:
            raise broken
        lists = {}
        for name, kind in EXPORT_LISTS.items():
            lists[name] = [kind(**entry) for entry in data.pop(name)]
        export = Export(**data, **lists)
        if not all(is_time(value) for value in export[:3]) or not all(
                valid_entry(entry) for name in lists for entry in lists[name]):
            raise broken
    except (ValueError, TypeError, KeyError, csv.Error, RecursionError):
        raise broken from None
    refs = [transition.ref for transition in export.transitions]
    used = {entry.ref for entry in export.observations + export.notifications} - {None}
    if len(set(refs)) != len(refs) or not used <= set(refs):
        raise broken
    return export


def read_log(path):
    """Board letter, build and samples of one log that `pio device monitor -f time -f log2file` saved."""
    started = re.fullmatch(r'device-monitor-(\d{6}-\d{6})\.log', path.name)
    if not started:
        raise Incomplete('does not have the name that the monitor gave it')
    try:
        clock = datetime.strptime(started[1], '%y%m%d-%H%M%S').replace(tzinfo=TAIPEI)
        text = path.read_text(encoding='utf-8', errors='replace')
    except (ValueError, OSError):
        raise Incomplete('cannot be read') from None
    boards, builds, samples, booted = set(), set(), [], False
    day = clock.replace(hour=0, minute=0, second=0)
    for line in text.splitlines():
        stamp = re.match(r'(\d\d):(\d\d):(\d\d\.\d{3}) > (.*)', line)
        if not stamp:
            continue
        now = day + timedelta(hours=int(stamp[1]), minutes=int(stamp[2]), seconds=float(stamp[3]))
        if now < clock - timedelta(hours=12):  # past midnight
            day, now = day + timedelta(days=1), now + timedelta(days=1)
        clock = now
        word, _, rest = stamp[4].partition(' ')
        fields = dict(re.findall(r'(\w+)=(\S*)', rest))
        if word == 'BOOT':
            booted = True
            builds.add(fields.get('build', ''))
        elif word == 'HEARTBEAT' and 'gateway_id' in fields:
            boards.add({'gateway-a': 'A', 'gateway-b': 'B'}.get(fields['gateway_id']))
        elif word == 'PIPELINE':
            pending = re.fullmatch(r'(\d+)/\d+', fields.get('pending', ''))
            if pending and all(re.fullmatch(r'\d+', fields.get(name, '')) for name in COUNTERS):
                samples.append(Sample(now.timestamp(), booted, int(pending[1]),
                                      {name: int(fields[name]) for name in COUNTERS}))
                booted = False
    if len(boards) != 1 or None in boards or not samples:
        raise Incomplete('does not show the reports of board A or board B')
    return boards.pop(), {build for build in builds if re.fullmatch('[0-9a-f]{8}', build)}, samples


def read_logs(folder):
    samples, builds = {'A': [], 'B': []}, {'A': set(), 'B': set()}
    for number, path in enumerate(sorted((folder / 'logs').glob('*')), 1):
        try:
            board, seen, found = read_log(path)
        except Incomplete as error:
            raise Incomplete(f'file {number} in logs/ {error}') from None
        samples[board] += found
        builds[board] |= seen
    return {board: sorted(found, key=lambda sample: sample.at) for board, found in samples.items()}, builds


def board_totals(samples, start, end):
    """Counters are since boot, so add up the steps between two reports."""
    totals, before = Counter(), None
    for sample in samples:
        restarted = sample.booted or before and any(sample.counters[n] < before.counters[n] for n in COUNTERS)
        if start <= sample.at <= end:
            totals['restarts'] += bool(restarted)
            for name in COUNTERS:
                base = 0 if restarted else (before or sample).counters[name]
                totals[name] += sample.counters[name] - base
        before = sample
    return totals


def covers(samples, first, last):
    times = [sample.at for sample in samples]
    inside = [first] + [at for at in times if first < at < last] + [last]
    return bool(times) and times[0] <= first and times[-1] >= last and all(
        after - before <= LOG_GAP_S for before, after in zip(inside, inside[1:]))


def match_changes(changes, transitions):
    """Door change index for each transition. Changes of one state are 10 s or more apart, so it is unique."""
    result = {}
    for item in transitions:
        at = item.created if item.occurred is None else item.occurred
        earlier = [index for index, change in enumerate(changes)
                   if change.state == item.state and change.at - EARLY_S <= at]
        found = bool(earlier) and at - changes[earlier[-1]].at <= MATCH_S
        result[item.ref] = earlier[-1] if found else None
    return result


def match_receipts(receipts, transitions, observations):
    """Transition for each message. The message shows when a board heard the change that it reports."""
    heard = {item.ref: {int(item.occurred)} if item.occurred is not None else set() for item in transitions}
    for item in observations:
        if item.ref in heard and item.observed is not None:
            heard[item.ref].add(int(item.observed))
    result, used = [None] * len(receipts), set()
    for index, receipt in sorted(enumerate(receipts), key=lambda pair: not pair[1].precise):
        fitting = []
        for item in transitions:
            if receipt.precise:
                fits = int(receipt.at) in heard[item.ref]
            elif receipt.at is None:
                fits = item.occurred is None
            else:
                times = heard[item.ref] or {int(item.created)}
                fits = int(receipt.at) // 60 in {time // 60 for time in times}
            if fits and receipt.state == item.state:
                fitting.append(item)
        if fitting:
            result[index] = next((item for item in fitting if item.ref not in used), fitting[0])
            used.add(result[index].ref)
    return result


def told_as_current(receipt, item, transitions):
    """A message with seconds is worded as news. It must not report an old change."""
    if not receipt.precise or item is None:
        return False
    return item.created - receipt.at > STALE_S or any(
        other.occurred is not None and other.occurred > receipt.at + 1 and other.created < item.created
        for other in transitions)


class Hop:
    def __init__(self, name, expected, indexes):
        found = Counter(indexes)
        self.name, self.expected, self.extra = name, expected, found.pop(None, 0)
        self.matched = len(found)
        self.missing = expected - self.matched
        self.duplicate = sum(found.values()) - self.matched

    def good(self):
        return self.matched == self.expected and not (self.duplicate or self.extra)

    def row(self):
        return f'{self.name:<28}{self.expected:>8}{self.matched:>9}{self.missing:>9}{self.duplicate:>11}{self.extra:>7}'


def judge(step, folder):
    """Returns the result word and the lines to print."""
    gaps, inputs = [], {}
    readers = {'door': lambda: read_door(folder / 'door.csv'), 'phone': lambda: read_phone(folder / 'phone.csv'),
               'export': lambda: read_export(folder / 'export.csv'), 'logs': lambda: read_logs(folder)}
    for name, reader in readers.items():
        try:
            inputs[name] = reader()
        except Incomplete as error:
            gaps.append(str(error))
    if gaps:
        return 'INCOMPLETE', [], gaps
    return compare(step, inputs['door'], *inputs['phone'], inputs['export'], *inputs['logs'])


def compare(step, changes, receipts, watched_until, export, logs, builds):
    gaps, faults, notes = [], [], []
    first, last = changes[0].at, changes[-1].at
    kind, _, letter = step.partition('-')
    other = {'A': 'B', 'B': 'A', '': ''}[letter]
    online = {'both': 'AB', 'single': letter, 'offline': other}[kind]

    # Is the input complete?
    if kind == 'both' and len(changes) != 2 * CYCLES:
        gaps.append(f'door.csv has {len(changes) // 2} cycles, this check needs exactly {CYCLES}')
    if export.exported < export.end:
        gaps.append('export.csv was made before its end time')
    if any(item.status in ('PENDING', 'SENDING') for item in export.notifications):
        gaps.append('some notifications have no final status yet, wait and export again')
    for board in online:
        if not covers(logs[board], first, last):
            gaps.append(f'the log of board {board} does not cover the whole run')
    for board in online if kind != 'offline' else 'AB':
        if not logs[board]:
            gaps.append(f'the log of board {board} is missing')
        elif logs[board][-1].pending:
            gaps.append(f'board {board} still has unsent records at the end of its log')

    transitions = [item for item in export.transitions if item.source == REAL]
    observations = [item for item in export.observations if item.source == REAL]
    synthetic = len(export.observations) - len(observations)
    change_of = match_changes(changes, transitions)
    late = [item for item in observations if arrived_late(item, changes, change_of)]
    settled = max([last] + [item.received for item in late]) + SETTLE_S
    if watched_until < settled:
        gaps.append('the phone was not watched for 5 minutes after the last door change or late record')
    if export.start > first - EARLY_S or export.end < settled:
        gaps.append('export.csv does not cover the run from before the first change to 5 minutes after its end')

    # The hops
    messages = match_receipts(receipts, transitions, observations)
    accepted = [item for item in export.notifications if item.status == 'ACCEPTED']
    hops = [
        Hop('Changes in kumi-center', len(changes), change_of.values()),
        Hop('Notifications created', len(changes), [change_of.get(n.ref) for n in export.notifications]),
        Hop('Accepted by LINE', len(changes), [change_of.get(n.ref) for n in accepted]),
        Hop('Messages on the phone', len(changes), [change_of[m.ref] if m else None for m in messages]),
    ]
    faults += [f'{hop.name}: does not match the door log' for hop in hops if not hop.good()]
    failed = len(export.notifications) - len(accepted)
    if failed:
        faults.append(f'{failed} notifications were not accepted by LINE')
    stale = sum(told_as_current(receipt, item, transitions) for receipt, item in zip(receipts, messages))
    if stale:
        faults.append(f'{stale} messages told an old change as if it were new')

    # The boards
    table = {}
    for board in 'AB':
        rows = [item for item in observations if item.board == board]
        heard = {change_of.get(item.ref) for item in rows} - {None}
        delayed = [item for item in late if item.board == board]
        totals = board_totals(logs[board], export.start, export.end)
        table[board] = [f'{len(heard)}/{len(changes)}', totals['stored'], totals['acked'], len(rows), len(delayed),
                        totals['lost_full'] + totals['radio_dropped'], totals['restarts'],
                        ' '.join(sorted(builds[board])) or 'unknown']
        if board in online and not heard:
            gaps.append(f'board {board} reported no door change')
        if board in online and totals['acked'] > len(rows):
            notes.append(f'board {board}: the broker confirmed {totals["acked"] - len(rows)} more records '
                         'than the export has')
        if kind == 'single' and board == other and rows:
            gaps.append(f'board {board} also sent records, so this does not show that board {letter} works alone')
        if kind == 'offline' and board == letter and not any(change_of.get(item.ref) is not None for item in delayed):
            gaps.append(f'board {board} sent no late record, so the return was not tested')
    if any(item.board == 'other' for item in observations):
        gaps.append('export.csv has records of an unknown board')
    unclear = sum(item.ref is None for item in observations)
    if unclear:
        notes.append(f'{unclear} records are unclear or belong to a change before the export')
    if synthetic:
        notes.append(f'{synthetic} test records were not counted')
    delays = [n.accepted - changes[change_of[n.ref]].at for n in accepted if change_of.get(n.ref) is not None]
    if delays:
        notes.append(f'longest time from the door to LINE: {max(0, round(max(delays)))} s')

    lines = [f'{"":<28}expected  matched  missing  duplicate  extra'] + [hop.row() for hop in hops]
    lines += ['', f'{"":<34}board A   board B']
    names = ('Door changes heard', 'Records stored on the board', 'Records confirmed by the broker',
             'Records in kumi-center', 'Records over 60 s late', 'Records lost on the board', 'Restarts',
             'Firmware build')
    lines += [f'{name:<32}{a:>9} {b:>9}' for name, a, b in zip(names, table['A'], table['B'])]
    lines += ['', *('Note: ' + note for note in notes)]
    result = 'INCOMPLETE' if gaps else 'NOT PASSED' if faults else 'PASSED'
    return result, lines, gaps + faults


def arrived_late(item, changes, change_of):
    if item.observed is not None:
        return item.received - item.observed > LATE_S
    index = change_of.get(item.ref)
    return index is not None and item.received - changes[index].at > LATE_S


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('step', choices=STEPS)
    parser.add_argument('folder', type=Path, help='holds door.csv, phone.csv, export.csv and logs/')
    options = parser.parse_args(arguments)
    result, lines, reasons = judge(options.step, options.folder)
    print(f'Check: {STEPS[options.step]}', *lines, sep='\n')
    for reason in reasons:
        print('Problem:', reason)
    print('Result:', result)
    return {'PASSED': 0, 'NOT PASSED': 1, 'INCOMPLETE': 3}[result]


if __name__ == '__main__':
    sys.exit(main())
