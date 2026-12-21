"""Compare passive USB probes. No raw payloads, addresses or stable identifiers in logs."""
import argparse
from collections import Counter
from contextlib import ExitStack
import re
import time

TARGETS = ("esp32", "esp32s3")


class Comparison:
    def __init__(self, window):
        self.window = window
        self.pending = {}
        self.counts = Counter()
        self.health = {}
        self.failed = False

    def feed(self, target, line, now):
        # A later repeat of a payload outside the window cannot establish overlap.
        self.pending = {k: v for k, v in self.pending.items() if now - v[0] <= self.window}
        health = re.fullmatch(r"HEALTH (esp32s3|esp32) ([01]) (\d+) (\d+)", line)
        if health:
            chip, active, total, lost = health.groups()
            if chip != target:
                raise ValueError("Wrong target on serial port")
            self.health[target] = (now, int(active), int(total), int(lost))
            if int(lost):
                self.failed = True
            return
        frame = re.fullmatch(r"FRAME (esp32s3|esp32) ([0-9a-f]{24}) (-?\d+)", line)
        if not frame:
            return
        chip, fingerprint, rssi = frame.groups()
        if chip != target:
            raise ValueError("Wrong target on serial port")
        self.counts[target] += 1
        previous = self.pending.get(fingerprint)
        if previous and previous[1] != chip:
            self.pending.pop(fingerprint)
            self.counts["pairs"] += 1
            return f"PAIR {previous[1]}={previous[2]} {chip}={rssi} dBm gap_ms={round((now-previous[0])*1000)}"
        self.pending[fingerprint] = (now, chip, rssi)

    def healthy(self, now):
        return not self.failed and all(
            t in self.health and now - self.health[t][0] < 12 and
            self.health[t][1] and self.health[t][2] for t in TARGETS
        )


def main():
    import serial

    parser = argparse.ArgumentParser(description=__doc__)
    for chip in TARGETS:
        parser.add_argument("--" + chip, required=True)
    parser.add_argument("--seconds", type=int, default=120)
    parser.add_argument("--window-ms", type=int, default=500)
    args = parser.parse_args()
    if args.esp32 == args.esp32s3 or args.seconds <= 0 or args.window_ms <= 0:
        parser.error("Use different ports and positive durations")
    comparison = Comparison(args.window_ms / 1000)
    with ExitStack() as stack:
        ports = {}
        for chip in TARGETS:
            port = serial.Serial(baudrate=115200, timeout=0.1, exclusive=True)
            port.dtr = port.rts = False
            port.port = getattr(args, chip)
            port.open()
            stack.callback(port.close)
            port.reset_input_buffer()
            ports[chip] = port
        start = status = time.monotonic()
        while time.monotonic() - start < args.seconds:
            for chip, port in ports.items():
                if port.in_waiting:
                    line = port.read_until(size=128).decode("ascii", "ignore").strip()
                    result = comparison.feed(chip, line, time.monotonic())
                    if result:
                        print(time.strftime("%H:%M:%S"), result, flush=True)
            now = time.monotonic()
            if now >= status:
                info = {k: v[1:] for k, v in comparison.health.items()}
                print(time.strftime("%H:%M:%S"), "ready", bool(comparison.healthy(now)),
                      "active/seen/drops", info, "counts", dict(comparison.counts), flush=True)
                status = now + 10
            time.sleep(0.005)
    print("SUMMARY", dict(comparison.counts))
    return 0 if comparison.healthy(time.monotonic()) and comparison.counts["pairs"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
