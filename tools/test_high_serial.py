#!/usr/bin/env python3
"""Load and qualify a high-profile Image from a parked Orange Pi U-Boot prompt.

Requires pyserial, lrzsz, exclusive UART access and a board already at U-Boot.
Uses volatile RAM only; never writes storage or saves firmware environment.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time
import zlib

import serial


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve()
    data = image.read_bytes()
    if struct.unpack_from('<I', data, 56)[0] != 0x644d5241:
        raise ValueError('expected ARM64 Image')
    crc = f'{zlib.crc32(data):08x}'
    args.output.mkdir(parents=True, exist_ok=True)
    transcript = bytearray()
    with serial.Serial(args.device, 1500000, timeout=0.1, exclusive=True) as port, \
            (args.output / 'hardware.log').open('wb') as log:
        def capture_until(pattern, timeout):
            current = bytearray()
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                chunk = port.read(4096)
                if chunk:
                    current.extend(chunk)
                    transcript.extend(chunk)
                    log.write(chunk)
                    log.flush()
                    if re.search(pattern, current):
                        return bytes(current)
                    if re.search(rb'NEVA_HIGH_FAIL:[^\n]*\n', current):
                        raise RuntimeError(current.decode('ascii', 'replace'))
            raise TimeoutError(f'UART deadline: {pattern!r}; see hardware.log')

        def command(text):
            port.write(text.encode('ascii') + b'\r')
            port.flush()
            return capture_until(rb'=>\s*$', 5)

        port.write(b'\r')
        capture_until(rb'=>\s*$', 3)
        port.write(b'loady 0x02000000\r')
        capture_until(rb'Ready for binary \(ymodem\) download[^\n]*\n', 5)
        # pyserial opens O_NONBLOCK; lrzsz expects blocking reads and otherwise
        # treats EAGAIN as an immediate pathname handshake timeout.
        os.set_blocking(port.fileno(), True)
        try:
            send = subprocess.run(['sb', '--ymodem', '--binary', str(image)],
                                  stdin=port.fileno(), stdout=port.fileno(), stderr=subprocess.PIPE,
                                  timeout=60)
        finally:
            os.set_blocking(port.fileno(), False)
            port.timeout = 0.1
        (args.output / 'ymodem.log').write_bytes(send.stderr)
        if send.returncode:
            raise RuntimeError('YMODEM transfer failed')
        capture_until(rb'=>\s*$', 5)
        reply = command(f'crc32 0x02000000 {len(data):x}')
        if not re.search(rb'==>\s*' + crc.encode(), reply, re.I):
            raise RuntimeError('board CRC32 mismatch')
        reply = command('fdt move ${fdtcontroladdr} 0x12000000 0x40000')
        if b'ERROR' in reply or b'libfdt' in reply:
            raise RuntimeError('FDT relocation failed')
        port.write(b'booti 0x02000000 - 0x12000000\r')
        capture_until(rb'NEVA_HIGH_READY:[^\n]*\n', 30)
        for _ in range(2):
            port.write(b'm')
            capture_until(rb'NEVA_HIGH_RAM_OK\r\n', 60)
        port.write(b'Zh')
        capture_until(rb'ZNEVA_HIGH_READY:[^\n]*\n', 5)
    required = [b'NEVA_HIGH_ACTIVE', b'NEVA_HIGH_IMMUTABLE_OK', b'NEVA_HIGH_COLLISION_OK',
                b'NEVA_HIGH_SGI_OK', b'Image_PA=0x0000000002000000',
                b'Image_VA=0xffff800000000000', b'online_CPUs=0x0000000000000008']
    if any(marker not in transcript for marker in required) or b'NEVA_HIGH_FAIL' in transcript \
            or b'NEVA_HIGH_EXCEPTION' in transcript:
        raise RuntimeError('missing physical acceptance marker')
    def numbers(label):
        return [int(n, 16) for n in re.findall(label.encode() + rb'=0x([0-9a-f]+)', transcript)]
    if len(numbers('timer_IRQs')) != 8 or not all(numbers('timer_IRQs')):
        raise RuntimeError('missing per-CPU timer progress')
    for label in ['SP', 'VBAR']:
        if len(numbers(label)) != 8 or any(n < 0xffff800000000000 for n in numbers(label)):
            raise RuntimeError('CPU did not move stack/vectors high')
    if len(numbers('TTBR1_PA')) != 8 or len(set(numbers('TTBR1_PA'))) != 1:
        raise RuntimeError('CPUs do not share TTBR1')
    if len(numbers('protection_faults')) != 8 or any(n < 15 for n in numbers('protection_faults')):
        raise RuntimeError('missing protection faults')
    free = numbers('PMM_free_pages')[0]
    if numbers('allocated_pages') != [free, free] or numbers('banks_seen') != [15, 15] \
            or numbers('highest_allocated_end') != [0x600000000, 0x600000000]:
        raise RuntimeError('incomplete four-bank allocator acceptance')
    record = {
        'image': str(image), 'sha256': hashlib.sha256(data).hexdigest(), 'crc32': crc,
        'bytes': len(data), 'reserved_bytes': struct.unpack_from('<Q', data, 16)[0],
        'board_crc32_matched': True, 'cpus': 8, 'free_pages': free,
        'allocation_runs': 2, 'banks_seen': numbers('banks_seen'),
        'highest_allocated_end': hex(numbers('highest_allocated_end')[0]),
        'timer_irqs': numbers('timer_IRQs'), 'protection_faults': numbers('protection_faults'),
        'shared_ttbr1_pa': hex(numbers('TTBR1_PA')[0]),
        'scope': 'EL1 high-address diagnostic, block boundary samples; no EL0 or full-byte DRAM test',
    }
    (args.output / 'physical-result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2))


if __name__ == '__main__':
    main()
