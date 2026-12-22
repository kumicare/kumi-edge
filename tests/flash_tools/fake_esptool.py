#!/usr/bin/env python3
"""Stand-in for esptool 5.4.0 with a simulated board in state.json and flash.img beside it.

It prints the lines that tools/flash/board.py reads, in the wording of esptool 5.4.0, and refuses
any option or command that the tool is not expected to use. It never opens a serial port. The tests also
call main() directly, which is faster than a new process.
"""
import json
from pathlib import Path
import sys

SECTOR = 4096


def fail(message):
    print(f'\nA fatal error occurred: {message}')
    sys.exit(2)


def write(flash, pairs, state, home):
    """Write files in the given order, sector by sector, and stop where state['tear'] says.

    tear = [number of the sector over all write commands, 'before' | 'erasing' | 'writing', unplug]
    """
    if len({int(p, 0) for p in pairs[::2]}) != len(pairs) // 2:
        sys.exit('overlapping files')
    for name, path in zip(pairs[::2], pairs[1::2]):
        start, data = int(name, 0), Path(path).read_bytes()
        end = -(-(start + len(data)) // SECTOR) * SECTOR
        data = data.ljust(end - start, b'\xff')
        for pos in range(start, end, SECTOR):
            tear = state.get('tear')
            if tear and tear[0] == state.get('sectors', 0):
                if tear[1] == 'erasing':
                    flash[pos:pos + SECTOR // 2] = b'\xff' * (SECTOR // 2)
                if tear[1] == 'writing':  # esptool erases up to 64 KiB ahead
                    ahead = min(end, (pos // 0x10000 + 1) * 0x10000)
                    flash[pos:ahead] = b'\xff' * (ahead - pos)
                    flash[pos:pos + 100] = data[pos - start:pos - start + 100]
                state.update(tear=None, unplugged=tear[2])
                save(flash, state, home)
                fail('The chip stopped responding.')
            state['sectors'] = state.get('sectors', 0) + 1
            flash[pos:pos + SECTOR] = data[pos - start:pos - start + SECTOR]
    if 'damage' in state:
        flash[state.pop('damage')] ^= 1
    save(flash, state, home)


def save(flash, state, home):
    (home / 'flash.img').write_bytes(flash)
    (home / 'state.json').write_text(json.dumps(state))


def main(args, home):
    state = json.loads((home / 'state.json').read_text())
    if args == ['version']:
        print(f'esptool v{state["version"]}\n{state["version"]}')
        return
    with open(home / 'calls.jsonl', 'a') as log:
        log.write(json.dumps(args) + '\n')
    options = {}
    while args[0] in ('--chip', '--port', '--baud', '--before', '--after'):
        options[args[0]] = args[1]
        args = args[2:]
    command, args = args[0], args[1:]
    if state.get('unplugged'):
        fail('Could not open the port, the port is busy or does not exist.')
    if options['--after'] != 'no-reset-stub' or options['--before'] != 'default-reset':
        sys.exit('unexpected reset option')
    # Each step can be given a change that happens on the board just before it.
    event = state.get('events', {}).get(command)
    if event:
        state.update(event.get('state', {}))
        flash = bytearray((home / 'flash.img').read_bytes())
        for offset, value in event.get('flash', {}).items():
            flash[int(offset)] = value
        (home / 'flash.img').write_bytes(flash)
    print(f'esptool v{state["version"]}')
    wanted = options['--chip']
    if wanted not in ('auto', state['chip'].lower().replace('-', '')):
        fail(f'This chip is {state["chip"]}, not {wanted}. Wrong chip argument?')
    print(f'Connected to {state["chip"]} on {options["--port"]}:')
    if state.get('flags', 0) & 4:
        print(f'Chip type:          {state["chip"]} in Secure Download Mode')
        fail(f"The '{command}' command is not available in Secure Download Mode.")
    print(f'Chip type:          {state["chip"]} (revision {state.get("revision", "v0.2")})\nMAC:                {state["mac"]}\n')
    if command in state.get('fail', []):
        fail(f'Lost board {state["mac"]} while running {command}.')
    flash = bytearray((home / 'flash.img').read_bytes())

    if command == 'flash-id' and not args:
        print(f'Detected flash size: {state["size"]}')
    elif command == 'read-mem' and len(args) == 1 and state['chip'] == 'ESP32':
        print(f'{int(args[0], 0):#010x} = {state["words"].get(args[0], 0):#010x}')
    elif command == 'get-security-info' and not args and state['chip'] != 'ESP32':
        flags, count = state.get('flags', 0), state.get('crypt', 0)
        odd = bin(count).count('1') % 2
        print(f'Flags: {flags:#010x} ({bin(flags)})')
        print(f'Secure Boot: {"Enabled" if flags & 1 else "Disabled"}')
        print(f'Flash Encryption: {"Enabled" if odd else "Disabled"}')
        print(f'SPI Boot Crypt Count (SPI_BOOT_CRYPT_CNT): {count:#x}')
    elif command == 'read-flash' and args[0] == '--no-progress' and len(args) == 4:
        start, size = int(args[1], 0), int(args[2], 0)
        with open(args[3], 'wb') as out:
            out.write(bytes(flash[start:start + size])[:state.get('read_limit')])
    elif command == 'verify-flash' and args and len(args) % 2 == 0:
        same = True
        for start, path in zip(args[::2], args[1::2]):
            data = Path(path).read_bytes()
            if data == flash[int(start, 0):int(start, 0) + len(data)]:
                print('Verification successful (digest matched).')
            else:
                same = False
                print('Verification failed (digest mismatch).')
        if not same:
            fail('Verification failed.')
    elif command == 'write-flash' and args[:7] == ['--no-progress', '--flash-mode', 'keep', '--flash-freq', 'keep',
                                                   '--flash-size', 'keep']:
        write(flash, args[7:], state, home)
    else:
        sys.exit(f'unexpected command {command} {args}')


if __name__ == '__main__':
    main(sys.argv[1:], Path(__file__).resolve().parent)
