#!/usr/bin/env python3
"""Boot the B2 negative-path kernel and require fail-closed recovery."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import select
import subprocess
import sys
import time

from qemu_dtb import prepared_qemu_command


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--kernel", required=True, type=Path)
    parser.add_argument("--disk", required=True, type=Path)
    parser.add_argument("--ext4", required=True, type=Path)
    parser.add_argument("--nevfs", required=True, type=Path)
    parser.add_argument("--marker", default="B2_CORRUPTION_RECOVERY: PASS")
    args = parser.parse_args()
    marker = args.marker.encode()
    command = [
        "qemu-system-aarch64", "-M", "virt,gic-version=3",
        "-cpu", "cortex-a72", "-smp", "1", "-nographic",
        "-kernel", str(args.kernel),
        "-drive", f"file={args.disk},format=raw,if=none,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-drive", f"file={args.ext4},format=raw,if=none,id=hd1",
        "-device", "virtio-blk-device,drive=hd1",
        "-drive", f"file={args.nevfs},format=raw,if=none,id=hd2",
        "-device", "virtio-blk-device,drive=hd2",
    ]
    output = bytearray()
    with prepared_qemu_command(command, args.kernel) as prepared:
        process = subprocess.Popen(
            prepared, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, bufsize=0,
        )
        deadline = time.monotonic() + 20
        try:
            while time.monotonic() < deadline:
                ready, _, _ = select.select([process.stdout], [], [], 0.5)
                if not ready:
                    if process.poll() is not None:
                        break
                    continue
                data = os.read(process.stdout.fileno(), 4096)
                if not data:
                    break
                output.extend(data)
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
                if marker in output:
                    return 0
        finally:
            process.kill()
            process.wait()
    print("b2_recovery_test: fail-closed marker not observed", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
