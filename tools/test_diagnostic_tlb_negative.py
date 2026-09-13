#!/usr/bin/env python3
"""Prove the SMP VM probe rejects local-only substitutes for broadcast TLBI."""
import argparse
from pathlib import Path
import os
import selectors
import struct
import subprocess
import time


def run(image: Path, output: Path, name: str, opcode: int) -> None:
    data = bytearray(image.read_bytes())
    matches = []
    for offset in range(64, len(data) - 3, 4):
        word = struct.unpack_from('<I', data, offset)[0]
        if word & ~31 == opcode & ~31:
            matches.append(offset)
            # CRm=3 -> CRm=7: same operation, local PE rather than IS broadcast.
            struct.pack_into('<I', data, offset, word | 0x400)
    if len(matches) != 1:
        raise RuntimeError(f'{name}: expected exactly one broadcast instruction, got {matches}')
    candidate = output / (name + '-local-only.Image')
    candidate.write_bytes(data)
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=3,virtualization=on',
               '-cpu', 'cortex-a72', '-m', '128M', '-smp', '4', '-display', 'none',
               '-serial', 'stdio', '-monitor', 'none', '-kernel', str(candidate)]
    process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    transcript = bytearray()
    selector = selectors.DefaultSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    deadline = time.monotonic() + 12
    try:
        while time.monotonic() < deadline:
            if selector.select(0.1):
                chunk = os.read(process.stdout.fileno(), 8192)
                if not chunk:
                    break
                transcript.extend(chunk)
            if len(transcript) > 65536:
                raise RuntimeError('unbounded negative-control output')
            if b'NEVA_DIAG_SMP_FAIL' in transcript or b'NEVA_DIAG_VM_TEST_OK' in transcript:
                break
    finally:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        selector.close()
        (output / (name + '-local-only.log')).write_bytes(transcript)
    if (b'NEVA_DIAG_VM_TEST_BEGIN' not in transcript or b'NEVA_DIAG_SMP_FAIL' not in transcript
            or b'NEVA_DIAG_VM_TEST_OK' in transcript or b'NEVA_DIAG_EXCEPTION' in transcript):
        raise RuntimeError(f'{name}: probe did not reject local-only TLBI; see {output}')
    print(f'{name}: PASS (local-only negative control rejected)')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for name, opcode in [('vae1is', 0xD5088320), ('aside1is', 0xD5088340),
                         ('vaae1is', 0xD5088360), ('vmalle1is', 0xD508831F)]:
        run(args.image.resolve(), args.output, name, opcode)
