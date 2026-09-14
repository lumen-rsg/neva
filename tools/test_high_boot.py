#!/usr/bin/env python3
"""Exercise the high-address Image, empty TTBR0, SMP and mapped PMM in QEMU."""
import argparse
import os
from pathlib import Path
import re
import selectors
import struct
import subprocess
import time


def run(image, output, cpus, el2, ram='128M', relocated=False, negative=False, repeat=False):
    name = f'smp{cpus}-el{2 if el2 else 1}-{ram}'
    if repeat:
        name += '-repeat'
    if relocated:
        name += '-relocated'
    if negative:
        name += '-identity-negative'
    output.mkdir(parents=True, exist_ok=True)
    command = ['qemu-system-aarch64', '-M',
               'virt,gic-version=3,virtualization=' + ('on' if el2 else 'off'),
               '-cpu', 'cortex-a72', '-m', ram, '-smp', str(cpus),
               '-display', 'none', '-serial', 'stdio', '-monitor', 'none']
    if relocated:
        dtb = output / (name + '.dtb')
        subprocess.run(command + ['-machine', f'dumpdtb={dtb}'], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
        # A valid UART compatible need not use the legacy parser's node name.
        # Keep the length/DTB structure unchanged and exercise the board binding
        # with an unpopulated DtbInfo.uart_base hint (as on RK3588 serial2).
        blob = dtb.read_bytes()
        assert b'pl011@' in blob, 'missing UART rename regression site'
        dtb.write_bytes(blob.replace(b'pl011@', b'serio@'))
        stub = output / (name + '.bin')
        # Physical entry supplies x0=DTB and branches to a different Image PA.
        stub.write_bytes(struct.pack('<IIIIQQ', 0x58000080, 0x580000a1, 0xd61f0020, 0,
                                     0x46000000, 0x42000000))
        for file, address in [(image, 0x42000000), (dtb, 0x46000000), (stub, 0x41000000)]:
            command += ['-device', f'loader,file={file},addr={address:#x},force-raw=on']
        command += ['-device', 'loader,addr=0x41000000,cpu-num=0']
    else:
        command += ['-kernel', str(image)]
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
    selector = selectors.DefaultSelector()
    selector.register(process.stdout, selectors.EVENT_READ)
    transcript = bytearray()
    phase = 0
    deadline = time.monotonic() + 40
    try:
        while time.monotonic() < deadline:
            if selector.select(0.1):
                chunk = os.read(process.stdout.fileno(), 8192)
                if not chunk:
                    break
                transcript.extend(chunk)
            if len(transcript) > 65536:
                raise RuntimeError('unbounded output')
            if re.search(rb'NEVA_HIGH_FAIL:[^\n]*\n', transcript) or re.search(rb'FAR=0x[0-9a-f]+\r\n', transcript):
                break
            if phase == 0 and b'NEVA_HIGH_READY:' in transcript:
                process.stdin.write(b'm')
                process.stdin.flush()
                phase = 1
            if phase == 1 and b'NEVA_HIGH_RAM_OK' in transcript:
                process.stdin.write(b'Zh')
                process.stdin.flush()
                phase = 2
            if phase == 2 and b'ZNEVA_HIGH_READY:' in transcript:
                break
    finally:
        process.terminate()
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        selector.close()
        (output / (name + '.log')).write_bytes(transcript)
    if negative:
        assert b'NEVA_HIGH_FAIL: high/low permissions' in transcript, name
        assert b'NEVA_HIGH_READY' not in transcript, name
    else:
        required = [b'NEVA_HIGH_ACTIVE', b'NEVA_HIGH_IMMUTABLE_OK', b'NEVA_HIGH_COLLISION_OK',
                    b'NEVA_HIGH_SGI_OK', b'NEVA_HIGH_RAM_OK', b'Image_VA=0xffff800000000000',
                    f'online_CPUs=0x{cpus:016x}'.encode(),
                    f'entry_EL=0x{2 if el2 else 1:016x}'.encode()]
        assert phase == 2 and all(marker in transcript for marker in required), name
        assert b'FAIL' not in transcript and b'EXCEPTION' not in transcript, name
        ticks = re.findall(rb'timer_IRQs=0x([0-9a-f]{16})', transcript)
        assert len(ticks) == cpus and all(int(n, 16) > 0 for n in ticks), name
        for label in [b'SP', b'VBAR']:
            values = re.findall(label + rb'=0x([0-9a-f]+)', transcript)
            assert len(values) == cpus and all(int(n, 16) >= 0xffff800000000000 for n in values), name
        roots = re.findall(rb'TTBR1_PA=0x([0-9a-f]+)', transcript)
        assert len(roots) == cpus and len(set(roots)) == 1, name
        faults = re.findall(rb'protection_faults=0x([0-9a-f]+)', transcript)
        assert len(faults) == cpus and all(int(n, 16) >= 12 for n in faults), name
        free = int(re.search(rb'PMM_free_pages=0x([0-9a-f]+)', transcript)[1], 16)
        allocated = int(re.search(rb'allocated_pages=0x([0-9a-f]+)', transcript)[1], 16)
        assert free == allocated and free > 0, name
        if relocated:
            assert b'Image_PA=0x0000000042000000' in transcript, name
        if ram == '4G':
            highest = int(re.search(rb'highest_allocated_end=0x([0-9a-f]+)', transcript)[1], 16)
            assert highest > 0x100000000, name
    print(name + ': PASS', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    image, output = args.image.resolve(), args.output.resolve()
    for cpus, el2 in [(1, False), (4, True), (8, True), (8, False)]:
        run(image, output, cpus, el2)
    run(image, output, 8, True, repeat=True)
    run(image, output, 8, True, relocated=True)
    run(image, output, 8, True, ram='4G')
    # Mutation control: leave the identity TTBR0 installed. Protection probes
    # must reject this otherwise functioning high mapping.
    data = image.read_bytes()
    opcode = struct.pack('<III', 0xd518c006, 0xd5033fdf, 0xd5182001)
    # vbar=x6; isb; ttbr0=x1 uniquely identifies high_boot_enter.
    assert data.count(opcode) == 1, 'ambiguous TTBR0 mutation site'
    mutated = output / 'identity-negative-Image'
    mutated.write_bytes(data.replace(opcode, opcode[:8] + struct.pack('<I', 0xd503201f)))
    run(mutated, output, 1, True, negative=True)


if __name__ == '__main__':
    main()
