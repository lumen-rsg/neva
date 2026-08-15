#!/usr/bin/env python3
"""Run the Item B7 EL0 GPU/input/network consumer gate."""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import select
import shutil
import socket
import subprocess
import tempfile
import time

from qemu_dtb import prepared_qemu_command


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--disk", required=True)
    parser.add_argument("--ext4", required=True)
    parser.add_argument("--nevfs", required=True)
    parser.add_argument("--smp", type=int, default=4)
    args = parser.parse_args()
    kernel = Path(args.kernel).resolve()
    with tempfile.TemporaryDirectory(prefix="neva-b7-") as temporary:
        media = Path(temporary)
        copies: dict[str, Path] = {}
        for name in ("disk", "ext4", "nevfs"):
            source = Path(getattr(args, name)).resolve()
            copies[name] = media / source.name
            shutil.copy2(source, copies[name])
        copies["scratch"] = media / "scratch.img"
        with copies["scratch"].open("wb") as scratch:
            scratch.truncate(1024 * 1024)
        command = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=3",
            "-cpu", "cortex-a72",
            "-smp", str(args.smp),
            "-nographic",
            "-monitor", f"unix:{media / 'monitor.sock'},server=on,wait=off",
            "-kernel", str(kernel),
            # QEMU assigns transports in reverse option order. Keep the four
            # storage fixtures at indices 0..3 and B7 resources at 4..7.
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0",
            "-device", "virtio-gpu-device",
            "-device", "virtio-keyboard-device",
            "-device", "virtio-mouse-device",
            "-drive", f"file={copies['scratch']},format=raw,if=none,id=hd3",
            "-device", "virtio-blk-device,drive=hd3",
            "-drive", f"file={copies['disk']},format=raw,if=none,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-drive", f"file={copies['ext4']},format=raw,if=none,id=hd1",
            "-device", "virtio-blk-device,drive=hd1",
            "-drive", f"file={copies['nevfs']},format=raw,if=none,id=hd2",
            "-device", "virtio-blk-device,drive=hd2",
        ]
        with prepared_qemu_command(command, kernel) as prepared:
            process = subprocess.Popen(
                prepared, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
            )
            output = bytearray()
            injected_input = False
            deadline = time.monotonic() + 90
            required = [
                b"B7_KERNEL_DEVICE_CUTOVER: delegated resources PASS",
                b"B7_EL0_NET_DRIVER: ready PASS",
                b"B7_NET_RING_CORRUPTION: fail-closed PASS",
                b"B7_NET_PACKET_RING: bounded shared transport PASS",
                b"B7_EL0_GPU_INPUT: delegated resources PASS",
                b"B7_DRIVER_RESTART: reset/ring/consumer PASS",
                b"B7_NETWORK_WORKLOAD_TICKS:",
                b"C8_GUI_TERMINAL: rendered PTY PASS",
            ]
            compositor_workload = b"B7_COMPOSITOR_WORKLOAD_TICKS:"
            input_workload = b"B7_INPUT_WORKLOAD_TICKS:"
            try:
                while time.monotonic() < deadline:
                    ready, _, _ = select.select([process.stdout], [], [], 0.1)
                    if ready:
                        chunk = process.stdout.read1(4096)
                        if not chunk:
                            break
                        output.extend(chunk)
                    if (b"B7_DRIVER_RESTART: reset/ring/consumer PASS"
                            in output and compositor_workload in output
                            and not injected_input):
                        try:
                            with socket.socket(socket.AF_UNIX) as monitor:
                                monitor.settimeout(1)
                                monitor.connect(str(media / "monitor.sock"))
                                monitor.sendall(b"sendkey a\n")
                            injected_input = True
                        except (FileNotFoundError, ConnectionError, OSError):
                            pass
                    if all(marker in output for marker in required) \
                            and re.search(compositor_workload
                                          + rb" [0-9]+ PASS", output) \
                            and re.search(input_workload
                                          + rb" [0-9]+ PASS", output):
                        for line in output.splitlines():
                            if (b"B7_NETWORK_WORKLOAD_TICKS:" in line
                                    or b"B7_COMPOSITOR_WORKLOAD_TICKS:" in line
                                    or b"B7_INPUT_WORKLOAD_TICKS:" in line):
                                print(line.decode("utf-8", errors="replace"))
                        print("B7_DEVICE_TEST: GPU/input/network workload PASS")
                        return 0
                    if (b"compositord: headless ready" in output
                            and b"B7_EL0_GPU_INPUT:" not in output):
                        break
                    if process.poll() is not None:
                        break
            finally:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            print(output.decode("utf-8", errors="replace"))
            missing = [marker.decode() for marker in required
                       + [compositor_workload, input_workload]
                       if marker not in output]
            print("B7_DEVICE_TEST: missing " + ", ".join(missing))
            return 1


if __name__ == "__main__":
    raise SystemExit(main())
