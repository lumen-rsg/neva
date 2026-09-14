#!/usr/bin/env python3
"""Build an Orange Pi 5 Ultra SD image for existing SPI U-Boot (no disk writes)."""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import zlib

BOOT_START = 2048
BOOT_SECTORS = 131072
ROOT_START = BOOT_START + BOOT_SECTORS
BOOT_COMMANDS = b'''echo Booting Silt from SD via SPI U-Boot
if mmc dev 1; then
  if fatload mmc 1:1 0x02000000 neva-Image; then
    if fdt move ${fdtcontroladdr} 0x12000000 0x40000; then
      booti 0x02000000 - 0x12000000
    fi
  fi
fi
echo Silt SD boot failed
'''


def boot_script(commands):
    # Legacy U-Boot script payload: size vector, terminator, script bytes.
    data = struct.pack('>II', len(commands), 0) + commands
    header = bytearray(struct.pack('>7I4B32s', 0x27051956, 0, 0, len(data),
                                  0, 0, zlib.crc32(data), 5, 22, 6, 0,
                                  b'Silt Orange Pi 5 Ultra'))
    struct.pack_into('>I', header, 4, zlib.crc32(header))
    return bytes(header) + data


def partition_entry(active, kind, start, count):
    return struct.pack('<B3sB3sII', active, b'\xfe\xff\xff', kind,
                       b'\xfe\xff\xff', start, count)


def make_mbr(root_sectors):
    mbr = bytearray(512)
    struct.pack_into('<I', mbr, 440, 0x544c4953)
    mbr[446:462] = partition_entry(0x80, 0x0c, BOOT_START, BOOT_SECTORS)
    mbr[462:478] = partition_entry(0, 0xda, ROOT_START, root_sectors)
    mbr[510:] = b'\x55\xaa'
    return mbr


def digest(path):
    with path.open('rb') as source:
        return hashlib.file_digest(source, 'sha256').hexdigest()


def build(image, rootfs, output):
    image, rootfs, output = image.resolve(), rootfs.resolve(), output.resolve()
    if output.exists():
        raise ValueError('output already exists; choose a new regular file')
    kernel = image.read_bytes()
    root = rootfs.read_bytes()
    if len(kernel) < 64 or struct.unpack_from('<I', kernel, 56)[0] != 0x644d5241:
        raise ValueError('kernel must be an ARM64 Image')
    footprint = struct.unpack_from('<Q', kernel, 16)[0]
    if footprint < len(kernel) or footprint > 0x08000000:
        raise ValueError('kernel exceeds the board load window')
    if len(root) < 8192 or len(root) % 4096 or len(root) > 1024**3:
        raise ValueError('rootfs must be a block-aligned NevFS image of at most 1 GiB')
    if (struct.unpack_from('<III', root, 4096) != (0x4e564653, 1, 4096)
            or struct.unpack_from('<I', root, 4108)[0] != len(root) // 4096):
        raise ValueError('rootfs is not NevFS v1')
    for tool in ('mkfs.vfat', 'mcopy'):
        if not shutil.which(tool):
            raise ValueError(f'{tool} is required')
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='silt-sd-', dir=output.parent) as temp:
        temp = Path(temp)
        fat = temp / 'boot.fat'
        with fat.open('wb') as f:
            f.truncate(BOOT_SECTORS * 512)
        subprocess.run(['mkfs.vfat', '--invariant', '-F', '32', '-s', '1',
                        '-n', 'SILTBOOT', '-i', '53494c54', str(fat)], check=True,
                       stdout=subprocess.DEVNULL)
        for name, data in [('neva-Image', kernel), ('boot.scr', boot_script(BOOT_COMMANDS)),
                           ('boot.cmd', BOOT_COMMANDS)]:
            path = temp / name
            path.write_bytes(data)
            os.utime(path, (315532800, 315532800))
            subprocess.run(['mcopy', '-m', '-i', str(fat), str(path), '::/' + name],
                           check=True, env={**os.environ, 'TZ': 'UTC'})
        with (temp / 'sd.img').open('wb') as f:
            f.write(make_mbr(len(root) // 512))
            f.seek(BOOT_START * 512)
            with fat.open('rb') as source:
                shutil.copyfileobj(source, f)
            f.seek(ROOT_START * 512)
            f.write(root)
        # Extract the boot files through an independent FAT implementation.
        for name, expected in [('neva-Image', kernel), ('boot.scr', boot_script(BOOT_COMMANDS))]:
            recovered = temp / ('check-' + name)
            subprocess.run(['mcopy', '-i', str(fat), '::/' + name, str(recovered)], check=True)
            if recovered.read_bytes() != expected:
                raise ValueError('FAT verification failed')
        (temp / 'sd.img').rename(output)
    compressed = output.with_suffix(output.suffix + '.gz')
    with output.open('rb') as source, compressed.open('xb') as target:
        with gzip.GzipFile(filename='', mode='wb', fileobj=target, mtime=0) as gz:
            shutil.copyfileobj(source, gz)
    record = {'board': 'Orange Pi 5 Ultra', 'bootloader': 'existing SPI U-Boot',
              'image': str(output), 'bytes': output.stat().st_size,
              'sha256': digest(output), 'gzip_sha256': digest(compressed),
              'kernel_sha256': hashlib.sha256(kernel).hexdigest(),
              'rootfs_sha256': hashlib.sha256(root).hexdigest(),
              'root_start_sector': ROOT_START, 'root_sectors': len(root) // 512,
              'root_capacity_bytes': len(root),
              'scope': 'FAT boot partition and bounded NevFS root; no SPI firmware; no automatic root growth'}
    output.with_suffix('.json').write_text(json.dumps(record, indent=2) + '\n')
    output.with_suffix('.sha256').write_text(record['sha256'] + '  ' + output.name + '\n')
    return record


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--rootfs', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(build(args.kernel, args.rootfs, args.output), indent=2))
