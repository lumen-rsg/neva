#!/usr/bin/env python3
"""Exercise diagnostic entry, relocation, MMU protections, GIC/timer and UART in QEMU."""
import argparse
import os
import re
from pathlib import Path
import selectors
import subprocess
import time


def run(image: Path, output: Path, virtualization: bool, relocated: bool = False, high_ram: bool = False, smp: int = 1):
    name = "high-ram" if high_ram else ("relocated" if relocated else ("el2" if virtualization else "el1"))
    if smp > 1: name = f"smp{smp}-" + name
    command = ["qemu-system-aarch64", "-M",
               "virt,gic-version=3,virtualization=" + ("on" if virtualization else "off"),
               "-cpu", "cortex-a72", "-m", "4G" if high_ram else "128M", "-smp", str(smp),
               "-display", "none", "-serial", "stdio", "-monitor", "none"]
    if relocated:
        command += ["-device", f"loader,file={image},addr=0x42000000,force-raw=on",
                    "-device", "loader,addr=0x42000000,cpu-num=0"]
    else:
        command += ["-kernel", str(image)]
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    transcript = bytearray()
    selector = selectors.DefaultSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    phase = 0
    ram_runs = 0
    deadline = time.monotonic() + 45
    try:
        while time.monotonic() < deadline:
            if selector.select(0.1):
                chunk = os.read(process.stdout.fileno(), 8192)
                if not chunk:
                    break
                transcript.extend(chunk)
            if len(transcript) > 65536:
                raise RuntimeError("unbounded diagnostic output")
            if phase == 0 and b"NEVA_DIAG_READY:" in transcript:
                process.stdin.write(b"Zt" if relocated else (b"s" if smp > 1 else b"m"))
                process.stdin.flush()
                phase = 1
            if phase == 1 and smp > 1 and transcript.count(b"NEVA_DIAG_SMP_TEST_OK") == 2:
                process.stdin.write(b"v")
                process.stdin.flush()
                phase = 4
            if phase == 4 and transcript.count(b"NEVA_DIAG_VM_TEST_OK") == 2:
                process.stdin.write(b"Zt")
                process.stdin.flush()
                phase = 3
            if phase == 1 and smp == 1 and not relocated and transcript.count(b"NEVA_DIAG_RAM_TEST_OK") > ram_runs:
                ram_runs += 1
                process.stdin.write(b"Zt" if ram_runs == (1 if high_ram else 2) else b"m")
                process.stdin.flush()
                if ram_runs == (1 if high_ram else 2): phase = 3
            if phase in (1, 3) and transcript.count(b"NEVA_DIAG_COUNTER_OK") == 2:
                process.stdin.write(b"e")
                process.stdin.flush()
                phase = 2
            if phase == 2 and re.search(rb"FAR=0x[0-9a-f]{16}\r\n", transcript):
                break
    finally:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        selector.close()
        output.mkdir(parents=True, exist_ok=True)
        (output / (name + ".log")).write_bytes(transcript)
    expected_entry = 2 if virtualization else 1
    required = [b"NEVA_DIAG_ENTRY: qemu-virt",
                f"entry_EL=0x{expected_entry:016x}".encode(),
                b"current_EL=0x0000000000000001", b"ZCNTFRQ=",
                b"NEVA_DIAG_MMU_ON", b"NEVA_DIAG_MMU_PROTECTION_OK",
                b"NEVA_DIAG_EXCEPTION", b"vector=0x0000000000000004",
                b"ESR=0x00000000f2003588"]
    required += [b"Image=0x0000000042000000", b"NEVA_DIAG_DTB_FAIL"] if relocated else [
        b"NEVA_DIAG_DTB_OK", b"NEVA_DIAG_DTB_AFTER_MMU_OK",
        b"NEVA_DIAG_PRODUCTION_PMM_READY", b"NEVA_DIAG_PMM_OWNERSHIP_OK",
        b"NEVA_DIAG_GIC_READY", b"NEVA_DIAG_TIMER_MASK_OK", b"NEVA_DIAG_TIMER_IRQ_OK"]
    if not relocated:
        required += [b"NEVA_DIAG_SMP_TEST_OK", b"NEVA_DIAG_SMP_SGI_OK",
                     b"NEVA_DIAG_VM_TEST_OK", b"VM_reused_ASIDs=0x00000000000000ff",
                     b"VM_retirement_reused_ASIDs=0x00000000000000ff",
                     f"SMP_online_CPUs=0x{smp:016x}".encode()]
        if smp == 1: required += [b"NEVA_DIAG_RAM_TEST_OK", b"NEVA_DIAG_RAM_EXHAUSTION_OK"]
    if high_ram:
        required += [b"RAM_bank_bytes=0x0000000100000000", b"RAM_verified_end=0x0000000140000000"]
    required += [b"NEVA_DIAG_MMU_IMMUTABLE_OK"]
    if any(marker not in transcript for marker in required) or phase != 2:
        raise RuntimeError(f"{name}: missing diagnostic marker; see {output / (name + '.log')}")
    if smp > 1 and transcript.count(b"NEVA_DIAG_SECONDARY_PROTECTION_OK") != smp - 1:
        raise RuntimeError(f"{name}: missing per-secondary protection checks")
    if transcript.count(b"NEVA_DIAG_EXCEPTION") != 1:
        raise RuntimeError(f"{name}: unexpected exception before BRK")
    print(f"{name}: PASS")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    run(args.image.resolve(), args.output, False)
    run(args.image.resolve(), args.output, True)
    run(args.image.resolve(), args.output, True, True)
    run(args.image.resolve(), args.output, True, high_ram=True)
    run(args.image.resolve(), args.output, True, smp=4)
    run(args.image.resolve(), args.output, True, smp=8)
    run(args.image.resolve(), args.output, False, smp=8)
