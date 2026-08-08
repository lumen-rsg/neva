#!/usr/bin/env python3
"""Strip an ELF copy and encode it as a C byte array."""

from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--strip", required=True)
    parser.add_argument("--symbol", required=True)
    parser.add_argument("input")
    parser.add_argument("output")
    args = parser.parse_args()

    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temp_dir:
        stripped = Path(temp_dir) / "embedded.elf"
        subprocess.run(
            [args.strip, "--strip-all", "-o", stripped, args.input],
            check=True,
        )
        data = stripped.read_bytes()

    with output.open("w", encoding="utf-8") as header:
        header.write("#pragma once\n#include <stddef.h>\n\n")
        header.write(f"static const unsigned char {args.symbol}[] = {{\n")
        for offset in range(0, len(data), 12):
            chunk = ", ".join(f"0x{byte:02x}" for byte in data[offset:offset + 12])
            header.write(f"    {chunk},\n")
        header.write("};\n")
        header.write(f"static const size_t {args.symbol}_len = sizeof({args.symbol});\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
