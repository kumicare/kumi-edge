# Acceptance report

`report.py` compares what you wrote down about one run with the board logs, the stored records and the
notifications. It prints counts only, so its output can go into an issue. It opens no port and no network, and
needs Python 3.9 or newer. The steps for a run are in [single-board.md](../../docs/phase0/single-board.md) and
[acceptance.md](../../docs/phase0/acceptance.md).

```sh
python3 tools/acceptance/report.py both .local/acceptance/both
```

| Check | Use |
| --- | --- |
| `single-A`, `single-B` | One board alone, one cycle or more (#12) |
| `both` | Both boards, exactly 10 cycles (#13) |
| `offline-A`, `offline-B` | The named board was offline, came back and sent its old records (#13, extra test) |

Board A is `gateway-a` and board B is `gateway-b`.

## Result

| Last line | Exit code | Meaning |
| --- | --- | --- |
| `Result: PASSED` | 0 | The input is complete, and every door change has exactly one transition, one notification accepted by LINE and one message on the phone |
| `Result: NOT PASSED` | 1 | The input is complete, and something is missing, duplicated, extra, refused, or an old change was told as news |
| `Result: INCOMPLETE` | 3 | The input is missing, damaged or too short, so nothing can be said |

Each `Problem:` line gives one reason. A board may miss a change that the other one heard: that is counted, but it is no
problem. Records from tests (`SYNTHETIC_OBSERVATION`) never count.

`PASSED` is about this run only. It is no promise for later changes, and a missing message never means that
everything is fine.

## Files

All files of a run are in one folder under `.local/acceptance/`, which git ignores. They are private. Do not share them.
Times are Taipei time.

| File | Content |
| --- | --- |
| `door.csv` | One line per door change: `2030/01/02 20:00:00,OPEN`, then `CLOSED`, and so on |
| `phone.csv` | One line per message on the phone, then an `END` line, see below |
| `export.csv` | The result of `export.sql`, as the CSV file of the SQL editor or as plain JSON |
| `logs/` | The files that the monitor saves, with their names unchanged |

In `phone.csv`, write the time that is **inside** the message, not when it arrived:

```text
2030/01/02 20:00:01,OPEN
2030/01/02 20:00,CLOSED
?,OPEN
2030/01/02 20:09:00,OTHER
2030/01/02 20:12:00,END
```

- Line 1 is a normal message. It shows the seconds.
- Line 2 is a message that shows only hours and minutes. Late messages (`補送`) do that.
- Line 3 is a message without any time.
- Line 4 is any other message from the Bot during the run, with the time when it arrived.
- The last line is when you stopped looking at the phone.

## How it compares

- A transition belongs to the last logged change with the same state. It may be up to 5 s before the line in
  `door.csv` and up to 60 s after it.
- A message belongs to a transition if a board heard that change at the time in the message.
- The phone and the export must cover 5 minutes after the last change and after the last late record.
- The board log must cover the whole run without a gap of more than 90 s.
- `Records confirmed by the broker` can differ by a few from `Records in kumi-center`, because the board reports only
  every 5 s. Look closer if it is always higher.

## Export

`export.sql` is one `select`. It reads only times, states and counters of the run, and no payload, message text,
key, address or ID. Its tables are in the schema `kumi_care`, which belongs to kumi-center.

## Tests

`python -m unittest discover -s tests` uses invented runs only. To test the SQL too, give it the migrations of
kumi-center. This starts a temporary PostgreSQL container without network from an image that is already on the machine:

```sh
KUMI_CENTER_MIGRATIONS=/path/to/kumi-center/sql/supabase/migrations python -m unittest tests.acceptance.test_export
```
