#!/usr/bin/env python3
"""Generate a minimal 1-unit InitManifest binary for standalone kernel fixtures."""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import zlib

MAGIC = 0x314D494E  # "NIM1"
VERSION = 1
HEADER_SIZE = 72
UNIT_SIZE = 64
EDGE_SIZE = 8
CAPABILITY_SIZE = 24
FS_RULE_SIZE = 32
INIT_UNIT_TARGET = 4


def build_minimal_manifest() -> bytes:
    strings = b"\x00default.target\x00"
    name_offset = 1
    name_length = len(b"default.target")

    unit = bytearray(UNIT_SIZE)
    struct.pack_into("<IH", unit, 0, name_offset, name_length)
    unit[6] = INIT_UNIT_TARGET
    unit[7] = 0  # service_type (unused for target)
    # All remaining unit fields (executable, argv, flags, timeouts, root_mode=0) are 0.

    units_offset = HEADER_SIZE
    edges_offset = units_offset + UNIT_SIZE
    capabilities_offset = edges_offset
    fs_rules_offset = capabilities_offset
    strings_offset = fs_rules_offset
    total_size = strings_offset + len(strings)

    header = bytearray(HEADER_SIZE)
    struct.pack_into(
        "<IHHIIHHHH",
        header,
        0,
        MAGIC,
        VERSION,
        HEADER_SIZE,
        total_size,
        0,  # CRC placeholder
        1,  # unit_count
        0,  # edge_count
        0,  # capability_count
        0,  # fs_rule_count
    )
    struct.pack_into(
        "<HHHHIIIIII",
        header,
        24,
        UNIT_SIZE,
        EDGE_SIZE,
        CAPABILITY_SIZE,
        FS_RULE_SIZE,
        len(strings),
        units_offset,
        edges_offset,
        capabilities_offset,
        fs_rules_offset,
        strings_offset,
    )

    blob = bytearray(header + unit + strings)
    crc = zlib.crc32(blob) & 0xFFFFFFFF
    struct.pack_into("<I", blob, 12, crc)
    return bytes(blob)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(build_minimal_manifest())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
