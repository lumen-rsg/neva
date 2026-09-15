#!/usr/bin/env python3
"""Run the production-kernel UART/scheduler probe on fresh QEMU media."""
import argparse
from pathlib import Path
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--smp', type=int, default=8)
    parser.add_argument('--el2', action='store_true')
    parser.add_argument('--memory', default='128M')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--reset', action='store_true', help='verify PSCI reset exits QEMU with -no-reboot')
    args = parser.parse_args()
    sys.argv = ['test_runner', str(args.build), '--skip-build', f'--smp={args.smp}']
    if args.el2: sys.argv.append('--el2')
    import test_runner as runner
    original = runner.qemu_command
    runner.qemu_command = lambda media: original(media) + ['-m', args.memory] + (
        ['-no-reboot'] if args.reset else [])
    session = runner.QemuSession()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    try:
        session.start()
        assert session.read_until(b'KERNEL_PROBE_READY:', timeout=90), session.output[-4000:]
        for cpu in range(args.smp):
            assert f'MMU_HIGH_LAYOUT: cpu verified {cpu}'.encode() in session.output
            assert f'timer: cpu verified {cpu}'.encode() in session.output
        assert f'KERNEL_PROBE: execution CPU mask={(1 << args.smp)-1}'.encode() in session.output
        assert b'KERNEL_PROBE: workers completed=16' in session.output
        session.send('h')
        assert session.read_until(b'KERNEL_PROBE_ALIVE', timeout=10)
        assert b'PANIC_RECORD' not in session.output
        if args.reset:
            assert b'KERNEL_PROBE_RESET_READY' in session.output
            session.send('r')
            assert session.read_until(b'KERNEL_PROBE_RESETTING', timeout=10)
            assert session.proc.wait(timeout=10) == 0
        print(f'KERNEL_PROBE_TEST: PASS CPUs={args.smp} EL2={args.el2} RAM={args.memory}')
        if args.reset: print('KERNEL_PROBE_RESET_TEST: PASS')
    finally:
        args.output.write_bytes(session.output)
        session.kill()


if __name__ == '__main__': main()
