#!/usr/bin/env python3
"""Configure Neva's platform and boot profile with a small terminal menu."""
from __future__ import annotations

import argparse
import curses
import json
from pathlib import Path
import subprocess
import sys

PLATFORMS = ("qemu-virt", "orangepi-5-ultra")
PROFILES = ("auto", "kernel", "diagnostic", "high", "kernel-probe", "usb-service", "silt-ram", "silt-sd")
LOG_LEVELS = ("0", "1", "2", "3")


def menu(screen, values):
    curses.curs_set(0)
    selected = 0
    choices = (PLATFORMS, PROFILES, LOG_LEVELS, ("false", "true"))
    labels = ("Platform", "Boot profile", "Kernel log threshold", "USB enumeration probe")
    while True:
        screen.erase()
        height, width = screen.getmaxyx()
        lines = [
            "Neva target configuration",
            "Up/Down: select   Left/Right/Space: change   Enter: configure   Q: cancel",
            "",
            *(f"{labels[i]}: {values[i]}" for i in range(len(choices))),
            "",
            "auto: QEMU = full kernel; Orange Pi 5 Ultra = UART diagnostic",
            "diagnostic: eight CPUs, MMU/GIC, PMM, ASID/TLB checks.",
            "kernel-probe: production kernel scheduler/RAM/UART; no EL0 services.",
            "USB probe: Orange Pi kernel-probe only; polled EL1 USB2 descriptors.",
            "usb-service: RAM-only EL0 USB capability and restart qualification.",
            "silt-ram: diskless EL0 Silt; requires --silt-rootfs image path.",
            "silt-sd: Orange Pi SD-backed Silt; SPI U-Boot required.",
            "high: TTBR1 kernel, empty TTBR0, mapped RAM/MMIO; no EL0 yet.",
        ]
        for row, line in enumerate(lines[:max(0, height - 1)]):
            screen.addnstr(row, 0, line, max(0, width - 1),
                           curses.A_REVERSE if row == selected + 3 else 0)
        screen.refresh()
        key = screen.getch()
        if key in (ord("q"), ord("Q"), 27):
            return False
        if key in (10, 13, curses.KEY_ENTER):
            return True
        if key in (curses.KEY_UP, curses.KEY_DOWN):
            selected = (selected + (1 if key == curses.KEY_DOWN else -1)) % len(choices)
        if key in (curses.KEY_LEFT, curses.KEY_RIGHT, ord(" ")):
            options = choices[selected]
            step = -1 if key == curses.KEY_LEFT else 1
            values[selected] = options[(options.index(values[selected]) + step) % len(options)]
            if values[0] == "orangepi-5-ultra" and values[1] == "kernel":
                values[1] = "diagnostic"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--platform", choices=PLATFORMS)
    parser.add_argument("--profile", choices=PROFILES)
    parser.add_argument("--log-level", choices=LOG_LEVELS)
    parser.add_argument("--silt-rootfs", type=Path)
    parser.add_argument("--usb-probe", action=argparse.BooleanOptionalAction, default=None)
    parser.add_argument("--non-interactive", action="store_true")
    args = parser.parse_args()
    saved = {}
    if args.build_dir:
        options_file = args.build_dir / "meson-info" / "intro-buildoptions.json"
        if options_file.exists():
            saved = {item["name"]: str(item["value"])
                     for item in json.loads(options_file.read_text())}
    values = [args.platform or saved.get("platform", "qemu-virt"),
              args.profile or saved.get("boot_profile", "auto"),
              args.log_level or saved.get("kernel_log_level", "1"),
              str(args.usb_probe).lower() if args.usb_probe is not None
              else saved.get("usb_probe", "false").lower()]
    if not args.non_interactive:
        if not sys.stdin.isatty() or not sys.stdout.isatty():
            parser.error("interactive menu needs a terminal; use --non-interactive")
        if not curses.wrapper(menu, values):
            return 0
    if values[0] == "orangepi-5-ultra" and values[1] == "kernel":
        parser.error("RK3588 supports auto/diagnostic/high/kernel-probe/silt-ram at this bring-up stage")
    default_dir = "build-rk3588" if values[0] == "orangepi-5-ultra" else (
        "build-qemu-diagnostic" if values[1] == "diagnostic" else "build-meson")
    if values[1] == "high":
        default_dir = "build-rk3588-high" if values[0] == "orangepi-5-ultra" else "build-qemu-high"
    if values[1] == "kernel-probe":
        default_dir = "build-rk3588-kernel" if values[0] == "orangepi-5-ultra" else "build-qemu-kernel-probe"
    if values[3] == "true":
        if values[0] != "orangepi-5-ultra" or values[1] != "kernel-probe":
            parser.error("USB probe requires Orange Pi 5 Ultra and kernel-probe")
        default_dir = "build-rk3588-usb"
    if values[1] == "silt-ram":
        default_dir = "build-rk3588-silt" if values[0] == "orangepi-5-ultra" else "build-qemu-silt-ram"
    if values[1] == "usb-service":
        if values[0] != "orangepi-5-ultra":
            parser.error("usb-service requires Orange Pi 5 Ultra")
        default_dir = "build-rk3588-usb-service"
    if values[1] == "silt-sd":
        if values[0] != "orangepi-5-ultra":
            parser.error("silt-sd requires Orange Pi 5 Ultra")
        default_dir = "build-rk3588-sd"
    build_dir = (args.build_dir or Path(default_dir)).resolve()
    command = [sys.executable, str(Path(__file__).with_name("setup_meson.py")), str(build_dir),
               "--", "-Dplatform=" + values[0], "-Dboot_profile=" + values[1],
               "-Dkernel_log_level=" + values[2], "-Dusb_probe=" + values[3]]
    if values[1] == "silt-ram":
        rootfs = args.silt_rootfs or saved.get("silt_rootfs")
        if not rootfs:
            parser.error("silt-ram requires --silt-rootfs /path/to/silt-rootfs.img")
        command.append("-Dsilt_rootfs=" + str(Path(rootfs).resolve()))
    result = subprocess.call(command)
    if result == 0:
        print(f"Configured. Build with: meson compile -C {build_dir}")
    return result


if __name__ == "__main__":
    raise SystemExit(main())
