#!/usr/bin/env python3
"""Launch a Meson-built Neva kernel and its filesystem images in QEMU."""

from __future__ import annotations

import argparse
import subprocess

from qemu_dtb import prepared_qemu_command


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--disk", required=True)
    parser.add_argument("--ext4", required=True)
    parser.add_argument("--nevfs", required=True)
    parser.add_argument("--scratch")
    parser.add_argument("--smp", type=int, default=4)
    parser.add_argument("--gui", action="store_true")
    parser.add_argument("--debug", action="store_true")
    args = parser.parse_args()

    command = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=3",
        "-cpu", "cortex-a72",
        "-smp", str(args.smp),
        "-kernel", args.kernel,
    ]
    if args.scratch:
        # QEMU assigns virtio-mmio transports in reverse command-line order.
        # Keep the optional service-owned disk after the three boot fixtures in
        # transport order by placing it first on the command line.
        command.extend([
            "-drive", f"file={args.scratch},format=raw,if=none,id=hd3",
            "-device", "virtio-blk-device,drive=hd3",
        ])
    command.extend([
        "-drive", f"file={args.disk},format=raw,if=none,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-drive", f"file={args.ext4},format=raw,if=none,id=hd1",
        "-device", "virtio-blk-device,drive=hd1",
        "-drive", f"file={args.nevfs},format=raw,if=none,id=hd2",
        "-device", "virtio-blk-device,drive=hd2",
    ])
    if args.gui:
        command.extend([
            "-device", "virtio-gpu-device",
            "-device", "virtio-keyboard-device",
            "-device", "virtio-mouse-device",
            "-serial", "stdio",
        ])
    else:
        command.append("-nographic")
    if args.debug:
        command.extend(["-d", "int,cpu_reset"])
    command.extend([
        "-netdev", "user,id=net0",
        "-device", "virtio-net-device,netdev=net0",
    ])
    with prepared_qemu_command(command, args.kernel) as prepared:
        return subprocess.call(prepared)


if __name__ == "__main__":
    raise SystemExit(main())
