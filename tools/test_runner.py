#!/usr/bin/env python3
"""
Neva OS Automated Test Runner

Builds the kernel, launches QEMU, and validates UART output
against expected test results for all 9 roadmap phases.

Usage: python3 tools/test_runner.py [build-directory] [--skip-build] [--smp=N]

The default suite follows the storage-cutover boot and runs only commands that
remain in the immutable bootstrap ramfs. Pass --legacy-shell-suite to audit the
pre-B5 pathname-spawn suite while its B6 migration remains open.
"""

import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile
import time

from qemu_dtb import prepared_qemu_command

# ============================================================================
# Configuration
# ============================================================================

SOURCE_DIR = Path(__file__).resolve().parent.parent
POSITIONAL_ARGS = [arg for arg in sys.argv[1:] if not arg.startswith('--')]
BUILD_DIR = Path(POSITIONAL_ARGS[0] if POSITIONAL_ARGS else "build-meson").resolve()
SKIP_BUILD = '--skip-build' in sys.argv[1:]
EL2_ENTRY = '--el2' in sys.argv[1:]
SMP = next(
    (int(arg.removeprefix('--smp=')) for arg in sys.argv[1:]
     if arg.startswith('--smp=')),
    1,
)
KERNEL_NAME = next(
    (arg.removeprefix('--kernel=') for arg in sys.argv[1:]
     if arg.startswith('--kernel=')),
    'neva.elf',
)
NEVFS_IMAGE = Path(next(
    (arg.removeprefix('--nevfs-image=') for arg in sys.argv[1:]
     if arg.startswith('--nevfs-image=')),
    str(BUILD_DIR / 'nevfs.img'),
)).resolve()
VM_FAILURE_TEST = '--vm-failure-test' in sys.argv[1:]
LEGACY_SHELL_SUITE = '--legacy-shell-suite' in sys.argv[1:]
ONLY = next(
    (set(arg.removeprefix('--only=').split(',')) for arg in sys.argv[1:]
     if arg.startswith('--only=')),
    None,
)

ASID_ISOLATION_EXPECTED = [b'ASID_ISOLATION_TEST: PASS']
if SMP > 1:
    ASID_ISOLATION_EXPECTED.append(b'ASID_ISOLATION_TEST: MIGRATION PASS')

MUNMAP_EXPECTED = [b'MUNMAP_TEST: PASS']
if SMP > 1:
    MUNMAP_EXPECTED.append(b'MUNMAP_TEST: MIGRATION PASS')

MPROTECT_EXPECTED = [b'MPROTECT_TEST: PASS']
if SMP > 1:
    MPROTECT_EXPECTED.append(b'MPROTECT_TEST: MIGRATION PASS')


def qemu_command(media_dir):
    return [
        'qemu-system-aarch64',
        '-M', 'virt,gic-version=3' + (',virtualization=on' if EL2_ENTRY else ''),
        '-cpu', 'cortex-a72',
        '-smp', str(SMP),
        '-nographic',
        '-kernel', str(BUILD_DIR / KERNEL_NAME),
        # QEMU assigns virtio-mmio transports in reverse command-line order.
        # Add the private blockd scratch disk first so the three fixture disks
        # retain their historical transport indices during the B4/B5 cutover.
        '-drive', f'file={media_dir / "scratch.img"},format=raw,if=none,id=hd3',
        '-device', 'virtio-blk-device,drive=hd3',
        '-drive', f'file={media_dir / "disk.img"},format=raw,if=none,id=hd0',
        '-device', 'virtio-blk-device,drive=hd0',
        '-drive', f'file={media_dir / "ext4.img"},format=raw,if=none,id=hd1',
        '-device', 'virtio-blk-device,drive=hd1',
        '-drive', f'file={media_dir / "nevfs.img"},format=raw,if=none,id=hd2',
        '-device', 'virtio-blk-device,drive=hd2',
        # Keep a non-block device ahead of the block transports in catalog
        # order. Providers must select devices by class, not raw list index.
        '-netdev', 'user,id=net0',
        '-device', 'virtio-net-device,netdev=net0',
    ]

PROMPT = b'1000$ '
# TCG storage latency rises sharply with eight emulated CPUs. Keep the ordinary
# bound tight while allowing the measured 1 MiB baseline to return its prompt.
# Slow shared CI hosts can take just over two minutes for the uncached write.
TIMEOUT_PER_CMD = 150 if SMP >= 8 else 30
BOOT_TIMEOUT = 150 if SMP >= 8 else 60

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
        b'NS_LOOKUP_BOUNDED ... PASS',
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

    # C0: guards and low/high kernel/RAM/MMIO boundaries fault at EL0 and reclaim
    # every process-local frame and allocation after the faulting child exits.
    ('test_vm_faults', [b'VM_FAULT_TEST: PASS', b'VM_HIGH_ISOLATION: PASS'], 'vm_fault_boundaries'),

    # Phase 2/9: address space isolation
    ('test_isolation', [b'ISOLATION_TEST: PASS'], 'isolation_test'),

    # C0: same-VA private mappings survive migration and lifetime-safe ASID reuse.
    ('test_asid_isolation', ASID_ISOLATION_EXPECTED, 'asid_isolation'),

    # C1: anonymous-private mmap ABI, placement, zero-fill, fork isolation,
    # and process-exit accounting.
    ('test_mmap', [b'MMAP_TEST: PASS'], 'anonymous_mmap'),

    # C6a: typed anonymous VmObject creation/query, fail-closed object mmap,
    # validation, and last-handle destruction from the production EL0 shell.
    ('vmo-test', [b'C6_VMO_TEST: PASS'], 'pager_vmo_object'),

    ('c7-manager-test', [b'C7_MANAGER_SURFACE: restart-stable calls PASS'],
     'c7_manager_surface'),

    ('c9bench', [
        b'C9_DIAGNOSTICS: versioned pointer-free counters PASS',
        b'C9_BASELINE: QEMU-relative VM/event/TTY baseline PASS',
    ], 'item_c_observability'),

    # C1: transactional split/remap, holes, exact frame release, and
    # ASID-scoped stale-TLB removal after per-process CPU migration.
    ('test_munmap', MUNMAP_EXPECTED, 'transactional_munmap'),

    # C1: retained PROT_NONE frames, atomic VMA permission splits, fork,
    # DONTFORK, and ASID-scoped stale-permission removal after migration.
    ('test_mprotect', MPROTECT_EXPECTED, 'transactional_mprotect'),

    # C1: byte-granular growth, partial-page-preserving shrink, zero-fill,
    # revocation, and thousands of exact-accounting grow/shrink cycles.
    ('test_sbrk', [b'SBRK_TEST: PASS'], 'transactional_sbrk'),

    # C2: reservations consume no frame, first touch is zero-filled, quota and
    # system-reserve boundaries fail closed, and lazy user copies prevalidate.
    ('test_demand_paging', [b'DEMAND_PAGING_TEST: PASS'], 'demand_paging'),

    # C3: fork shares hundreds of resident pages, resolves concurrent private
    # writes one page at a time, preserves RX image pages, and survives exec plus
    # both child-first and parent-first teardown.
    ('test_cow_fork', [b'COW_FORK_TEST: SHARE PASS',
                       b'COW_FORK_TEST: RACE PASS',
                       b'COW_FORK_TEST: ORPHAN PASS', b'COW_FORK_TEST: PASS'],
     'cow_fork'),

    # C4: counter events and child reports block without polling; FIFO signal,
    # overflow, timeout, signal interruption, revocation, wait-any, and nohang
    # all resolve through one scheduler wait record.
    ('test_events_wait', [b'EVENT_WAIT_TEST: PASS'], 'events_blocking_wait'),
    ('test_service_abi', [b'SERVICE_RUNTIME_TEST: PASS'], 'service_runtime_types'),
    ('test_b3_catalog', [b'B3_CATALOG_TEST: PASS'], 'bounded_named_catalog'),
    ('test_item_b_baseline', [b'ITEM_B_BASELINE: ipc_roundtrip_median_ticks=',
                              b'ITEM_B_BASELINE: storage_1m_write_ticks=',
                              b'ITEM_B_BASELINE: PASS'],
     'item_b_performance_baseline'),

    # P0.3: externally owned pages and IPC receive windows have exact lifetime.
    ('test_page_ownership', [b'PAGE_OWNERSHIP_TEST: PASS'], 'page_ownership'),

    # C1: legacy DONTFORK SHM uses common bottom-up VMA placement, reuses
    # interior holes, preserves slot limits, and restores exact accounting.
    ('test_shm_allocator', [b'SHM_ALLOCATOR_TEST: PASS'], 'shm_allocator'),
    ('ipc_parent', [b'IPC_CHILD: PASS', b'IPC_PARENT: PASS'],
     'ipc_endpoint_pairing'),
    ('ipc_buf_parent', [b'[buf_child] PASS', b'[buf_parent] PASS'],
     'ipc_buffer_lifetime'),
    ('async_server', [b'[async_cli] PASS', b'[async_srv] PASS'],
     'async_ipc_pairing'),

    # P1.1: scheduler-full spawn rollback must not leak heap or PMM pages.
    ('test_spawn_rollback', [b'SPAWN_ROLLBACK_TEST: PASS'], 'spawn_rollback'),
    ('test_handle_close', [b'HANDLE_CLOSE_TEST: PASS'], 'handle_exhaustion'),

    # P1.1: execute permissions, rollback, and successful image replacement.
    ('test_exec', [b'EXEC_PERMISSION_TEST: PASS',
                   b'EXEC_TRANSACTION_TEST: ROLLBACK PASS',
                   b'CLOEXEC_TEST: PASS'],
     'exec_transaction'),

    # P0.4: >256 process lifetimes force ASID reuse while exit, remote
    # SIGKILL, fault, wait, and orphan cleanup race across active CPUs.
    ('test_lifecycle_stress', [b'LIFECYCLE_STRESS_TEST: PASS'],
     'lifecycle_stress'),

    # P1.6: locked shadow/KDF, typed IPC endpoints, and peer-death completion.
    ('test_authority', [b'AUTHORITY_TEST: PASS'], 'process_authority'),

    # P0.1/P1.8: hostile pointers and capability identity are validated through
    # the real EL0 -> SVC -> kernel path, not inferred from a host mock.
    ('test_user_access', [b'USER_ACCESS_TEST: PASS'], 'hostile_user_pointers'),
    ('revoke_test', [b'[revoke_child] handle correctly revoked',
                     b'[revoke_child] PASS', b'[revoke] PASS'],
     'revocation_identity'),

    # The in-guest compiler must produce an ELF that the real loader executes.
    ('tcc -o /tmp/p18-hello /hello.c', [], 'tcc_compile'),
    ('/tmp/p18-hello', [b'Hello from TCC on Silt!'], 'tcc_execute'),
]

if VM_FAILURE_TEST:
    # The rollback matrix is a capability-native boot unit after the B5
    # pathname cutover. Retain this selector as a no-op shell synchronization
    # command so existing Meson targets remain append-only.
    TESTS.append(('help', [], 'vm_failure_injection'))

# Boot log checks (phase verification via kernel messages)
BOOT_CHECKS = [
    (b'booting neva microkernel', 'Phase 1: kernel init'),
    (b'MMU: Enabled', 'Phase 2: MMU enabled'),
    (b'GICv3 initialized', 'Phase 6: GICv3'),
    (b'generic timer initialized', 'Phase 1: timer'),
    (b'B5_KERNEL_STORAGE_CUTOVER: userspace providers own disks PASS',
     'B4/B5: kernel storage cutover'),
    (b'B7_KERNEL_DEVICE_CUTOVER: delegated resources PASS',
     'B7: normal-runtime devices delegated out of EL1'),
    (b'B9_KERNEL_BOUNDARY: retired kernel services absent PASS',
     'B9: production kernel excludes retired service implementations'),
    (b'B9_COMPATIBILITY_REMOVAL: fixed catalog/no path spawn PASS',
     'B9: fixed catalog bootstrap and no pathname-spawn boundary'),
    (b'authd: ready', 'P1.6: authentication service ready'),
    (b'B2_BOOT_BUNDLE: VERIFIED', 'B2: embedded bundle provenance'),
    (b'B2_KERNEL_CUTOVER: initd-only PASS', 'B2: initd-only kernel cutover'),
    (b'initd: capability-native service manager starting',
     'B2: real initd spawn'),
    (b'B2_BOOT_BUNDLE_OBJECT: PASS', 'B2: BootBundle object methods'),
    (b'B2_INITD_READY: PASS', 'B2: explicit readiness transaction'),
    (b'B3_NAMED_READY: PASS', 'B3: supervised EL0 named ready'),
    (b'B3_ACTIVATION_RESTART: PASS',
     'B3: queued caller survived service restart'),
    (b'B3_INITD_READY: PASS', 'B3: named cutover complete'),
    (b'B4_EL0_BLOCKD: read/write/flush PASS',
     'B4: EL0 typed-resource block I/O'),
    (b'B4_EL0_IRQ: delivered PASS',
     'B4: delegated IRQ delivery'),
    (b'B4_BLOCK_SERVICE: volume/queue PASS',
     'B4: BlockVolume and BlockQueue consumer'),
    (b'B4_BLOCK_VALIDATION: fail-closed PASS',
     'B4: invalid block descriptors fail closed'),
    (b'B4_DURABLE_ORDER: write/flush/restore/flush PASS',
     'B4: remote write and recovery flush ordering'),
    (b'B4_CALLER_QUEUE_ORPHANED: PASS',
     'B4: caller left a live queue for death reclamation'),
    (b'B4_CALLER_DEATH_RECLAIM: exact charges PASS',
     'B4: caller death reclaimed queue mappings and charges'),
    (b'B4_RESET_ACTIVE_IO: admitted',
     'B4: reset raced an admitted device operation'),
    (b'B4_RESET_RESTART: stale/inflight/rebind PASS',
     'B4: reset staleness and driver restart'),
    (b'B4_DEVICE_REMOVAL: catalog/resources stale PASS',
     'B4: device removal withdrew catalog and resources'),
    (b'B5_EL0_PROVIDERS: fat32/ext4/nevfs PASS',
     'B5: EL0 filesystem providers'),
    (b'B5_VFSD: namespace/data PASS',
     'B5: vfsd namespace and direct data path'),
    (b'B5_TRAVERSAL: normalized nested/enumerate PASS',
     'B5: normalized traversal and bounded enumeration'),
    (b'B5_PERMISSIONS: read-only method ceiling PASS',
     'B5: immutable read-only capability ceiling'),
    (b'B5_SYNTHETIC: dev/null proc/self PASS',
     'B5: synthetic device and process providers'),
    (b'B5_PAGER: executable capability/PagerFile PASS',
     'B5: executable capability and PagerFile entry'),
    (b'C6_PAGER_TEST: PASS',
     'C6b: service-bound nontransferable Pager administration'),
    (b'C6_PAGER_VMO: supply/cache/invalidate/truncate/refill/lifecycle PASS',
     'C6o: truncate invalidation and refill lifecycle'),
    (b'C6_DIRTY_NOTIFY: generation-qualified PASS',
     'C6p: EL0 received one generation-qualified dirty notification'),
    (b'C6_SHARED_DIRTY: first-write generation/dedup PASS',
     'C6p: shared first-write transition and dirty accounting'),
    (b'C6_WRITEBACK: durable exact-generation PASS',
     'C6q: provider durably completed the exact writeback generation'),
    (b'C6_ASYNC_WRITEBACK: durable refill/clean PASS',
     'C6q: async writeback cleaned and refilled persisted bytes'),
    (b'C6_WRITEBACK_ERROR: exact generation retained PASS',
     'C6r: failed writeback remained dirty and observable'),
    (b'C6_SYNC_WRITEBACK: deadline/error/durable refill PASS',
     'C6r: synchronous writeback honored deadline and terminal result'),
    (b'C6_BATCH_WRITEBACK: two-page atomic admission/refill PASS',
     'C6s: multi-page sync admitted and durably refilled the full range'),
    (b'C6_SYNC_INVALIDATE: clean eviction/refault PASS',
     'C6t: synchronous writeback evicted and refaulted clean ranges'),
    (b'C6_ASYNC_BATCH: nonblocking two-page admission/join PASS',
     'C6u: asynchronous batch returned before durable completion'),
    (b'C6_EXEC_FAULT: instruction fetch/resume PASS',
     'C6w: executed instruction demand fault resumed in EL0'),
    (b'C6_EL0_CACHE: stable-key quota/FIFO/counters PASS',
     'C6x: bounded EL0 cache selected and evicted deterministic victims'),
    (b'B5_MUTATION: create/write/rename/link/unlink PASS',
     'B5: writable provider mutation transaction'),
    (b'B5_MUTATION_FAILURE: conflict rollback PASS',
     'B5: failed mutation preserved the prior namespace'),
    (b'B5_JOURNAL_RECOVERY: committed replay PASS',
     'B5: committed journal replay after provider death'),
    (b'B5_BLOCK_RESTART_RECOVERY: namespace/data PASS',
     'B5: provider queue recovered after blockd restart'),
    (b'B5_PROVIDER_RESTART: provider/vfsd/data PASS',
     'B5: provider and namespace restart recovery'),
    (b'B6_SYSTEM_RO_NAMESPACE: sealed read/exec PASS',
     'B6: Root=system-ro limits resolution to its sealed provider view'),
    (b'B6_AUTH_ACCOUNT_VIEW: read-only isolation PASS',
     'B6: authd uses only the manifest-derived account filesystem view'),
    (b'B6_EMPTY_NAMESPACE_RESTART: stable deny PASS',
     'B6: empty view identity and denial survive vfsd restart'),
    (b'B6_SYSTEM_RO_NAMESPACE_RESTART: stable read-only PASS',
     'B6: system read-only identity and ceiling survive vfsd restart'),
    (b'B6_AUTH_ACCOUNT_VIEW_RESTART: stable isolation PASS',
     'B6: auth account view survives vfsd restart without widening'),
    (b'B6_AUTH_ACCOUNT_CONSUMER: remote login path PASS',
     'B6: auth login consumer reads through the account view after restart'),
    (b'B6_UNIT_BOUNDARIES: manifest grants/private tmp/ambient deny PASS',
     'B6: manifest grants, private tmp, and ambient lookup denial'),
    (b'C9_PAGER_EXEC: PagerFile VMO to SYS_EXEC PASS',
     'C9: remote executable demand-paged without EL1 VFS'),
    (b'FP_CONTEXT_TEST: PASS',
     'FP: arithmetic, signal, fork, and scheduler context'),
    (b'FP_EXEC_TEST: clean replacement state PASS',
     'FP: exec clears the architectural state'),
    (b'B6_PROVISION_VIEW: remote account grant/no bootstrap VFS PASS',
     'B6: provisioning uses only its manifest-derived account grant'),
    (b'B7_DRIVER_RESTART: reset/ring/consumer PASS',
     'B7: driver and consumer restart reconstruction'),
    (b'B8_AUTH_CAPABILITY: autologin proof confined PASS',
     'B8: authd accepted only the explicit session proof'),
    (b'B8_FACTORY_SCOPE: non-root/owned-domain limits PASS',
     'B8: user factory is non-root and domain-owned'),
    (b'B8_SESSION_READY: uid-scoped manager/catalog PASS',
     'B8: supervised user manager created the session'),
    (b'B8_USER_CATALOG: own-only lookup/no manager authority PASS',
     'B8: child sees only its UID catalog and no manager authority'),
    (b'B8_SESSION_FILESYSTEM: passwd visible/shadow denied PASS',
     'B8: user session cannot resolve authentication secrets'),
    (b'C7_PROCESS_CAPABILITY: generation/sequence query PASS',
     'C7a: typed Process query exposes stable identity and state sequence'),
    (b'C7_JOB_CONTROL: group/FIFO/rights/recovery PASS',
     'C7: capability-backed groups, transitions, wait, and recovery'),
    (b'C7_LIBSILT_MANAGER: scoped POSIX subset PASS',
     'C7: libsilt uses the scoped EL0 session manager'),
    (b'C7_FORK_EXEC: inherited/preserved membership PASS',
     'C7: fork and exec preserve process-group membership'),
    (b'C7_MANAGER_RESTART: retained generation/query-only recovery PASS',
     'C7: replacement manager recovers the retained JobControl generation'),
    (b'C8_TTYD: EL0 line discipline ready',
     'C8: supervised EL0 terminal service'),
    (b'C8_TTY_CONTRACT: canonical/raw/EOF/window/backpressure/lease/hangup PASS',
     'C8: PTY line discipline and lifecycle contract'),
    (b'C8_GUI_TERMINAL: headless PTY PASS',
     'C8: compositor terminal exercised the PTY data path'),
    (b'C8_SHELL_JOBS: foreground/background terminal control PASS',
     'C8: shell owns and restores its foreground process group'),
    (b'C8_TTY_RESTART: foreground authority restored PASS',
     'C8: ttyd restart woke the session and restored foreground authority'),
    (b'C8_TTY_AUTHORITY: rights/type/generation rejection PASS',
     'C8: terminal foreground authority rejects attenuation and staleness'),
]

if VM_FAILURE_TEST:
    BOOT_CHECKS.extend([
        (b'B4_RESOURCE_FAILURE_MATRIX: exact rollback PASS',
         'B4: typed resource allocation rollback matrix'),
        (b'B6_EXEC_CAPABILITY: validation PASS',
         'B6: executable token, type, rights, and argv checks fail closed'),
        (b'B6_EXEC_CAPABILITY: commit PASS',
         'B6: capability-only exec committed without pathname lookup'),
        (b'B6_EXEC_CAPABILITY: rollback PASS',
         'B6: capability-only exec rollback preserves the running image'),
        (b'VM_FAILURE_TEST: PASS',
         'Item C: capability-native VM allocation rollback matrix'),
    ])


def topology_checks():
    checks = [
        (f'DTB: cpu_count={SMP}'.encode(), f'P1.5: DTB discovered {SMP} CPUs'),
        (f'smp: online cpus={SMP}'.encode(), f'P1.5: {SMP} CPUs online'),
    ]
    checks.extend(
        (f'timer: cpu verified {cpu}'.encode(),
         f'P1.5: CPU {cpu} timer interrupt')
        for cpu in range(SMP)
    )
    checks.extend(
        (f'MMU_HIGH_LAYOUT: cpu verified {cpu}'.encode(),
         f'High layout: CPU {cpu} roots, permissions and guards')
        for cpu in range(SMP)
    )
    return checks


# ============================================================================
# QEMU Interaction
# ============================================================================

class QemuSession:
    def __init__(self):
        self.proc = None
        self.output = b''
        self.command_context = None
        self.media_context = None

    def start(self):
        self.media_context = tempfile.TemporaryDirectory(prefix='neva-qemu-media-')
        media_dir = Path(self.media_context.name)
        for image in ('disk.img', 'ext4.img'):
            shutil.copyfile(BUILD_DIR / image, media_dir / image)
        shutil.copyfile(NEVFS_IMAGE, media_dir / 'nevfs.img')
        # The private fourth disk is reserved for destructive blockd tests. The
        # three filesystem services use their real fixture devices directly.
        with (media_dir / 'scratch.img').open('wb') as scratch:
            scratch.truncate(1024 * 1024)
        self.command_context = prepared_qemu_command(
            qemu_command(media_dir), BUILD_DIR / KERNEL_NAME,
        )
        command = self.command_context.__enter__()
        self.proc = subprocess.Popen(
            command,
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

    def send_raw(self, data):
        """Send terminal bytes without appending a line delimiter."""
        if self.proc and self.proc.stdin:
            self.proc.stdin.write(data)
            self.proc.stdin.flush()

    def kill(self):
        if self.proc:
            self.proc.kill()
            self.proc.wait()
            self.proc = None
        if self.command_context:
            self.command_context.__exit__(None, None, None)
            self.command_context = None
        if self.media_context:
            self.media_context.cleanup()
            self.media_context = None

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
    if not session.read_until(PROMPT, timeout=BOOT_TIMEOUT):
        print("BOOT FAILED: never got shell prompt")
        print(f"Output so far:\n{session.output.decode('utf-8', errors='replace')[-10000:]}")
        session.kill()
        return 1

    # The shell may publish its prompt while initd is still completing the
    # explicit-readiness boot transaction. Classify boot only after the root
    # target reaches its terminal marker.
    if not session.read_until(b'B2_INITD_READY: PASS', timeout=BOOT_TIMEOUT):
        print("BOOT FAILED: B2 initd transaction did not complete")
        print(f"Output so far:\n{session.output.decode('utf-8', errors='replace')[-10000:]}")
        session.kill()
        return 1
    if not session.read_until(b'B3_INITD_READY: PASS', timeout=BOOT_TIMEOUT):
        print("BOOT FAILED: B3 named cutover did not complete")
        print(f"Output so far:\n{session.output.decode('utf-8', errors='replace')[-10000:]}")
        session.kill()
        return 1
    if VM_FAILURE_TEST and not session.read_until(
            b'VM_FAILURE_TEST: PASS', timeout=BOOT_TIMEOUT):
        print("BOOT FAILED: capability-native VM failure matrix did not complete")
        print(f"Output so far:\n{session.output.decode('utf-8', errors='replace')[-10000:]}")
        session.kill()
        return 1

    # Check boot log
    print("\n--- Boot Log Checks ---")
    for marker, name in BOOT_CHECKS + topology_checks():
        if marker in session.output:
            print(f"  [PASS] {name}")
            passed += 1
        else:
            print(f"  [FAIL] {name} (missing '{marker.decode()}')")
            failed += 1

    # Run shell tests
    print("\n--- Shell Tests ---")
    cutover_tests = {
        'help', 'cat_hello_txt', 'cat_test_txt', 'pager_vmo_object',
        'c7_manager_surface', 'item_c_observability',
    }
    selected_tests = [
        test for test in TESTS
        if (ONLY is not None and test[2] in ONLY)
        or (ONLY is None
            and (LEGACY_SHELL_SUITE or test[2] in cutover_tests))
    ]
    if ONLY is not None and len(selected_tests) != len(ONLY):
        known = {test[2] for test in TESTS}
        unknown = sorted(ONLY - known)
        print(f"Unknown test names: {', '.join(unknown)}")
        session.kill()
        return 2

    for cmd, expectations, test_name in selected_tests:
        command_start = len(session.output)
        session.send(cmd)

        # Wait for the prompt to return
        if not session.read_until(
            PROMPT,
            timeout=TIMEOUT_PER_CMD,
            start_offset=command_start,
        ):
            print(f"  [FAIL] {test_name}: timed out waiting for prompt after '{cmd}'")
            decoded = session.output[command_start:].decode(
                'utf-8', errors='replace',
            ).strip()
            if decoded:
                print(f"         output: {decoded[-2000:]}")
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
            if test_name in {
                    'item_b_performance_baseline', 'item_c_observability'}:
                decoded = cmd_output.decode('utf-8', errors='replace')
                for line in decoded.splitlines():
                    if ((line.startswith('ITEM_B_BASELINE:')
                         or line.startswith('C9_BASELINE:'))
                            and 'PASS' not in line):
                        print(f"         {line}")
            passed += 1
            results.append((test_name, True, ""))
        else:
            print(f"  [FAIL] {test_name}: missing {missing}")
            decoded = cmd_output.decode('utf-8', errors='replace').strip()
            if decoded:
                print(f"         output: {decoded[-1000:]}")
            failed += 1
            results.append((test_name, False, f"missing: {missing}"))

    # Exercise the real UART line discipline rather than a shell-only signal
    # shortcut: stop a foreground job with ^Z, inspect it, resume it in the
    # background, then foreground and interrupt it with ^C.  Keep explicit
    # --only runs scoped to their requested command tests.
    if ONLY is None:
        print("\n--- C8 Terminal Job Control ---")
        command_start = len(session.output)
        session.send('shell c8-job-probe')
        if session.read_until(b'shell c8-job-probe', timeout=5,
                              start_offset=command_start):
            time.sleep(0.2)
            session.send_raw(b'\x1a')
        stopped = session.read_until(
            PROMPT, timeout=5, start_offset=command_start,
        ) and b'[1] stopped shell' in session.output[command_start:]
        print(f"  [{'PASS' if stopped else 'FAIL'}] c8_ctrl_z_stop")
        passed += int(stopped)
        failed += int(not stopped)

        jobs_start = len(session.output)
        session.send('jobs')
        jobs_ok = session.read_until(
            PROMPT, timeout=5, start_offset=jobs_start,
        ) and b'[1] stopped shell' in session.output[jobs_start:]
        print(f"  [{'PASS' if jobs_ok else 'FAIL'}] c8_jobs_builtin")
        passed += int(jobs_ok)
        failed += int(not jobs_ok)

        bg_start = len(session.output)
        session.send('bg 1')
        bg_ok = session.read_until(
            PROMPT, timeout=5, start_offset=bg_start,
        ) and b'[1] running shell' in session.output[bg_start:]
        print(f"  [{'PASS' if bg_ok else 'FAIL'}] c8_background_resume")
        passed += int(bg_ok)
        failed += int(not bg_ok)

        read_start = len(session.output)
        session.send('jobs')
        background_read_stopped = session.read_until(
            PROMPT, timeout=5, start_offset=read_start,
        ) and b'[1] stopped shell' in session.output[read_start:]
        print(
            f"  [{'PASS' if background_read_stopped else 'FAIL'}] "
            "c8_background_read_sigttin"
        )
        passed += int(background_read_stopped)
        failed += int(not background_read_stopped)

        fg_start = len(session.output)
        session.send('fg 1')
        if session.read_until(b'fg 1', timeout=5, start_offset=fg_start):
            time.sleep(0.2)
            session.send_raw(b'\x03')
        interrupted = session.read_until(
            PROMPT, timeout=5, start_offset=fg_start,
        )
        print(f"  [{'PASS' if interrupted else 'FAIL'}] c8_ctrl_c_interrupt")
        passed += int(interrupted)
        failed += int(not interrupted)

    # Clean exit
    print("\n--- Cleanup ---")
    session.send('exit')
    if not session.read_until(b'B8_SESSION_TEARDOWN: capability/event cleanup PASS',
                              timeout=30):
        print("  [FAIL] B8 session teardown marker missing")
        failed += 1
    else:
        print("  [PASS] B8 session teardown")
        passed += 1
    session.kill()

    # Summary
    print(f"\n{'='*50}")
    print(f"RESULTS: {passed} passed, {failed} failed")
    print(f"{'='*50}")

    return 1 if failed > 0 else 0


if __name__ == '__main__':
    os.chdir(SOURCE_DIR)
    sys.exit(run_tests())
