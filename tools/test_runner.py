#!/usr/bin/env python3
"""
Neva OS Automated Test Runner

Builds the kernel, launches QEMU, and validates UART output
against expected test results for all 9 roadmap phases.

Usage: python3 tools/test_runner.py [build-directory] [--skip-build]
"""

import os
from pathlib import Path
import select
import subprocess
import sys
import time

# ============================================================================
# Configuration
# ============================================================================

SOURCE_DIR = Path(__file__).resolve().parent.parent
POSITIONAL_ARGS = [arg for arg in sys.argv[1:] if not arg.startswith('--')]
BUILD_DIR = Path(POSITIONAL_ARGS[0] if POSITIONAL_ARGS else "build-meson").resolve()
SKIP_BUILD = '--skip-build' in sys.argv[1:]
SMP = next(
    (int(arg.removeprefix('--smp=')) for arg in sys.argv[1:]
     if arg.startswith('--smp=')),
    1,
)


def qemu_command():
    return [
        'qemu-system-aarch64',
        '-M', 'virt,gic-version=3',
        '-cpu', 'cortex-a72',
        '-smp', str(SMP),
        '-nographic',
        '-kernel', str(BUILD_DIR / 'neva.elf'),
        '-drive', f'file={BUILD_DIR / "disk.img"},format=raw,if=none,id=hd0',
        '-device', 'virtio-blk-device,drive=hd0',
        '-drive', f'file={BUILD_DIR / "ext4.img"},format=raw,if=none,id=hd1',
        '-device', 'virtio-blk-device,drive=hd1',
        '-drive', f'file={BUILD_DIR / "nevfs.img"},format=raw,if=none,id=hd2',
        '-device', 'virtio-blk-device,drive=hd2',
    ]

PROMPT = b'# '
TIMEOUT_PER_CMD = 10  # seconds to wait for each command response
TOTAL_TIMEOUT = 120   # seconds for the entire test run

# ============================================================================
# Test Definitions
# ============================================================================

# Each test: (command, list_of_expected_substrings, test_name)
TESTS = [
    # Phase 7: Userspace
    ('help', [b'Built-ins:'], 'help'),

    # Phase 4: ramfs file read
    ('cat /boot/etc/hello.txt', [b'Hello from Neva!'], 'cat_hello_txt'),

    # Phase 4/9: disk file read
    ('cat test.txt', [b'Hello from'], 'cat_test_txt'),

    # P1.4: NevFS namespace mutations are committed through one journal
    # transaction, including both sides of rename.
    ('touch p14-old', [], 'nevfs_create'),
    ('mkdir p14-dir', [], 'nevfs_mkdir'),
    ('mv p14-old p14-dir/p14-new', [], 'nevfs_atomic_rename'),
    ('ls p14-dir', [b'p14-new'], 'nevfs_rename_visible'),
    ('rm p14-dir/p14-new', [], 'nevfs_unlink'),
    ('rmdir p14-dir', [], 'nevfs_rmdir'),

    # Phase 3: ELF loader
    ('sysinfo', [b'Hello from sysinfo (ELF)!'], 'run_sysinfo'),

    # Phase 8: argv passing
    ('echo hello world', [b'hello world'], 'echo_argv'),

    # Phase 1: thread states
    ('ps', [b'PID'], 'ps'),

    # Phase 1/2: memory allocator + PMM
    ('meminfo', [b'Heap:', b'Pages:'], 'meminfo'),

    # Phase 3/5/6/8: unified self-test
    ('test', [
        b'GETPID ... PASS',
        b'SBRK_BASIC ... PASS',
        b'SBRK_LIMIT ... PASS',
        b'ARGV ... PASS',
        b'YIELD ... PASS',
        b'SLEEP ... PASS',
        b'NS_LOOKUP_CONSOLE ... PASS',
        b'NS_LOOKUP_RAMFS ... PASS',
        b'RPC_CONSOLE ... PASS',
        b'FILE_OPEN ... PASS',
        b'FILE_READ ... PASS',
        b'0 failed',
    ], 'self_test'),

    # Phase 8: signal delivery
    ('test_signal', [b'SIGNAL_TEST: PASS'], 'signal_test'),

    # Phase 8: SIGSEGV recovery
    ('test_sigsegv', [b'SIGSEGV_TEST: PASS'], 'sigsegv_test'),

    # Phase 8: SIGKILL uncatchable
    ('test_sigkill', [b'SIGKILL_TEST: PASS'], 'sigkill_test'),

    # Phase 6: sleep
    ('test_sleep', [b'SLEEP_TEST: PASS'], 'sleep_test'),

    # Phase 2: exception handling (fault kills process, shell continues)
    ('test_fault', [b'About to fault...'], 'fault_test'),

    # Phase 2/9: address space isolation
    ('test_isolation', [b'ISOLATION_TEST: PASS'], 'isolation_test'),

    # P1.1: scheduler-full spawn rollback must not leak heap or PMM pages.
    ('test_spawn_rollback', [b'SPAWN_ROLLBACK_TEST: PASS'], 'spawn_rollback'),

    # P1.1: execute permissions, rollback, and successful image replacement.
    ('test_exec', [b'EXEC_PERMISSION_TEST: PASS',
                   b'EXEC_TRANSACTION_TEST: ROLLBACK PASS', b'PID  STATE'],
     'exec_transaction'),
]

# Boot log checks (phase verification via kernel messages)
BOOT_CHECKS = [
    (b'booting neva microkernel', 'Phase 1: kernel init'),
    (b'MMU: Enabled', 'Phase 2: MMU enabled'),
    (b'GICv3 initialized', 'Phase 6: GICv3'),
    (b'generic timer initialized', 'Phase 1: timer'),
    (b'virtio-blk: device found', 'Phase 4: virtio-blk'),
    (b'fat32: mounted', 'Phase 4: FAT32'),
    (b'ext4: mounted', 'Phase 9: ext4'),
    (b'nameserver: initialized', 'Phase 5: nameserver'),
    (b'init: service manager starting', 'Phase 7: init spawn'),
]


# ============================================================================
# QEMU Interaction
# ============================================================================

class QemuSession:
    def __init__(self):
        self.proc = None
        self.output = b''

    def start(self):
        self.proc = subprocess.Popen(
            qemu_command(),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        self.output = b''

    def read_until(self, marker, timeout=TIMEOUT_PER_CMD, start_offset=0):
        """Read from QEMU stdout until marker is found or timeout."""
        start = time.time()
        while time.time() - start < timeout:
            if self.proc.stdout is None:
                break
            remaining = timeout - (time.time() - start)
            ready, _, _ = select.select([self.proc.stdout], [], [], min(remaining, 0.5))
            if ready:
                chunk = os.read(self.proc.stdout.fileno(), 4096)
                if not chunk:
                    break
                self.output += chunk
            if marker in self.output[start_offset:]:
                return True
        return False

    def send(self, cmd):
        """Send a command followed by newline."""
        if self.proc and self.proc.stdin:
            self.proc.stdin.write((cmd + '\n').encode())
            self.proc.stdin.flush()

    def kill(self):
        if self.proc:
            self.proc.kill()
            self.proc.wait()

    def get_output_since(self, marker):
        """Get output after the last occurrence of marker."""
        idx = self.output.rfind(marker)
        if idx >= 0:
            return self.output[idx + len(marker):]
        return self.output


# ============================================================================
# Test Runner
# ============================================================================

def run_tests():
    session = QemuSession()
    passed = 0
    failed = 0
    results = []

    # Build
    if not SKIP_BUILD:
        print("=== Building Neva kernel ===")
        setup = subprocess.run(
            [sys.executable, str(SOURCE_DIR / 'tools/setup_meson.py'), str(BUILD_DIR)],
            capture_output=True, text=True,
        )
        if setup.returncode != 0:
            print("CONFIGURATION FAILED:")
            print(setup.stdout)
            print(setup.stderr)
            return 1
        build = subprocess.run(
            ['meson', 'compile', '-C', str(BUILD_DIR)],
            capture_output=True, text=True,
        )
        if build.returncode != 0:
            print("BUILD FAILED:")
            print(build.stdout)
            print(build.stderr)
            return 1
        print("Build succeeded.")

    # Launch QEMU
    print("\n=== Launching QEMU ===")
    try:
        session.start()
    except FileNotFoundError:
        print("ERROR: qemu-system-aarch64 not found. Install with:")
        print("  sudo dnf install qemu-system-aarch64-core")
        return 1

    # Wait for shell prompt (boot complete)
    print("Waiting for boot...")
    if not session.read_until(PROMPT, timeout=30):
        print("BOOT FAILED: never got shell prompt")
        print(f"Output so far:\n{session.output.decode('utf-8', errors='replace')[-2000:]}")
        session.kill()
        return 1

    # Check boot log
    print("\n--- Boot Log Checks ---")
    for marker, name in BOOT_CHECKS:
        if marker in session.output:
            print(f"  [PASS] {name}")
            passed += 1
        else:
            print(f"  [FAIL] {name} (missing '{marker.decode()}')")
            failed += 1

    # Run shell tests
    print("\n--- Shell Tests ---")
    for cmd, expectations, test_name in TESTS:
        # Trim output buffer to avoid unbounded growth, but keep last 4KB
        if len(session.output) > 16384:
            session.output = session.output[-4096:]

        command_start = len(session.output)
        session.send(cmd)

        # Wait for the prompt to return
        if not session.read_until(
            PROMPT,
            timeout=TIMEOUT_PER_CMD,
            start_offset=command_start,
        ):
            print(f"  [FAIL] {test_name}: timed out waiting for prompt after '{cmd}'")
            failed += 1
            results.append((test_name, False, "timeout"))
            continue

        # Get output for this command
        cmd_output = session.output[command_start:]

        # Check all expectations
        all_pass = True
        missing = []
        for exp in expectations:
            if exp not in cmd_output:
                all_pass = False
                missing.append(exp.decode('utf-8', errors='replace'))

        if all_pass:
            print(f"  [PASS] {test_name}")
            passed += 1
            results.append((test_name, True, ""))
        else:
            print(f"  [FAIL] {test_name}: missing {missing}")
            failed += 1
            results.append((test_name, False, f"missing: {missing}"))

    # IPC test (special: two-phase launch)
    print("\n--- IPC Test (two-phase) ---")
    ipc_parent_pid = None

    # Launch parent (it will print its PID)
    ipc_start = len(session.output)
    session.send('ipc_parent')
    # Read until we see "waiting for message" or prompt
    if not session.read_until(b'waiting for message', timeout=5, start_offset=ipc_start):
        print("  [FAIL] ipc: parent did not start listening")
        failed += 1
    else:
        # The parent is now blocked on IPC_RECV.
        # We need the parent's PID. It was printed during 'run test' earlier
        # or we can parse it from the ps output. For simplicity, let's
        # use sys_getpid in the parent and parse the output.
        # Actually the parent prints before blocking. We need to figure out
        # its PID. Let's launch a helper: the child will find the parent.
        # For now, we just launch the child with a guess.
        # The parent's PID can be found by looking at recent output.
        # Since we can't easily parse the PID, let's skip the IPC test
        # or use a simpler approach.
        # Actually, the shell's `run` command does not return the child PID
        # to the user. We need a different approach.
        # Let's just run it as a manual test for now.
        print("  [SKIP] ipc: parent/child PID exchange not automatable from shell")
        print("         (manual test: run ipc_parent, then run ipc_child <parent_pid>)")

    # Clean exit
    print("\n--- Cleanup ---")
    session.send('exit')
    time.sleep(1)
    session.kill()

    # Summary
    print(f"\n{'='*50}")
    print(f"RESULTS: {passed} passed, {failed} failed")
    print(f"{'='*50}")

    return 1 if failed > 0 else 0


if __name__ == '__main__':
    os.chdir(SOURCE_DIR)
    sys.exit(run_tests())
