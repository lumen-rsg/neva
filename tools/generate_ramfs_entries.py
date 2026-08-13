#!/usr/bin/env python3
"""Generate the bootstrap ramfs table from embedded application headers."""

from __future__ import annotations

import argparse
from pathlib import Path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("output")
    parser.add_argument("apps", nargs="+")
    args = parser.parse_args()

    lines = ["#pragma once"]
    lines.extend(f'#include "{app}_elf.h"' for app in args.apps)
    lines.extend([
        "",
        "static StaticFile root_dir[] = {",
        '    {"etc/hello.txt", "Hello from Neva!\\n", 17},',
        '    {"etc/init.cfg", "service shell\\n", 14},',
        '    {"etc/passwd", "root:x:0:0:root:/root:/bin/nsh\\n", 31},',
        '    {"etc/shadow", "root:!:0:0:99999:7:::\\n", 22},',
        '    {"etc/group", "root:x:0:\\n", 10},',
        '    {"test.txt", "Hello from bootstrap ramfs!\\n", 28},',
    ])
    lines.extend(
        f'    {{"bin/{app}", (const char*){app}_elf, sizeof({app}_elf)}},'
        for app in args.apps
    )
    lines.extend([
        "    {NULL, NULL, 0}",
        "};",
        "",
    ])
    Path(args.output).write_text("\n".join(lines), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
