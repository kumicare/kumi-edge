#!/usr/bin/env python3
"""Stand-in for esptool 5.4.0 with a simulated board in state.json and flash.img beside it.

It prints the lines that tools/flash/board.py reads, in the wording of esptool 5.4.0, and refuses
any option or command that the tool is not expected to use. It never opens a serial port.
"""
import hashlib
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent


def fail(message):
    print(f'\nA fatal error occurred: {message}')
    sys.exit(2)


def main():
    args, state = sys.argv[1:], json.loads((HERE / 'state.json').read_text())
    if args == ['version']:
        print(f'esptool v{state["version"]}\n{state["version"]}')
        return
    with open(HERE / 'calls.jsonl', 'a') as log:
        log.write(json.dumps(args) + '\n')
    options = {}
    while args[0] in ('--chip', '--port', '--baud', '--before', '--after'):
        options[args[0]] = args[1]
        args = args[2:]
    command, args = args[0], args[1:]
    if options['--after'] != 'no-reset-stub' or options['--before'] != 'default-reset':
        sys.exit('unexpected reset option')
    # Each step can be given a change that happens on the board just before it.
    event = state.get('events', {}).get(command)
    if event:
        state.update(event.get('state', {}))
        flash = bytearray((HERE / 'flash.img').read_bytes())
        for offset, value in event.get('flash', {}).items():
            flash[int(offset)] = value
        (HERE / 'flash.img').write_bytes(flash)
    print(f'esptool v{state["version"]}')
    wanted = options['--chip']
    if wanted not in ('auto', state['chip'].lower().replace('-', '')):
        fail(f'This chip is {state["chip"]}, not {wanted}. Wrong chip argument?')
    print(f'Connected to {state["chip"]} on {options["--port"]}:')
    if state.get('flags', 0) & 4:
        print(f'Chip type:          {state["chip"]} in Secure Download Mode')
        fail(f"The '{command}' command is not available in Secure Download Mode.")
    print(f'Chip type:          {state["chip"]} (revision v0.2)\nMAC:                {state["mac"]}\n')
    if command in state.get('fail', []):
        fail(f'Lost board {state["mac"]} while running {command}.')
    flash = bytearray((HERE / 'flash.img').read_bytes())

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
    elif command == 'verify-flash' and args[0] == '0x0' and len(args) == 2:
        data = Path(args[1]).read_bytes()
        if hashlib.md5(data).digest() != hashlib.md5(flash[:len(data)]).digest():
            print('Verification failed (digest mismatch).')
            fail('Verification failed.')
        print('Verification successful (digest matched).')
    elif command == 'write-flash' and args[:7] == ['--no-progress', '--flash-mode', 'keep', '--flash-freq', 'keep',
                                                   '--flash-size', 'keep']:
        pairs = args[7:]
        for number in range(0, len(pairs), 2):
            if number // 2 == state.get('stop_after_files'):
                fail('The chip stopped responding.')
            start, data = int(pairs[number], 0), Path(pairs[number + 1]).read_bytes()
            end = -(-(start + len(data)) // 4096) * 4096
            flash[start // 4096 * 4096:end] = b'\xff' * (end - start // 4096 * 4096)
            flash[start:start + len(data)] = data
            (HERE / 'flash.img').write_bytes(flash)
        if 'damage' in state:
            flash[state['damage']] ^= 1
            (HERE / 'flash.img').write_bytes(flash)
    else:
        sys.exit(f'unexpected command {command} {args}')


if __name__ == '__main__':
    main()
