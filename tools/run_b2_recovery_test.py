#!/usr/bin/env python3
"""Boot the B2 negative-path kernel and require fail-closed recovery."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import select
import shutil
import tempfile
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
    parser.add_argument("--interactive", action="store_true")
    parser.add_argument("--smp", type=int, choices=(1, 4, 8), default=1)
    args = parser.parse_args()
    marker = args.marker.encode()
    media = tempfile.TemporaryDirectory(prefix="neva-b2-media-")
    for name in ('disk', 'ext4', 'nevfs'):
        destination = Path(media.name)/(name+'.img')
        shutil.copyfile(getattr(args, name), destination)
        setattr(args, name, destination)
    command = [
        "qemu-system-aarch64", "-M", "virt,gic-version=3",
        "-cpu", "cortex-a72", "-smp", str(args.smp), "-nographic",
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
            prepared, stdin=subprocess.PIPE if args.interactive else subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, bufsize=0,
        )
        deadline = time.monotonic() + 20
        stage = 0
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
                    if not args.interactive or stage == 2:
                        return 0
                    if stage == 0:
                        process.stdin.write(b'status\n')
                        marker = b'NSH_RESCUE_STATUS: console available; initd unavailable'
                    else:
                        process.stdin.write(b'echo D5_RESCUE_ALIVE\n')
                        marker = b'\nD5_RESCUE_ALIVE\n'
                    process.stdin.flush()
                    output.clear()
                    stage += 1
        finally:
            process.kill()
            process.wait()
            media.cleanup()
    print("b2_recovery_test: fail-closed marker not observed", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
