# D4: capability-backed anonymous byte streams

Implemented 2026-09-12. This is a bounded transport/lifetime slice, not D4 or
general POSIX acceptance closure. Silt owns the descriptor and signal policy.

## Mechanism and boundary

Silt's former shared ring counted readers/writers in libc and used an EL0
spinlock. SIGKILL, a fault, raw SYS_EXIT, or termination before a suspended child
ran could bypass those updates; death while holding the lock stranded peers.
Neither a parent-only cleanup hook nor a readiness Event repairs that boundary.

The replacement is an anonymous, bounded IPC byte stream. EL1 protects its ring
and directional endpoint lifetimes with the existing capability machinery;
there are no pathnames, descriptors, SIGPIPE generation, terminal rules, or
shell-specific process tracking in the kernel. EL0 cannot modify the ring,
forge a live peer, or abandon a transport lock. This is IPC isolation mechanism,
not filesystem policy or a performance-motivated service migration.

`SYS_BYTE_STREAM_CREATE` (72) takes zero in x0/x1/x2 and returns a NevaStatus in
x0, a reader in x1, and a writer in x2. Failures return zero handles and release
partial publication. Reader/writer object types are 43/44. Reader rights are
READ|RPC|TRANSFER; writer rights are WRITE|RPC|TRANSFER. Method checks enforce
direction even if a caller duplicates or attenuates a handle.

Each endpoint is a separate refcounted object. Duplication, capability transfer,
fork, revocation, close-on-exec, rollback, and process teardown already release
references through Neva's handle layer. The last endpoint reference marks its
direction dead; buffered bytes survive the last writer, and the surviving
writer observes PEER_CLOSED after the last reader. RPC pins may defer that
transition until the bounded in-flight operation finishes. Retaining a Process
capability does not retain its dead process's stream endpoints.

The shared ring is 4096 bytes. RPCs READ=1 and WRITE=2 use a buffer address and
length, bounded at 512 bytes. Writes are indivisible and return WOULD_BLOCK
unless the entire request fits. Reads return available data, WOULD_BLOCK while
empty with a live writer, and zero when empty with no writer. Zero-length I/O
returns zero. Allocation is fallible; endpoint handles consume the existing
process/domain handle quotas. No unbounded queue or global pipe table is added.

User input is copied before taking the stream lock. Read destinations resolve
COW/demand paging and translate their at-most-two pages before locking; only
fault-contained stores to the translated pages occur inside the critical
section. Neva's single-thread-per-address-space lifecycle holds that mapping
stable during the synchronous RPC. A failed read copy does not consume bytes.

## Readiness and locking

DUP_CHANGE_EVENT=3 returns a READ-only one-shot Event. The stream retains its
current Event, but no Event retains the stream or either endpoint. A successful
read/write or endpoint destruction detaches that Event under the stream lock,
then completes it with OK and releases its reference **after unlocking**.
Completion broadcasts to all waiters and remains observable by late waiters.
Subsequent subscribers get a fresh Event. Notifications may be spurious.

The wait protocol is: try I/O; on WOULD_BLOCK subscribe; retry I/O; only if it
still would block, wait on that snapshot. Close it on every returning path.
Silt snapshots the caught-signal epoch before the operation and uses an
epoch-qualified wait, preserving D4's interruption-race handling. This protocol
has neither a check/subscribe lost wakeup nor a final-peer wake-one hang.

No scheduler notification or object destructor runs while holding the stream
lock. Endpoint destructors run outside the capability lock, as for all Neva
objects. The shared allocation is freed only after both directional lifetimes
end; detached Events may outlive it safely.

## Silt adaptation

Pipe descriptions now own endpoint handles like file descriptions. Local dup
shares the description; fork shares its capability; close-on-exec closes an
endpoint when all local descriptors for it are marked FD_CLOEXEC. Silt no longer
keeps per-pipe SHM, userspace locks, reader/writer counters, provisional-child
registrations, or exec-time deferred endpoint closes.

The private Silt exec handoff is version 2 (`SiltExecInfoV2`), with no separate
pipe table. All Silt images must be rebuilt together. An incompatible handoff
fails closed at startup. Neva continues to treat that page as opaque.

Silt maps PEER_CLOSED to SIGPIPE and EPIPE, and drains data before EOF. Its
toolchain PIPE_BUF is asserted to equal the 512-byte atomic request bound.
Larger writes use multiple requests. O_NONBLOCK via F_SETFL is explicitly
unsupported (ENOTSUP), rather than silently claiming nonblocking behavior.
Shared status flags across fork, interrupted-handler longjmp resource cleanup,
poll/select, named FIFOs, and full POSIX conformance remain outside this slice.

## COW defect exposed by the test

The new multi-reader case faulted in `descriptor_close`, writing private data
after a three-way fork share. Temporary diagnostics reported VM_FAULT_NO_MEMORY
with a valid private RO+COW leaf. The allocator subtracted the active claim
twice when calculating reservations after dropping a mapping. Completing one
copy from three mappings consequently removed the reservation needed by the
remaining two mappings. The old libc's intervening counter writes could hide
this sharing pattern; the defect was in the pre-existing PMM accounting.

`pmm_frame_mapping_release` and fork rollback now retain credits for remaining
mappings without that second subtraction. Claim abort restores credit only if
still needed, otherwise releases the reserved count. This handles a mapper
dying or a fork rolling back during an outstanding claim without over-reserving.

The added native PMM regression fails on the old implementation with
`COW three-way claim` and passes after the correction. It also checks abort
after mapper death, and fork rollback followed by both commit and abort.
Temporary diagnostic logging was removed from the shipped artifact.

## Verification record

The white-box transport test exercises real transport code with deterministic
allocation/handle-publication failures, direction validation, read-copy failure,
full-buffer atomicity, duplicate retention, event-only lifetime, and EOF/EPIPE.
Its scheduler stub asserts notifications occur outside the stream lock.

Silt's `check-pipes` runs on every rootfs gate and checks buffered drain after
SIGKILL, instruction fault and raw SYS_EXIT; blocked reader/writer wakeup;
two-reader/two-writer broadcast; dup/fork/exec/FD_CLOEXEC and failed exec;
caught/ignored/default SIGPIPE; attenuated endpoint/Event rights; revocation;
concurrent 512-byte writers; descriptor exhaustion rollback; death before a
suspended child's first instruction; and 16 repeated forced teardown cycles.
Unhandled synchronous faults currently report normal exit 1 in Neva; that
existing fault-to-signal gap is recorded rather than mistaken for SIGSEGV
conformance. The deliberate fault is expected UART output.

Local ignored evidence includes `build-meson/d4-pipe-cow-before.log`,
`build-meson/d4-pipe-fault-debug.log`, and
`build-meson/d4-pipe-focused-fixed.log`. One combined Silt run reached all pipe
checks but timed out starting a later background job, before service injection
(`silt-os/build/d4-pipe-rootfs-matrix.log`, `d4-pipe-final-1.uart.log`). Its cause
is not established. Do not attribute it to host load or silently discard it.

Final gates on the same artifact pair:

- Neva host suite: **34/34**, including transport and expanded PMM regressions.
- Silt host/reference suite: **3/3**.
- Neva QEMU **1/4/8 CPUs: 94/97/101 checks**, all passing;
  `build-meson/d4-pipe-kernel-matrix.log`.
- Separate fault-injection kernel, **1/4/8 CPUs: 89/92/96 checks**, all passing;
  `build-meson/d4-pipe-vm-failure-final.log`. This uses the explicit
  `neva-vm-failure.elf` artifact, not production-kernel fault injection.
- Silt QEMU **1/4/8/8/8/8 CPUs: 89/89 each**, including **24 service crashes**
  and four consecutive clean SMP-8 runs. See sibling Silt
  `build/d4-pipe-repeat-matrix.log` and `build/d4-pipe-repeat-{1..6}.uart.log`.

Reproduction, from the appropriate checkout:

```sh
# Neva (repeat --smp for 1, 4, 8)
meson test -C build-meson --print-errorlogs
python3 tools/test_runner.py build-meson --skip-build --smp=8
meson compile -C build-meson neva-vm-failure
python3 tools/test_runner.py build-meson --skip-build --smp=8 \
  --kernel=neva-vm-failure.elf --vm-failure-test --only=vm_failure_injection

# Silt (repeat --smp for 1, 4, 8, 8, 8, 8)
meson test -C build --print-errorlogs
python3 tools/test_rootfs.py --neva-source ../neva-microkernel \
  --neva-build ../neva-microkernel/build-meson --rootfs build/silt-rootfs.img \
  --smp 8 --restart-tests --uart-log build/d4-pipe.uart.log
```

SHA-256 identities:

```text
neva.elf
05f5a32f0802d6a9bad7f728f0189e4e80f5aec862a4b54321f7c844bb48f205
neva-vm-failure.elf
a2d1d83b9f0a73fd3c77cca02a3a9b8fd5459ea21db795c6cafb915a0a68b153
silt-rootfs.img
a8084d0b12e0fc029f52b2d38bbee3f4876dae9ee9bd4ced46cb0a327af5329a
```

This closes the bounded forced-death transport item, not the unexplained
background-job timeout, historical provider failures, broad upstream job/trap
testing, or full D4 acceptance. Next is background termios mutation and
ignored/blocked SIGTTOU policy. These results are QEMU/native-host evidence,
not physical ARM64 hardware qualification. Both worktrees remain uncommitted.
