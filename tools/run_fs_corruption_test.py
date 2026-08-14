#!/usr/bin/env python3
"""Boot three corrupt filesystem images and require fail-closed mounts."""

import argparse
import os
from pathlib import Path
import select
import shutil
import struct
import subprocess
import tempfile
import time


def qemu_command(args, scratch, disk, ext4, nevfs):
    return [
        'qemu-system-aarch64',
        '-M', 'virt,gic-version=3',
        '-cpu', 'cortex-a72',
        '-smp', '1',
        '-nographic',
        '-kernel', str(args.kernel),
        '-drive', f'file={scratch},format=raw,if=none,id=hd3',
        '-device', 'virtio-blk-device,drive=hd3',
        '-drive', f'file={disk},format=raw,if=none,id=hd0',
        '-device', 'virtio-blk-device,drive=hd0',
        '-drive', f'file={ext4},format=raw,if=none,id=hd1',
        '-device', 'virtio-blk-device,drive=hd1',
        '-drive', f'file={nevfs},format=raw,if=none,id=hd2',
        '-device', 'virtio-blk-device,drive=hd2',
    ]


def boot_until(args, scratch, disk, ext4, nevfs, marker):
    process = subprocess.Popen(
        qemu_command(args, scratch, disk, ext4, nevfs),
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    output = bytearray()
    deadline = time.monotonic() + 20
    try:
        while time.monotonic() < deadline:
            ready, _, _ = select.select([process.stdout], [], [], 0.5)
            if ready:
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    break
                output.extend(chunk)
                boot_settled = (
                    b'B2_RESCUE_TARGET: ENTERED' in output
                    or b'1000$ ' in output
                    or b'# ' in output
                )
                if marker in output and boot_settled:
                    return True, bytes(output)
    finally:
        process.kill()
        process.wait()
    return False, bytes(output)


def patch_u32(path, offset, transform):
    with path.open('r+b') as image:
        image.seek(offset)
        value = struct.unpack('<I', image.read(4))[0]
        image.seek(offset)
        image.write(struct.pack('<I', transform(value) & 0xFFFFFFFF))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--ext4', type=Path, required=True)
    parser.add_argument('--nevfs', type=Path, required=True)
    args = parser.parse_args()

    cases = [
        ('fat32-oversized-geometry', 'disk', 32,
         lambda value: value + 0x100000,
         b'B5_FSD: FAIL parse kind=1'),
        ('ext4-unsupported-incompat', 'ext4', 1024 + 96,
         lambda value: value | 0x80,
         b'B5_FSD: FAIL parse kind=2'),
        ('nevfs-free-count-mismatch', 'nevfs', 4096 + 20,
         lambda value: value + 1,
         b'B5_FSD: FAIL parse kind=3'),
    ]

    with tempfile.TemporaryDirectory(prefix='neva-fs-corrupt-') as temp_name:
        temp = Path(temp_name)
        scratch = temp / 'scratch.img'
        with scratch.open('wb') as image:
            image.truncate(1024 * 1024)
        for name, target, offset, transform, marker in cases:
            images = {
                'disk': temp / f'{name}-fat.img',
                'ext4': temp / f'{name}-ext4.img',
                'nevfs': temp / f'{name}-nevfs.img',
            }
            shutil.copyfile(args.disk, images['disk'])
            shutil.copyfile(args.ext4, images['ext4'])
            shutil.copyfile(args.nevfs, images['nevfs'])
            patch_u32(images[target], offset, transform)
            passed, output = boot_until(
                args, scratch, images['disk'], images['ext4'], images['nevfs'],
                marker)
            if not passed:
                print(f'{name}: FAIL')
                print(output.decode('utf-8', errors='replace')[-3000:])
                return 1
            print(f'{name}: PASS')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
