#!/usr/bin/env python3
"""Validate the physical trampoline and high kernel ELF load contract."""

from __future__ import annotations

from pathlib import Path
import struct
import sys


PHYSICAL_BASE = 0x40000000
IMAGE_BASE = 0xFFFF800000000000


def check_layout(data: bytes) -> None:
    if data[:7] != b'\x7fELF\x02\x01\x01':
        raise ValueError('expected ELF64 little-endian image')
    header = struct.unpack_from('<HHIQQQIHHHHHH', data, 16)
    kind, machine, _, entry, phoff = header[:5]
    phsize, phcount = header[8:10]
    if (kind, machine, entry, phsize) != (2, 183, PHYSICAL_BASE, 56):
        raise ValueError('invalid executable architecture, physical entry or PHDR size')
    loads = [struct.unpack_from('<IIQQQQQQ', data, phoff + i * phsize)
             for i in range(phcount)]
    if [p[0] for p in loads] != [1] * 5 or [p[1] for p in loads] != [5, 6, 5, 4, 6]:
        raise ValueError('expected physical RX/RW and high RX/R/RW LOAD segments')
    previous_end = PHYSICAL_BASE
    for index, (_, _, offset, va, pa, filesz, memsz, align) in enumerate(loads):
        expected_va = pa if index < 2 else pa - PHYSICAL_BASE + IMAGE_BASE
        if va != expected_va or pa < previous_end or pa % 4096:
            raise ValueError(f'segment {index}: invalid VA/PA layout or overlap')
        if filesz > memsz or not memsz or offset + filesz > len(data):
            raise ValueError(f'segment {index}: invalid file/memory extent')
        if align < 4096 or align & (align - 1) or (offset - va) % align:
            raise ValueError(f'segment {index}: invalid alignment')
        previous_end = pa + memsz
    if loads[0][3:5] != (PHYSICAL_BASE, PHYSICAL_BASE):
        raise ValueError('entry must start the physical trampoline')
    if loads[1][5:7] != (0, 8 * 4096) or loads[1][4] + loads[1][6] > PHYSICAL_BASE + 0x10000:
        raise ValueError('bootstrap table arena must fit below high text')
    if loads[2][4] != PHYSICAL_BASE + 0x10000 or previous_end > PHYSICAL_BASE + 0x40000000:
        raise ValueError('high Image exceeds the bootstrap RAM view')


def main() -> int:
    global PHYSICAL_BASE
    if len(sys.argv) == 4 and sys.argv[2] == "--physical-base":
        PHYSICAL_BASE = int(sys.argv[3], 0)
    elif len(sys.argv) != 2:
        print('usage: check_kernel_layout.py <kernel.elf>', file=sys.stderr)
        return 2
    try:
        check_layout(Path(sys.argv[1]).read_bytes())
    except (ValueError, struct.error, OSError) as error:
        print(f'kernel_layout_test: {error}', file=sys.stderr)
        return 1
    print('kernel_layout_test: PASS (physical entry, disjoint load extents, high RX/R/RW)')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
