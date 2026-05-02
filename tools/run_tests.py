#!/usr/bin/env python3
"""Quick QEMU test runner for Neva OS."""

import subprocess, time, os, sys, select

os.chdir(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

proc = subprocess.Popen(
    ['qemu-system-aarch64', '-M', 'virt,gic-version=3', '-cpu', 'cortex-a72',
     '-nographic', '-kernel', 'build/neva.elf',
     '-drive', 'file=build/disk.img,format=raw,if=none,id=hd0',
     '-device', 'virtio-blk-device,drive=hd0',
     '-drive', 'file=build/ext4.img,format=raw,if=none,id=hd1',
     '-device', 'virtio-blk-device,drive=hd1'],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    bufsize=0,
)

all_output = b''

def drain(timeout=0.1):
    """Read all available bytes with a short timeout."""
    global all_output
    buf = b''
    deadline = time.time() + timeout
    while time.time() < deadline:
        remaining = deadline - time.time()
        if remaining <= 0:
            break
        ready, _, _ = select.select([proc.stdout], [], [], remaining)
        if ready:
            data = os.read(proc.stdout.fileno(), 4096)
            if data:
                buf += data
                all_output += data
            else:
                break
        else:
            break
    if buf:
        sys.stdout.buffer.write(buf)
        sys.stdout.buffer.flush()
    return buf

def read_until(marker, timeout=20):
    """Read until marker appears in all_output."""
    global all_output
    start = time.time()
    while time.time() - start < timeout:
        remaining = timeout - (time.time() - start)
        if remaining <= 0:
            break
        ready, _, _ = select.select([proc.stdout], [], [], min(remaining, 0.5))
        if ready:
            data = os.read(proc.stdout.fileno(), 4096)
            if data:
                all_output += data
                sys.stdout.buffer.write(data)
                sys.stdout.buffer.flush()
                if marker in all_output:
                    return True
            else:
                break
        if marker in all_output:
            return True
    return False

def send(cmd):
    proc.stdin.write((cmd + '\n').encode())
    proc.stdin.flush()

# Wait for shell prompt
print("--- Waiting for boot ---", flush=True)
if not read_until(b'neva> ', 30):
    print("BOOT FAILED!")
    proc.kill()
    sys.exit(1)

print("\n--- Running tests ---", flush=True)

# (command, expected, wait_seconds)
tests = [
    ('help',                      b'Commands:',           2),
    ('cat hello.txt',             b'Hello from Neva!',    2),
    ('cat test.txt',              b'Hello from',          2),
    ('run sysinfo',               b'Hello from sysinfo',  4),
    ('run echo hello world',      b'hello world',         4),
    ('ps',                        b'PID',                 3),
    ('meminfo',                   b'Heap:',               3),
    ('run test',                  b'0 failed',            10),
    ('cp hello.txt COPY.TXT',     b'bytes copied',        6),
    ('cat COPY.TXT',              b'Hello from Neva!',    3),
    ('rm COPY.TXT',               b'deleted',             6),
    ('run test_signal',           b'SIGNAL_TEST: PASS',   5),
    ('run test_sigsegv',          b'SIGSEGV_TEST: PASS',  5),
    ('run test_sigkill',          b'SIGKILL_TEST: PASS',  4),
    ('run test_sleep',            b'SLEEP_TEST: PASS',    5),
    ('run test_fault',            b'About to fault',      4),
    ('run test_isolation',        b'ISOLATION_TEST: PASS', 6),
    ('run test_fork',             b'FORK_TEST: PASS',     8),
    ('run test_exec',             b'EXEC_TEST',           8),
]

passed = 0
failed = 0
for cmd, expected, wait_secs in tests:
    print(f"\n>>> {cmd}", flush=True)
    send(cmd)
    # Wait for expected output to appear
    found = False
    deadline = time.time() + wait_secs
    while time.time() < deadline:
        drain(0.3)
        if expected in all_output:
            found = True
            break
    # Drain any remaining output
    drain(0.5)

    tag = 'PASS' if found else 'FAIL'
    print(f"[{tag}] {cmd}", flush=True)
    if found:
        passed += 1
    else:
        failed += 1
        print(f"  missing: '{expected.decode()}'", flush=True)

send('exit')
time.sleep(1)
proc.kill()

print(f"\n{'='*50}")
print(f"RESULTS: {passed} passed, {failed} failed")
print(f"{'='*50}")
sys.exit(1 if failed else 0)
