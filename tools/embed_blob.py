#!/usr/bin/env python3
"""Encode an immutable binary artifact as a C byte array."""

from __future__ import annotations

import argparse
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--symbol", required=True)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()

    data = args.input.read_bytes()
    lines = [
        "#pragma once",
        "#include <stddef.h>",
        "",
        f"static const unsigned char {args.symbol}[] = {{",
    ]
    for offset in range(0, len(data), 12):
        chunk = ", ".join(f"0x{byte:02x}" for byte in data[offset:offset + 12])
        lines.append(f"    {chunk},")
    lines.extend([
        "};",
        f"static const size_t {args.symbol}_len = sizeof({args.symbol});",
        "",
    ])
    args.output.write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
