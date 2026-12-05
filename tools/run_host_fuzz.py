#!/usr/bin/env python3
"""Compile and run bounded sanitizer-backed parser fuzz campaigns."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


SOURCE_DIR = Path(__file__).resolve().parent.parent
COMMON = [
    "-std=c2x",
    "-O1",
    "-g",
    "-fno-omit-frame-pointer",
    "-fsanitize=fuzzer,address,undefined",
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Werror",
]
TARGETS = {
    "elf": [
        "core/elf/validate.c",
        "core/elf/load_buffer.c",
        "core/elf/load_vmo.c",
        "core/vm/pool.c",
        "core/vm/backing.c",
        "core/vm/lifetime.c",
        "core/vm/layout.c",
        "core/vm/area_map.c",
        "core/vm/protect.c",
        "core/vm/retained.c",
        "core/vm_quota.c",
        "core/spinlock.c",
        "tests/fuzz/elf_fuzz.c",
        "-DNEVA_HOST_TEST",
    ],
    "dtb": ["adapters/drivers/fdt/dtb.c", "tests/fuzz/dtb_fuzz.c", "-DLOG_LEVEL=4"],
    "filesystem": ["core/fs_format.c", "tests/fuzz/fs_format_fuzz.c"],
    "init-manifest": [
        "core/init_manifest_format.c",
        "tests/fuzz/init_manifest_fuzz.c",
    ],
    "boot-bundle": [
        "core/boot_bundle_format.c",
        "tests/fuzz/boot_bundle_fuzz.c",
    ],
    "filesystem-service": [
        "core/filesystem_service_format.c",
        "tests/fuzz/filesystem_service_fuzz.c",
    ],
    "service-format": [
        "core/service_format.c",
        "tests/fuzz/service_format_fuzz.c",
    ],
}


def main() -> int:
    compiler = shutil.which(os.environ.get("CLANG", "clang"))
    if not compiler:
        print("host_fuzz_test: clang is required", file=sys.stderr)
        return 2

    environment = os.environ.copy()
    environment["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"
    with tempfile.TemporaryDirectory(prefix="neva-fuzz-") as temporary:
        output_dir = Path(temporary)
        for name, sources in TARGETS.items():
            output = output_dir / name
            command = [
                compiler,
                *COMMON,
                f"-I{SOURCE_DIR / 'ports'}",
                f"-I{SOURCE_DIR / 'core'}",
                f"-I{SOURCE_DIR / 'apps'}",
                *[
                    str(SOURCE_DIR / item) if not item.startswith("-") else item
                    for item in sources
                ],
                "-o",
                str(output),
            ]
            subprocess.run(command, check=True, env=environment)
            fuzz = subprocess.run(
                [str(output), "-runs=5000", "-max_len=4096", "-timeout=5"],
                capture_output=True,
                text=True,
                env=environment,
            )
            if fuzz.returncode != 0:
                print(fuzz.stdout, end="", file=sys.stderr)
                print(fuzz.stderr, end="", file=sys.stderr)
                return fuzz.returncode
            print(f"host_fuzz_test: {name} PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
