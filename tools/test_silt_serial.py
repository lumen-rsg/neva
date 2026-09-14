#!/usr/bin/env python3
"""Load Silt on RK3588 over UART and test the selected RAM or SD root."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import time
import zlib
import serial
from test_silt_ram import Session, test_session


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--storage', choices=['ram', 'sd'], default='ram',
                        help='sd requires an already-flashed Silt card; tests write its root')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--input-interval-ms', type=float, default=2.0,
                        help='pace console input; bootstrap UART has no flow control')
    args = parser.parse_args()
    if not 0 <= args.input_interval_ms <= 100:
        parser.error('input interval must be between 0 and 100 ms')
    data = args.image.read_bytes()
    if len(data) < 64 or struct.unpack_from('<I', data, 56)[0] != 0x644d5241:
        raise ValueError('expected ARM64 Image')
    footprint = struct.unpack_from('<Q', data, 16)[0]
    if footprint < len(data) or footprint > 0x08000000:
        raise ValueError('invalid reserved footprint')
    compressed = gzip.compress(data, mtime=0)
    if len(compressed) > 0x01000000:
        raise ValueError('compressed input exceeds staging region')
    args.output.mkdir(parents=True, exist_ok=True)
    retained = (args.output / 'neva-Image').resolve()
    shutil.copyfile(args.image, retained)
    packed = retained.with_suffix('.gz')
    packed.write_bytes(compressed)
    crc = f'{zlib.crc32(data):08x}'
    with serial.Serial(args.device, 1500000, timeout=.1, exclusive=True) as port, \
            (args.output / 'hardware.log').open('wb') as log:
        def write(data):
            # Full-speed pasted lines can overrun the firmware UART FIFO during
            # kernel IRQ-masked regions. YMODEM retains its own block pacing.
            for value in data:
                port.write(bytes([value]))
                port.flush()
                if args.input_interval_ms:
                    time.sleep(args.input_interval_ms / 1000)
        session = Session(lambda: port.read(4096), write, log)
        def command(text):
            session.write(text.encode() + b'\r')
            return session.until(b'=> ', 10)
        command('')
        reply = command('help unzip')
        if b'unzip srcaddr dstaddr' not in reply:
            raise RuntimeError('U-Boot unzip is required for this bounded RAM transfer')
        if args.storage == 'sd':
            reply = command('mmc dev 1')
            if b'mmc1 is current device' not in reply:
                raise RuntimeError('SD card initialization failed')
        session.write(b'loady 0x10000000\r')
        session.until(b'Ready for binary (ymodem) download', 10)
        os.set_blocking(port.fileno(), True)
        try:
            with (args.output / 'ymodem.log').open('wb') as progress:
                result = subprocess.run(['sb', '--ymodem', '--binary', '--1k', str(packed)],
                    stdin=port.fileno(), stdout=port.fileno(), stderr=progress,
                    timeout=max(240, len(compressed) // 5000 + 60))
        finally:
            os.set_blocking(port.fileno(), False)
            port.timeout = .1
        if result.returncode:
            raise RuntimeError('YMODEM failed')
        session.until(b'=> ', 10)
        reply = command(f'crc32 0x10000000 {len(compressed):x}')
        packed_crc = f'{zlib.crc32(compressed):08x}'.encode()
        if not re.search(rb'==>\s*' + packed_crc, reply, re.I):
            raise RuntimeError('compressed CRC mismatch')
        reply = command(f'unzip 0x10000000 0x02000000 {len(data):x}')
        if b'Uncompressed size:' not in reply:
            raise RuntimeError('U-Boot decompression failed')
        reply = command(f'crc32 0x02000000 {len(data):x}')
        if not re.search(rb'==>\s*' + crc.encode(), reply, re.I):
            raise RuntimeError('Image CRC mismatch')
        reply = command('fdt move ${fdtcontroladdr} 0x12000000 0x40000')
        if b'ERROR' in reply or b'libfdt' in reply:
            raise RuntimeError('FDT move failed')
        session.write(b'booti 0x02000000 - 0x12000000\r')
        passed = test_session(session, 8, args.storage)
    record = {'image_sha256': hashlib.sha256(data).hexdigest(), 'crc32': crc,
              'board_crc_matched': True, 'bytes': len(data), 'reserved_bytes': footprint,
              'transfer_bytes': len(compressed), 'cpus': 8, 'passed': passed,
              'input_interval_ms': args.input_interval_ms,
              'storage': args.storage,
              'scope': 'UART-loaded kernel; EL0 Silt/Dash with ' + args.storage + ' NevFS root'}
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2))


if __name__ == '__main__':
    main()
