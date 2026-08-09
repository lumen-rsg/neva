#!/usr/bin/env python3
"""Require separate RX, R, and RW load segments in the linked kernel."""

from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: check_kernel_layout.py <kernel.elf>", file=sys.stderr)
        return 2
    kernel = Path(sys.argv[1])
    output = subprocess.check_output(["readelf", "-lW", str(kernel)], text=True)
    flags = []
    pattern = re.compile(
        r"^\s*LOAD\s+\S+\s+\S+\s+\S+\s+\S+\s+\S+\s+(.+?)\s+0x[0-9a-fA-F]+\s*$"
    )
    for line in output.splitlines():
        match = pattern.match(line)
        if match:
            flags.append(match.group(1).replace(" ", ""))
    if flags != ["RE", "R", "RW"]:
        print(f"kernel_layout_test: invalid LOAD flags {flags}", file=sys.stderr)
        return 1
    print("kernel_layout_test: PASS (RX, R, RW)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
