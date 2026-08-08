#!/usr/bin/env python3
"""Boot a fault-injection kernel and verify recoverable boundary accesses."""

import os
import select
import subprocess
import sys
import time


MARKER = b"FAULT_ACCESS_TEST: PASS"


def main() -> int:
    kernel = sys.argv[1] if len(sys.argv) > 1 else "build-meson/neva-fault-access.elf"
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
            if MARKER in output:
                return 0
    finally:
        process.kill()
        process.wait()

    print("FAULT_ACCESS_TEST: marker not observed", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
