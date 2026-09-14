#!/usr/bin/env python3
"""Transfer a fixed-load kernel-probe Image to RK3588 via U-Boot YMODEM.

Only volatile board RAM is modified. UART must be released and parked at U-Boot.
"""
import argparse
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    data = args.image.read_bytes()
    if len(data) < 64 or struct.unpack_from('<I', data, 56)[0] != 0x644d5241:
        raise ValueError('expected ARM64 Image')
    footprint = struct.unpack_from('<Q', data, 16)[0]
    if footprint < len(data) or footprint > 0x10000000:
        raise ValueError('invalid reserved footprint')
    crc = f'{zlib.crc32(data):08x}'
    args.output.mkdir(parents=True, exist_ok=True)
    retained = (args.output/'neva-Image').resolve()
    shutil.copy2(args.image, retained)
    transcript = bytearray()
    with serial.Serial(args.device, 1500000, timeout=.1, exclusive=True) as port, \
            (args.output/'hardware.log').open('wb') as log:
        def until(pattern, seconds):
            current = bytearray()
            end = time.monotonic() + seconds
            while time.monotonic() < end:
                chunk = port.read(4096)
                if chunk:
                    current.extend(chunk); transcript.extend(chunk); log.write(chunk); log.flush()
                    if b'PANIC_RECORD' in current or b'Synchronous Abort' in current:
                        raise RuntimeError('board exception; see hardware.log')
                    if re.search(pattern, current): return bytes(current)
            raise TimeoutError(f'UART deadline {pattern!r}; see hardware.log')
        def command(text):
            port.write(text.encode()+b'\r');port.flush()
            return until(rb'=>\s*$',5)
        command('')
        port.write(b'loady 0x02000000\r')
        until(rb'Ready for binary \(ymodem\) download[^\n]*\n',5)
        os.set_blocking(port.fileno(),True)
        try:
            with (args.output/'ymodem.log').open('wb') as progress:
                result = subprocess.run(['sb','--ymodem','--binary',str(retained)],
                                        stdin=port.fileno(),stdout=port.fileno(),stderr=progress,timeout=240)
        finally:
            os.set_blocking(port.fileno(),False);port.timeout=.1
        if result.returncode: raise RuntimeError('YMODEM failed')
        until(rb'=>\s*$',5)
        reply=command(f'crc32 0x02000000 {len(data):x}')
        if not re.search(rb'==>\s*'+crc.encode(),reply,re.I): raise RuntimeError('CRC mismatch')
        reply=command('fdt move ${fdtcontroladdr} 0x12000000 0x40000')
        if b'ERROR' in reply or b'libfdt' in reply: raise RuntimeError('FDT move failed')
        port.write(b'booti 0x02000000 - 0x12000000\r')
        until(rb'KERNEL_PROBE_READY:[^\n]*\n',90)
        port.write(b'h')
        until(rb'KERNEL_PROBE_ALIVE[^\n]*\n',10)
    for cpu in range(8):
        assert f'MMU_HIGH_LAYOUT: cpu verified {cpu}'.encode() in transcript
        assert f'timer: cpu verified {cpu}'.encode() in transcript
    for marker in [b'KERNEL_PROBE: RAM banks=4',b'KERNEL_PROBE: execution CPU mask=255',
                   b'KERNEL_PROBE: workers completed=16',b'smp: online cpus=8']:
        assert marker in transcript,marker
    record={'sha256':hashlib.sha256(data).hexdigest(),'crc32':crc,'board_crc_matched':True,
            'bytes':len(data),'reserved_bytes':footprint,'cpus':8,'kernel_workers':16,
            'scope':'production EL1 kernel MMU/PMM/GIC/timer/scheduler and polled UART; no EL0 services',
            'image':str(retained)}
    (args.output/'result.json').write_text(json.dumps(record,indent=2)+'\n')
    print(json.dumps(record,indent=2))


if __name__=='__main__':main()
