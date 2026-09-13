#!/usr/bin/env python3
"""Validate the bootable ARM64 diagnostic Image header and reserved footprint."""
import argparse
from pathlib import Path
import struct


def check_relocations(path: Path) -> None:
    elf = path.read_bytes()
    if elf[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', elf, 18)[0] != 183:
        raise ValueError('expected a little-endian AArch64 ELF64')
    section_offset = struct.unpack_from('<Q', elf, 40)[0]
    section_size, section_count = struct.unpack_from('<HH', elf, 58)
    sections = [struct.unpack_from('<IIQQQQIIQQ', elf, section_offset + i * section_size)
                for i in range(section_count)]
    count = 0
    # Branch/ADR/ADRP/PREL and low-12 address fragments remain valid after a
    # 2 MiB aligned move. Absolute addresses and GOT-dependent code do not.
    allowed = {260, 261, 262, 273, 274, 275, 276, 277, 278, 279, 280,
               282, 283, 284, 285, 286, 299}
    for section in sections:
        if section[1] != 4:  # SHT_RELA
            continue
        target = sections[section[7]]
        if not target[2] & 2:  # SHF_ALLOC: ignore DWARF relocations
            continue
        symbols = sections[section[6]]
        strings = sections[symbols[6]]
        for offset in range(section[4], section[4] + section[5], 24):
            address, info, addend = struct.unpack_from('<QQq', elf, offset)
            kind = info & 0xFFFFFFFF
            symbol = struct.unpack_from('<IBBHQQ', elf, symbols[4] + (info >> 32) * 24)
            name_start = strings[4] + symbol[0]
            name = elf[name_start:elf.index(b'\0', name_start)]
            # The only absolute header relocation is a SIZE, not a pointer.
            if kind == 257 and address == 16 and name == b'__image_size' and addend == 0:
                continue
            if kind not in allowed:
                raise ValueError(f'non-movable relocation {kind} at {address:#x}: {name!r}')
            count += 1
    if not count:
        raise ValueError('missing relocation evidence: link with --emit-relocs')
    print(f'PC-relative executable/data relocations: PASS ({count})')


def check(path: Path) -> None:
    image = path.read_bytes()
    if len(image) < 64:
        raise ValueError("truncated ARM64 header")
    code0, code1, offset, size, flags, r2, r3, r4, magic, r5 = struct.unpack_from(
        "<IIQQQQQQII", image
    )
    if magic != 0x644D5241 or code0 & 0xFC000000 != 0x14000000:
        raise ValueError("invalid Image magic or entry branch")
    entry = (code0 & 0x3FFFFFF) * 4
    if not 64 <= entry < len(image):
        raise ValueError("entry branch outside executable payload")
    if offset != 0 or flags != 8 or any((code1, r2, r3, r4, r5)):
        raise ValueError("unexpected diagnostic load contract")
    if not len(image) + 0x14000 <= size <= 2 * 1024 * 1024:
        raise ValueError("Image footprint must reserve BSS and 80 KiB of stacks")
    print(f"ARM64 Image: PASS ({len(image)} file bytes, {size} reserved bytes)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--elf", type=Path)
    args = parser.parse_args()
    check(args.image)
    if args.elf:
        check_relocations(args.elf)
