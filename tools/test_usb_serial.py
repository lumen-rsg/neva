#!/usr/bin/env python3
"""RAM-load the RK3588 USB probe; enumerate only, never write USB or SD storage."""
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
from test_silt_ram import Session
from board_reset import reset_and_park
from usb_inspect_serial import inspect_usb


def wait_qualification(session, marker, timeout=120):
    end = time.monotonic() + timeout
    current = bytearray()
    failures = (b'PANIC_RECORD', b'Synchronous Abort', b'USB_EL0_FAILED',
                b'BOOT_RECOVERY:', b'BootBundle object verification failed', b'Thread fault',
                b'initd: default transaction failed')
    while time.monotonic() < end:
        chunk = session.read()
        if not chunk:
            continue
        current.extend(chunk)
        session.output.extend(chunk)
        session.log.write(chunk)
        session.log.flush()
        if any(failure in current for failure in failures):
            raise RuntimeError('USB qualification failed: ' + repr(current[-2000:]))
        if marker in current:
            return
    raise TimeoutError('USB qualification deadline: ' + repr(current[-2000:]))


def parse_el0_inspection(output):
    devices = re.findall(rb'USB_EL0_DEVICE: vid=(\d+) pid=(\d+)', output)
    configs = re.findall(rb'USB_EL0_CONFIG: bytes=(\d+) interfaces=(\d+)', output)
    interfaces = re.findall(rb'USB_EL0_INTERFACE: class=(\d+) protocol=(\d+) endpoints=(\d+)', output)
    if len(devices) != 2 or len(configs) != 2 or devices[0] != devices[1] or configs[0] != configs[1]:
        raise RuntimeError('expected two matching EL0 USB enumerations')
    count = int(configs[0][1])
    if len(interfaces) != count * 2 or interfaces[:count] != interfaces[count:]:
        raise RuntimeError('EL0 interface reports differ')
    return {'vendor_id': f'{int(devices[0][0]):04x}', 'product_id': f'{int(devices[0][1]):04x}',
            'configuration_bytes': int(configs[0][0]),
            'interfaces': [{'class': int(c), 'protocol': int(p), 'endpoints': int(e)}
                           for c, p, e in interfaces[:count]],
            'matching_enumerations': 2, 'origin': 'EL0 usbcheck'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--device', default='/dev/ttyUSB0')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--reset-before', action='store_true', help='reset a responsive kernel-probe first')
    parser.add_argument('--reset-after', action='store_true', help='reset and park after successful checks')
    parser.add_argument('--hid', action='store_true', help='require boot keyboard input qualification')
    parser.add_argument('--service', action='store_true', help='qualify the EL0 USB service profile')
    parser.add_argument('--transport', action='store_true', help='require the structured transport qualification')
    parser.add_argument('--inspect', action='store_true', help='verify two matching UART inspection responses')
    parser.add_argument('--input-interval-ms', type=float, default=2.0,
                        help='pace console input; bootstrap UART has no flow control')
    args = parser.parse_args()
    if not 0 <= args.input_interval_ms <= 100:
        parser.error('input interval must be between 0 and 100 ms')
    if args.hid and not args.service:
        parser.error('--hid requires --service')
    if args.service and (args.transport or args.inspect):
        parser.error('--service cannot be combined with privileged probe checks')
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
        if args.reset_before:
            reset_and_park(session)
        def command(text):
            session.write(text.encode() + b'\r')
            return session.until(b'=> ', 10)
        command('')
        reply = command('help unzip')
        if b'unzip srcaddr dstaddr' not in reply:
            raise RuntimeError('U-Boot unzip is required for this bounded RAM transfer')
        # Firmware initializes clocks/PHY tuning, then retires every USB DMA ring.
        command('usb start')
        command('usb tree')
        command('usb stop')
        for base in (0xfc000000, 0xfc400000):
            reply = command(f'md.l {base + 0x20:x} 2')
            match = re.search(rb':\s*([0-9a-f]{8})\s+([0-9a-f]{8})', reply, re.I)
            if not match or int(match[1], 16) & 1 or not int(match[2], 16) & 1:
                raise RuntimeError('firmware xHCI DMA not halted')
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
        wait_qualification(session, b'USB_EL0_QUALIFIED' if args.service else b'KERNEL_PROBE_READY:',
                           timeout=600 if args.hid else 120)
        session.write(b'h')
        session.until(b'KERNEL_PROBE_ALIVE', 10)
        required = [b'USB_PROBE_COMMAND_WRAP_OK: 600 correlated completions',
                    b'USB_PROBE_DEVICE_DESCRIPTOR_OK', b'USB_PROBE_ENUMERATION_OK',
                    b'USB_PROBE_HALTED', b'KERNEL_PROBE: execution CPU mask=255',
                    b'KERNEL_PROBE: workers completed=16', b'smp: online cpus=8']
        if args.service:
            if b'USB_SERVICE_INITD_READY' not in session.output:
                session.until(b'USB_SERVICE_INITD_READY', 10)
            required = [b'USB_EL0_WORKER_PROTECTED', b'USB_EL0_OWNER_EXIT_ACTIVE', b'USB_EL0_OWNER_RESTART_OK',
                        b'USB_EL0_AUTHORITY_OK', b'USB_EL0_RING_WRAP_OK',
                        b'USB_EL0_CLOSE_REOPEN_OK', b'USB_EL0_QUALIFIED',
                        b'USB_SERVICE_INITD_READY', b'smp: online cpus=8']
            if b'USB_EL0_FAILED' in session.output:
                raise RuntimeError('EL0 USB qualification failed')
        if args.hid:
            required += [b'USB_HID_IDLE_OK', b'USB_HID_RING_WRAP_OK: at least 16 reports on 15-entry ring', b'USB_HID_RETIRE_ARMED',
                         b'USB_HID_INPUT_OK: NevaNeva+Enter press release shift idle', b'USB_HID_QUALIFIED']
        if args.transport:
            required += [b'USB_TRANSPORT_REJECTIONS_OK', b'USB_TRANSPORT_SHORT_READ_OK',
                         b'USB_TRANSPORT_NO_DATA_OK', b'USB_TRANSPORT_TRANSFER_WRAP_OK',
                         b'USB_TRANSPORT_REOPEN_OK', b'USB_TRANSPORT_ERROR_RECOVERY_OK',
                         b'USB_TRANSPORT_QUALIFIED']
        if b'USB_PROBE_FAILED' in session.output or b'USB_PROBE_HALT_FAILED' in session.output:
            raise RuntimeError('USB probe failed; see hardware.log')
        for marker in required:
            if marker not in session.output:
                raise RuntimeError('missing marker: ' + repr(marker))
        for cpu in range(8):
            assert f'MMU_HIGH_LAYOUT: cpu verified {cpu}'.encode() in session.output
            assert f'timer: cpu verified {cpu}'.encode() in session.output
        passed = [m.decode() for m in required]
        inspection = parse_el0_inspection(session.output) if args.service else None
        if args.inspect:
            inspection = inspect_usb(session)
            if inspect_usb(session) != inspection:
                raise RuntimeError('consecutive USB inspections differ')
        if args.reset_after:
            reset_and_park(session)
    record = {'image_sha256': hashlib.sha256(data).hexdigest(), 'crc32': crc,
              'board_crc_matched': True, 'bytes': len(data), 'reserved_bytes': footprint,
              'transfer_bytes': len(compressed), 'cpus': 8, 'passed': passed,
              'input_interval_ms': args.input_interval_ms, 'hid_qualified': args.hid,
              'parked_after_test': args.reset_after,
              'inspection': inspection,
              'scope': ('EL0 USB capability, owner-death and descriptor qualification; no Silt integration'
                        if args.service else
                        ('Structured USB DMA transport qualification' if args.transport else 'USB descriptor probe')
                        + '; privileged client; no EL0 USB')
                       + '; firmware PHY/clock prerequisite'}
    (args.output / 'result.json').write_text(json.dumps(record, indent=2) + '\n')
    print(json.dumps(record, indent=2))


if __name__ == '__main__':
    main()
