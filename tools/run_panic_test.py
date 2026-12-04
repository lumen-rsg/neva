#!/usr/bin/env python3
"""Boot the panic-injection kernel and validate its structured crash record."""

import os
import re
import select
import subprocess
import sys
import time


REQUIRED = (
    b"PANIC_RECORD version=1",
    b"cpu=0 reason=kernel-sync-fault",
    b"PANIC_CONTEXT registers=31 backtrace=",
    b"PANIC_BT index=0 text_offset=0x",
    b"PANIC_RECORD complete=1\n",
)


def main() -> int:
    kernel = sys.argv[1] if len(sys.argv) > 1 else "build-meson/neva-panic.elf"
    process = subprocess.Popen(
        [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=3",
            "-cpu", "cortex-a72",
            "-smp", "1",
            "-nographic",
            "-kernel", kernel,
        ],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        bufsize=0,
    )
    output = bytearray()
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
            if REQUIRED[-1] in output:
                break
    finally:
        process.kill()
        process.wait()

    missing = [marker.decode() for marker in REQUIRED if marker not in output]
    if missing:
        print("panic_test: missing markers: " + ", ".join(missing), file=sys.stderr)
        return 1
    if re.search(rb"\b(?:ELR|FAR|PC|LR|SP)=0x[0-9a-fA-F]+", output):
        print("panic_test: absolute crash address disclosed", file=sys.stderr)
        return 1
    print("panic_test: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
