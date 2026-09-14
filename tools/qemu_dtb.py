#!/usr/bin/env python3
"""Provide QEMU's generated DTB to a raw Neva kernel launch."""

from __future__ import annotations

from contextlib import contextmanager
from pathlib import Path
import subprocess
import tempfile
from typing import Iterator, Sequence


def _kernel_end(kernel: Path) -> int:
    output = subprocess.check_output(
        ["readelf", "-sW", str(kernel)], text=True,
    )
    symbols = {}
    for line in output.splitlines():
        fields = line.split()
        if fields and fields[-1] in ("__end", "__end_phys"):
            symbols[fields[-1]] = int(fields[1], 16)
    if symbols:
        return symbols.get("__end_phys", symbols.get("__end"))
    raise RuntimeError(f"__end is missing from {kernel}")


def _with_dump_path(command: Sequence[str], dtb_path: Path) -> list[str]:
    generated = list(command)
    for option in ("-M", "-machine"):
        if option not in generated:
            continue
        index = generated.index(option) + 1
        generated[index] += f",dumpdtb={dtb_path}"
        return generated
    raise RuntimeError("QEMU command has no machine option")


@contextmanager
def prepared_qemu_command(command: Sequence[str], kernel: str | Path) -> Iterator[list[str]]:
    """Generate the exact machine DTB and load it after Neva's image.

    QEMU's raw ``-kernel`` path does not populate x0 according to the arm64 boot
    protocol. A standards-compliant bootloader still passes the DTB in x0; this
    helper supplies equivalent data for Neva's direct-QEMU test harness.
    """

    kernel_path = Path(kernel).resolve()
    with tempfile.TemporaryDirectory(prefix="neva-qemu-dtb-") as temporary:
        dtb_path = Path(temporary) / "machine.dtb"
        generated = _with_dump_path(command, dtb_path)
        subprocess.run(
            generated,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            check=True,
            timeout=15,
        )

        load_address = (_kernel_end(kernel_path) + 0xFFFF) & ~0xFFFF
        if dtb_path.stat().st_size > 2 * 1024 * 1024:
            raise RuntimeError("generated DTB exceeds Neva's parser limit")

        prepared = list(command)
        prepared.extend([
            "-device",
            f"loader,file={dtb_path},addr={load_address:#x},force-raw=on",
        ])
        yield prepared
