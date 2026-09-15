#!/usr/bin/env python3
"""Reset a responsive Neva kernel-probe and park at U-Boot, without saving env."""
import argparse
from pathlib import Path
import re
import time
import serial
from test_silt_ram import Session


def reset_and_park(session, source='probe', timeout=60):
    if source == 'probe':
        begin = len(session.output)
        session.write(b'h')
        session.until(b'KERNEL_PROBE_ALIVE', 10)
        if b'KERNEL_PROBE_RESET_READY' not in session.output[begin:]:
            raise RuntimeError('probe does not advertise software reset; hardware reset required')
        session.write(b'r')
    elif source == 'uboot':
        session.write(b'\r')
        session.until(b'=> ', 10)
        session.write(b'reset\r')
    else:
        raise ValueError('source must be probe or uboot')
    captured = bytearray()
    deadline = time.monotonic() + timeout
    stopped = False
    while time.monotonic() < deadline:
        chunk = session.read()
        if not chunk:
            continue
        captured.extend(chunk)
        session.output.extend(chunk)
        session.log.write(chunk)
        session.log.flush()
        if b'KERNEL_PROBE_RESET_FAILED' in captured:
            raise RuntimeError('PSCI reset returned; see reset log')
        # Wait for a real countdown. Never stream bytes into an unknown shell.
        if not stopped and re.search(rb'Hit [^\r\n]*stop autoboot', captured):
            session.write(b'\x03')
            stopped = True
        if b'U-Boot 20' in captured and re.search(rb'(?:\r?\n)=>\s*$', captured):
            session.write(b'echo NEVA_BOARD_PARKED\r')
            reply = session.until(b'=> ', 10)
            if not re.search(rb'\r?\nNEVA_BOARD_PARKED\r?\n', reply):
                raise RuntimeError('U-Boot prompt did not answer parking challenge')
            return
    raise TimeoutError('reset did not reach U-Boot prompt; see reset log')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--source', choices=('probe', 'uboot'), default='probe')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with serial.Serial(args.device, 1500000, timeout=.1, exclusive=True) as port, \
            args.output.open('wb') as log:
        def write(data):
            for byte in data:
                port.write(bytes([byte])); port.flush(); time.sleep(.002)
        session = Session(lambda: port.read(4096), write, log)
        reset_and_park(session, args.source)
    print('BOARD_RESET_PARK: PASS')


if __name__ == '__main__':
    main()
