#!/usr/bin/env python3
"""Exercise the RAM-backed Silt session without QEMU storage devices."""
import argparse
import hashlib
import json
import select
import subprocess
import time
from pathlib import Path
from qemu_dtb import prepared_qemu_command


class Session:
    def __init__(self, read, write, log):
        self.read = read
        self.write = write
        self.log = log
        self.output = bytearray()

    def until(self, marker, timeout=90):
        current = bytearray()
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            chunk = self.read()
            if not chunk:
                continue
            current.extend(chunk)
            self.output.extend(chunk)
            self.log.write(chunk)
            self.log.flush()
            if b'PANIC_RECORD' in current or b'Synchronous Abort' in current:
                raise RuntimeError('kernel exception: ' + repr(current[-2000:]))
            if marker in current:
                return bytes(current)
        raise TimeoutError(f'waiting for {marker!r}: {current[-2000:]!r}')

    def command(self, command):
        self.write(command.encode() + b'\r')
        return self.until(b'silt$ ', 60).replace(b'\r', b'')


def test_session(session, cpus, storage="ram"):
    session.until(b'silt$ ', 120)
    for cpu in range(cpus):
        for prefix in ('MMU_HIGH_LAYOUT: cpu verified ', 'timer: cpu verified '):
            assert (prefix + str(cpu)).encode() in session.output
    assert ('SILT_' + storage.upper() + '_SERVICES_READY:').encode() in session.output
    assert b'SILT_SESSION_READY: sh startup complete' in session.output
    checks = [
        ('shell', 'echo SILT_SHELL_OK', b'\nSILT_SHELL_OK\n'),
        ('identity', '/bin/uname; /bin/cat /etc/os-release', b'NAME=Silt'),
        ('pipeline', "printf abcdef | /bin/wc -c", b'\n6\n'),
        ('coreutils-paths', '/bin/basename /one/two; /bin/dirname /one/two', b'\ntwo\n/one\n'),
        ('coreutils-environment', 'export BOARD_CHECK=ENV_OK; /bin/printenv BOARD_CHECK', b'\nENV_OK\n'),
        ('coreutils-echo', '/bin/echo COREUTILS_ECHO_OK', b'\nCOREUTILS_ECHO_OK\n'),
        ('coreutils-sigpipe', '/bin/yes Y | /bin/head -n 3 | /bin/wc -l', b'\n3\n'),
        ('working-directory', 'cd /bin; /bin/pwd; cd /', b'\n/bin\n'),
        ('condition-status', '/bin/false; echo false=$?; /bin/true; echo true=$?', b'\nfalse=1\ntrue=0\n'),
        ('file-redirection', 'echo RAM_WRITE_OK > /tmp/board-test; /bin/cat /tmp/board-test', b'\nRAM_WRITE_OK\n'),
        ('subshell', 'x=outer; (x=inner; echo $x); echo $x', b'\ninner\nouter\n'),
        ('coreutils-head-tail', "printf 'one\\ntwo\\nthree\\n' | /bin/head -n 2 | /bin/tail -n 1", b'\ntwo\n'),
        ('script-file', "printf '#!/bin/sh\\necho SHEBANG_OK\\n' > /tmp/board-test; /bin/sh /tmp/board-test", b'\nSHEBANG_OK\n'),
        ('shebang-exec', '/boot/check-shebang.sh "two words" ""; echo script=$?', b'\nscript=23\n'),
        ('dash-conformance', '/bin/sh /boot/d5-conformance.sh', b'\nD5_CONFORMANCE: 20 passed\n'),
        ('memory-report', '/bin/meminfo', b'Physical pages:'),
        ('background-wait', '(exit 7) & p=$!; wait $p; echo wait=$?', b'\nwait=7\n'),
        ('fork-stress', 'i=0; while [ $i -lt 20 ]; do ( /bin/true ) || break; i=$((i+1)); done; echo forks=$i', b'\nforks=20\n'),
    ]
    passed = []
    for name, command, expected in checks:
        result = session.command(command)
        if expected not in result:
            raise AssertionError(f'{name}: missing {expected!r} in {result!r}')
        passed.append(name)
        print(f'SILT_{storage.upper()}_TEST: PASS {name}', flush=True)
    return passed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('--smp', type=int, default=8)
    parser.add_argument('--el2', action='store_true')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    kernel = (args.build / 'neva.elf').resolve()
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=3' + (',virtualization=on' if args.el2 else ''),
               '-cpu', 'cortex-a72', '-smp', str(args.smp), '-m', '256M', '-nographic', '-kernel', str(kernel)]
    args.output.mkdir(parents=True, exist_ok=True)
    with prepared_qemu_command(command, kernel) as prepared, (args.output / 'uart.log').open('wb') as log:
        process = subprocess.Popen(prepared, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        def read():
            return process.stdout.read1(65536) if select.select([process.stdout], [], [], .1)[0] else b''
        def write(data):
            process.stdin.write(data)
            process.stdin.flush()
        try:
            passed = test_session(Session(read, write, log), args.smp)
        finally:
            process.terminate()
            process.wait(timeout=10)
    (args.output / 'result.json').write_text(json.dumps({
        'kernel_sha256': hashlib.sha256(kernel.read_bytes()).hexdigest(),
        'cpus': args.smp, 'el2': args.el2, 'storage_devices': 0, 'passed': passed,
    }, indent=2) + '\n')


if __name__ == '__main__':
    main()
