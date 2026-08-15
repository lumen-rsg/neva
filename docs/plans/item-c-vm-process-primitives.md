# Audit Item C: Virtual Memory and Process Primitives

Status: implementation active; C0-C8 closed as of 2026-08-15; C0-C5
foundation contracts frozen v1 on 2026-08-09, C6 pager/VMO contracts frozen
v1 on 2026-08-14, and C7 process/job-control contracts frozen v1 on
2026-08-15; C8 TTY/PTY contracts frozen v1 on 2026-08-15

Audit source: `AUDIT.md`, architectural roadmap Item C

Architecture source: `docs/architecture/kernel-model.md`

Frozen contract source: `docs/architecture/item-c-foundation-contracts.md`

C6 contract source: `docs/architecture/item-c-pager-vmo-contracts.md`

C7 contract source: `docs/architecture/item-c-process-job-control-contracts.md`

C8 contract source: `docs/architecture/item-c-tty-pty-contracts.md`

## Goal

Complete Item C without weakening Neva's capability model or moving system policy
back into EL1. The finished system must provide:

- guarded user stacks and reserved faulting gaps;
- anonymous and memory-object-backed `mmap`, `munmap`, and `mprotect`;
- demand allocation and external-pager-backed demand paging;
- copy-on-write fork;
- bounded per-process memory commitments and a bounded page cache;
- race-free blocking child wait and general event notification;
- close-on-exec handle flags;
- process groups, sessions, job-control signals, and usable TTY/PTY services.

This is a multi-milestone program. Item C must remain open until the final
acceptance matrix passes; completing only anonymous `mmap`, for example, is not
completion of the audit item.

## Architectural boundary

The accepted kernel model places mechanisms that enforce isolation in EL1 and
policy-bearing services in EL0. Item C therefore has the following ownership:

| Concern | Owner | Reason |
| --- | --- | --- |
| Page tables, VM areas, protections, quotas, COW, fault classification | EL1 | Enforces address-space isolation and physical-frame ownership. |
| Event objects, wait queues, timeouts, cancellation | EL1 | Provides the blocking/notification mechanism used by services. |
| Process and process-group capabilities | EL1 | Makes membership and signal authority unforgeable. |
| Pager protocol and memory-object mappings | EL1 mechanism | Safely connects faults to an authorized pager and validates supplied pages. |
| File page-cache policy, read-ahead, eviction, dirty writeback | EL0 filesystem/pager service | Filesystem and caching policy do not belong in the kernel. |
| Session and job-control policy | EL0 process manager | Decides group/session relationships using delegated kernel capabilities. |
| TTY/PTY line discipline and terminal policy | EL0 TTY service | Character processing and foreground-job policy are services, not isolation mechanisms. |
| Early UART diagnostics | EL1 | Remains the already-accepted boot/panic exception. |

No new EL1 code should open paths, parse filesystem metadata, implement a line
discipline, or select page-cache eviction policy. In particular, file-backed
`mmap` must map a pager-backed memory-object capability; the kernel must not call
the transitional in-kernel VFS from a page-fault path.

## Current implementation and gaps

The plan is based on the current tree, not only on the audit sentence:

- Each address space now owns a sorted, bounded `VmArea` map with transactional
  split/remove/protect operations, authoritative guards and reservations, and
  IRQ-safe lifetime/VM locking. Private fork mappings now use referenced COW
  frames with frame-owned commit credit and serialized resolution claims.
- EL0 mappings are non-global and ASID-scoped; copied kernel mappings are EL0-XN,
  and kernel text/rodata/data permissions are tightened before userspace starts.
- `core/sys_vm.c` publishes anonymous `mmap` and `brk` reservations without data
  pages. The fixed stack is also lazy, while private writable commitments are
  charged before VMA publication under hard per-process and global limits.
- The lower-EL path decodes instruction/data translation and access faults,
  resolves authorized anonymous first touches and COW permission faults,
  distinguishes read/write/execute, and delivers `SIGBUS` for impossible
  committed allocation and `SIGSEGV` for invalid, protection, guard, or
  kernel-range faults. C6 adds pager outcomes to the same classifier.
- `mmu_fork_user_mapping()` clones inheritable VMAs, omits transient fault state
  and `VM_MAP_DONTFORK` mappings, shares present private frames, and downgrades
  writable parent leaves only after the child transaction is complete. Legacy
  SHM, IPC, and device windows remain explicitly non-inherited.
- Scheduler blocking now has one authoritative wait record per thread, typed
  counter events use intrusive FIFO queues and absolute monotonic deadlines, and
  syscall 6 blocks for exact or any children with no-hang, timeout, and signal
  interruption. Stopped/continued reports remain deliberately unsupported until
  the C7 job-control state machine exists.
- `HandleEntry` stores rights, generation, and process-local close-on-exec flags.
  Fork preserves flags, ordinary transfer clears them, and successful exec
  atomically detaches flagged handles after replacement-image preparation.
- A `NevaThread` is currently both the schedulable entity and the process. Item
  B already supplies stable typed Process capabilities for capability-native
  spawn; C7a adds their generation- and sequence-qualified job-control query.
  There is still no ProcessGroup, stopped state, or controlling terminal, and
  fork has not yet been migrated to publish a child Process capability.
- Console `GETC` is polled; `neva_readline()` sleeps for 8 ms when no byte is
  available. The GUI terminal uses an IPC console proxy rather than a TTY/PTY
  protocol.
- Executables are read completely into a kernel heap buffer before ELF loading.
  There is no memory object or page-cache identity that a demand-paged executable
  mapping can retain.

These are design constraints for the work below. Existing P0 ownership,
capability, user-copy, exec rollback, and SMP lifecycle invariants must continue
to hold throughout the migration.

## Dependency order

```text
VM invariants and address layout
        |
        +--> VMA/range engine --> mmap/munmap/mprotect --> demand faults --> COW
        |                                  |                    |
        |                                  +--> quotas <--------+
        |                                                       |
        |                                                       +--> pager/VMO/page cache
        |
        +--> event/wait queues --> blocking wait ----------------+--> TTY/PTY
        |                                                            |
        +--> process capabilities --> groups/sessions ----------------+
        |
        +--> handle flags --> close-on-exec
```

The VMA engine, wait/event mechanism, and handle flags can be developed in
parallel only after their contracts are frozen. COW must not precede correct
non-global PTEs, VMA ownership, frame accounting, and TLB invalidation. File
demand paging must not precede events, fault cancellation, and pager-death
handling. TTY job control must not precede groups, sessions, stop/continue
signals, and blocking events.

## Frozen foundation contracts

The normative C0-C5 values and observable semantics are frozen in
`docs/architecture/item-c-foundation-contracts.md`. This section is a roadmap
summary; if it is less specific than the frozen contract, the frozen contract
governs. The Pager/VMO wire protocol is frozen in
`docs/architecture/item-c-pager-vmo-contracts.md`. The C7 process/job-control
protocol is frozen in
`docs/architecture/item-c-process-job-control-contracts.md`. The C8 TTY/PTY
protocol is frozen in `docs/architecture/item-c-tty-pty-contracts.md`.

### 1. User virtual-address layout

Create one authoritative layout in `ports/mmu.h` and mirror only public constants
in `apps/libneva.h`:

| Range | Initial use |
| --- | --- |
| `[0, USER_CODE_BASE)` | Permanent null/low-address guard. |
| `[USER_CODE_BASE, USER_IMAGE_LIMIT)` followed by `brk` | Static ELF image, the fixed 8 MiB heap reserve, and a one-page guard. |
| `[USER_SHM_BASE, USER_SHM_TOP)` | Legacy SHM compatibility arena, allocated by the common VMA allocator. |
| `[USER_IPCBUF_BASE, USER_MMAP_BASE)` | IPC, argv, exit, and signal trampoline reservation; ordinary calls cannot replace it. |
| `[USER_MMAP_BASE=0x10000000, USER_MMAP_TOP=0x3F000000)` | Top-down anonymous and pager-backed mappings, clear of device and RAM identity apertures. |
| `[USER_MMAP_TOP, USER_STACK_GUARD_BASE)` | Permanent faulting gap below the stack. |
| `USER_STACK_BASE=0x3FFF0000` through exclusive `USER_STACK_TOP=0x40000000` | Fixed 64 KiB stack VMA with a one-page guard at `0x3FFEF000`; this replaces the collision-prone legacy `0x7F000000` placement. |
| `[USER_STACK_TOP, MMU_USER_VA_TOP]` | Permanently excluded from every user VMA operation; includes RAM identity and MMIO apertures. |

The exact arena endpoints, ELF/heap bound, transport reservation, and guard sizes
are frozen in the contract source and require compile-time non-overlap assertions.
Do not infer availability solely from an absent PTE: the VMA/reserved range map
is authoritative. Initially support address hints and
`MAP_FIXED_NOREPLACE`; defer destructive `MAP_FIXED` until every special mapping
has a revocation protocol.

### 2. Protection and mapping ABI

Add a public `VmProt` (`READ`, `WRITE`, `EXEC`, `NONE`) and `VmMapFlags`
(`PRIVATE`, `SHARED`, `ANONYMOUS`, `FIXED_NOREPLACE`, and explicit inheritance
flags). Enforce:

- exactly one of private/shared;
- page-rounded, overflow-safe ranges with a nonzero length;
- W^X for every EL0 mapping;
- no permission greater than the VMA's immutable `max_prot`;
- no executable anonymous or writable mapping in the first implementation;
- no executable device or IPC window;
- no mapping across the kernel, guard, trampoline, or transport reservations;
- no offset overflow and page-aligned offsets for memory objects.

Use syscall registers consistently:

```text
MMAP(addr_hint, length, prot, flags, object_handle, offset) -> address or error
MUNMAP(address, length)                                      -> status
MPROTECT(address, length, prot)                              -> status
```

The frozen allocation is `MMAP=42`, `MUNMAP=43`, and `MPROTECT=44`. A canonical
public table must be shared by kernel and userspace generation and checked by
static assertions. The exact negative `NevaStatus` values are frozen in the
contract source; wrappers may retain the existing `MAP_FAILED`/`-1` surface where
compatibility requires it.

### 3. VMA model

Replace `MmuRegion` with a sorted, non-overlapping `VmArea` model. A VMA records:

- `[start, end)` and backing offset;
- current and maximum protection;
- private/shared, inheritance, grow-down, locked, and reserved flags;
- kind: anonymous, image, heap, stack, guard, trampoline, SHM, IPC window,
  device, or pager;
- an optional pinned `VmObject` reference;
- committed/resident accounting owned by the VMA or its object.

Use a bounded global VMA-node pool rather than reserving a large maximum array in
every process or consuming the 128 KiB kernel heap unpredictably. The frozen
limits are 64 published VMAs per process and 1024 nodes globally. Node
allocation, interval split/merge, page-table changes, frame-reference changes,
and quota changes must form a transaction: pre-validate and reserve all metadata
first, then commit, or leave the address space byte-for-byte unchanged.

Each `AddressSpace` gains an IRQ-safe VM lock and an explicit lifetime pin. Lock
ordering is:

```text
scheduler/lifecycle pin -> VM lock -> VM object lock -> PMM lock
```

Never hold the scheduler, capability, VM, or PMM lock while invoking a pager,
waiting on an event, copying a large user buffer, or destroying an object.

### 4. PTE and TLB invariants

- Every EL0 PTE includes `PTE_NG` and exactly one valid backing classification.
- Hardware PTE permissions must be derivable from VMA protection plus page state;
  callers do not construct arbitrary leaf flags.
- Bits `[57:55]` retain the backing classification and bit 58 is the frozen
  `PTE_SW_COW` marker. Arm reserves `[58:55]` for software use in this translation
  regime. Invalid PTEs remain zero; lazy and pager state lives in VMAs/objects.
  Compile-time masks prevent overlap, and any future translation-regime change
  must revalidate and version this allocation.
- PTE replacement follows ARM break-before-make where output address or memory
  type changes. Permission changes use the required `dsb`/ASID-qualified
  inner-shareable TLBI/`isb` sequence.
- TLB invalidation identifies the affected address space; it must not rely on the
  currently running process or use a virtual-address-only all-ASID invalidation as
  its normal path.
- Address-space destruction completes invalidation before page-table or data
  frames become reusable.
- Every kernel/MMIO leaf visible in a process table is `PTE_UXN`; kernel text is
  EL1-RX, rodata is EL1-RO, and all remaining RAM is EL1-RW and execute-never
  before the first EL0 entry.

### 5. Quota, event/wait, and handle-flag ABI

The contract source freezes the five per-process page counters and their hard
limits, the global no-overcommit credit and system-reserve formula, counter-event
semantics, the blocking syscall-6 register ABI, `CLOEXEC` behavior, and syscall
numbers 45 through 49. It also allocates `NEVA_OBJECT_EVENT=15`. C2, C4, and C5
must consume those definitions rather than introducing milestone-local variants.

## Implementation milestones

### Milestone C0: VM foundations and executable specifications

Status: closed on 2026-08-10. Implementation and verification are recorded in
`53791bd`, `724319f`, `8486d43`, and `aca4f92`. The closure gate passed 17/17
native host tests, all four sanitizer-backed fuzz domains, and the complete QEMU
suite at 1, 4, and 8 vCPUs (48/48, 51/51, and 55/55 checks respectively). Item C
remains open; this closure advances implementation to C1 only.

Production work:

1. Add `ports/vm.h`, `core/vm.c`, and host-testable range/interval helpers.
2. Move user address-layout validation out of ad hoc loader/SHM checks into the VM
   layer.
3. Add `PTE_NG` to all user templates, make copied kernel mappings EL0-XN with
   kernel W^X, and add ASID-qualified TLB primitives.
4. Replace the fixed region ledger with the bounded VMA pool while preserving
   eager mapping ownership and protection semantics under the frozen address
   layout.
5. Register ELF segments, stack, argv, trampolines, SHM, IPC, and device mappings
   through typed VMA constructors.
6. Add a guard VMA below every 64 KiB user stack and a reserved guard after the
   maximum `brk` range. A guard has no PTE and cannot be overlaid.
7. Keep `core/mmu.c` as the low-level page-table adapter; higher-level mapping
   policy belongs in `core/vm.c`.

Verification gate:

- Host tests exhaustively exercise insertion, overlap rejection, adjacency merge,
  head/tail/middle split, full-pool rollback, address overflow, and randomized
  interval operations against a simple reference model.
- QEMU verifies stack underflow and heap-guard access produce a user fault without
  changing PMM/heap baselines.
- Two processes repeatedly access different physical pages at the same VA across
  CPU migration and ASID rollover; neither observes the other's data.
- EL0 data access and instruction fetch against copied kernel/RAM/MMIO mappings
  fault without changing process-independent memory.
- Existing page-ownership, exec, hostile-pointer, and lifecycle tests remain green
  at 1, 4, and 8 vCPUs.

### Milestone C1: Anonymous mapping, unmapping, protection, and `brk`

Status: closed on 2026-08-10. Implementation and verification are recorded in
`84f09f5`, `5a92d2a`, `df63d00`, `deae483`, `d336588`, and `19f5e2d`. The
closure gate passed 17/17 native host tests, all four sanitizer fuzz domains,
and the production-kernel QEMU suites at 1, 4, and 8 vCPUs (53/53, 56/56, and
60/60 checks respectively). The PID-scoped test kernel forced early and late
VMA metadata, retained-page metadata, PMM data-frame, and cross-boundary
page-table allocation failures at 1, 4, and 8 vCPUs (14/14, 17/17, and 21/21
runner checks). Every failure was consumed at its intended boundary, preserved
mapping contents and addresses, and returned kernel-heap and PMM counts to the
exact pre-operation baseline before the same operation succeeded. Injection
control symbols are absent from the production kernel. C2 below supersedes the
eager data-page path while retaining the same rollback gate. At this closure,
C2 was the next implementation milestone.

Production work:

1. Add thin syscall handlers in a dedicated `core/sys_vm.c`; do not further grow
   the monolithic switch logic in `core/trap.c`.
2. Implement anonymous private mapping first. Address selection searches only the
   configured mmap arena and is deterministic until ASLR is introduced.
3. Implement range `munmap` with transactional VMA splitting, exact frame release,
   page-table cleanup, and ASID-scoped invalidation. Unmapping a hole is defined as
   success, but any protected reservation in the requested range fails the whole
   operation.
4. Implement `mprotect` with preallocated splits, `max_prot`, W^X, and atomic
   rollback. `PROT_NONE` must retain page ownership while making the hardware
   mapping inaccessible; it must not silently turn a user page into an EL1-only
   alias.
5. Reimplement `sbrk` on the same VMA transaction. Support query (`0`), growth,
   page-aligned shrink, rollback on every failure, and preservation of bytes in a
   partially retained final page.
6. Migrate legacy `sys_shm_map` address selection to the common allocator while
   preserving its current no-inherit behavior as an explicit compatibility flag.

Verification gate:

- EL0 tests cover zero/overflowing/unaligned inputs, hints, overlap, arena
  exhaustion, middle unmap, remap, use-after-unmap, all protection transitions,
  W^X rejection, special-range rejection, and stale TLB behavior on SMP.
- Forced metadata, PMM, and page-table allocation failures leave mappings,
  contents, quota counters, and free-page counts unchanged.
- Growing and shrinking `brk` thousands of times returns to exact PMM and kernel
  heap baselines.

### Milestone C2: Quotas and demand allocation

Status: closed on 2026-08-11. Implementation and focused tests are recorded in
`578c23d`. The closure gate passed the warning-clean production build followed by
an immediate no-op build, 18/18 native host suites, all four sanitizer fuzz
domains at 5,000 inputs each, and reproducible comparison of all 86 shipped
artifacts. Production-kernel QEMU suites passed at 1, 4, and 8 vCPUs (54/54,
57/57, and 61/61 checks); the PID-scoped failure kernel passed 14/14, 17/17, and
21/21 checks at the same CPU counts while forcing lazy-fault metadata, data-frame,
and cross-boundary page-table failures. Tests directly verify reservation without
a data frame, exactly one zero-filled frame on first touch, per-process and global
commit boundaries, system-reserve protection, transactional cross-page user copy,
typed `SIGBUS`/`SIGSEGV` outcomes, first-touch claim generations, unmap/remap
cancellation, and exact exec/exit/OOM accounting baselines. Item C remains open;
C3 was the next implementation milestone at this closure.

Production work:

1. Add per-process counters for reserved virtual pages, committed private pages,
   resident pages, shared mappings, and pinned pages. Add hard limits plus a
   system reserve that ordinary processes cannot consume.
2. Use a no-overcommit policy initially. Anonymous/private writable reservations
   and future COW copies consume commit at map/fork time, even though frames are
   allocated lazily. Shared/cache pages have separate bounded accounting.
3. Make anonymous `mmap`, `brk`, and the fixed stack reserve VMAs without
   allocating data pages. Allocate and zero a frame on first valid access.
4. Decode lower-EL instruction/data aborts, access type, and fault-status code.
   Resolve only translation/access faults inside an authorized VMA. Permission,
   guard, kernel-range, alignment, and external aborts remain real faults.
5. Revalidate the VMA/PTE after allocating with the VM lock dropped; a concurrent
   unmap or fault winner must cause the spare frame and quota reservation to be
   released safely.
6. Teach user-copy/string helpers to validate the complete VMA range and requested
   access first, then resolve valid lazy pages before copying. They must never
   allocate an earlier page when a later page makes the range invalid, turn an
   invalid pointer into a mapping, or block on a pager while holding a kernel lock.
7. Report stable failure outcomes: syscall allocation failure returns an error;
   an impossible committed-page fault or pager I/O failure raises `SIGBUS` (add it
   explicitly), while protection/guard faults raise `SIGSEGV`.

Verification gate:

- Mapping a large anonymous range consumes virtual/commit quota but no data frame;
  touching one page allocates exactly one zero-filled frame.
- Read, write, and instruction faults are distinguished. Invalid and guard faults
  never allocate or alter a VMA.
- Cross-page user copies fault in valid lazy pages transactionally and still reject
  ranges whose later page is invalid or read-only.
- Quota boundary, global reserve, concurrent first-touch, unmap-vs-fault, exec,
  exit, and OOM injection tests converge to exact accounting baselines.

### Milestone C3: Copy-on-write fork

Status: closed on 2026-08-11. Implementation and focused tests are recorded in
`80b3592`. The closure gate passed the warning-clean production build followed
by an immediate no-op build, 18/18 native host suites, all four sanitizer fuzz
domains at 5,000 inputs each, and reproducible comparison of all 87 shipped
artifacts. Production-kernel QEMU suites passed at 1, 4, and 8 vCPUs (55/55,
58/58, and 62/62 checks). The PID-scoped failure kernel passed its focused gate
at the same CPU counts (14/14, 17/17, and 21/21), with a consecutive clean
8-vCPU repeat for both the COW writer race and failure rollback.

The C3 test maps and touches 256 private pages, observes only page-table and
metadata cost across fork rather than 256 duplicate data frames, verifies
identical initial contents and page-at-a-time divergence, races parent and child
writes, rejects writes to read-only image pages, and covers child exec plus both
child-first and parent-first exit. Existing shared-page and ASID-rollover tests
remain green. Test-only injection forces VMA metadata, child page-table, frame
reference, and COW replacement allocation failures; exact non-address parent PTE
state, contents, heap use, PMM counts, and recovery are checked. Pager-backed
private pages and inheritable shared memory objects remain C6 work because no
`VmObject`/pager implementation exists yet; handle-flag preservation remains C5.
At C3 closure Item C remained open with C4 next.

Production work:

1. Clone inheritable VMAs and reserve the child's full private commit before
   publishing it. IPC receive windows and legacy `VM_DONTFORK` SHM remain absent;
   new shared memory-object mappings inherit by object reference.
2. Share each present private frame. Originally writable private PTEs become
   read-only+COW in both parent and child; immutable read-only pages remain shared
   without becoming writable COW pages.
3. Build the child page tables and acquire all frame/object references before the
   no-fail parent permission downgrade. On preparation failure, destroy the child
   transaction and leave every parent PTE and TLB entry unchanged.
4. On a valid COW write fault, allocate and copy one page, atomically recheck and
   replace the PTE, invalidate the address-space TLB entry, and release the old
   reference. If a sole reference remains, the kernel may safely remove COW and
   restore write permission without copying.
5. A private pager-backed page starts shared/read-only; its first write becomes an
   anonymous private page. A shared mapping never enters the COW path.
6. Preserve VMA/protection/guard layout, `brk`, quotas, and handle flags across
   fork. Do not copy transient fault-wait or event-wait state.

Verification gate:

- Forking a process with hundreds of resident pages allocates page-table/metadata
  pages but no duplicate data pages before a write.
- Parent and child initially see identical bytes; writes diverge one page at a
  time; untouched pages retain shared reference counts.
- Read-only image pages never become writable. Shared mappings remain coherent.
- Concurrent parent/child writes on 4 and 8 vCPUs, fork failure rollback, child
  exec, parent exit first, child exit first, and repeated ASID rollover preserve
  exact frame references and data isolation.

### Milestone C4: Event objects and blocking child wait

Status: closed on 2026-08-11. Typed event capabilities implement bounded
`uint64_t` counter semantics, read/write rights, atomic overflow rejection,
intrusive FIFO waiters, nonblocking poll, absolute monotonic deadlines, signal
interruption, and terminal wakeup on capability revocation or object death. One
scheduler-owned wait record now covers sleep, IPC, event, and child waits; its
sorted intrusive deadline queue avoids timer scans of the thread table. Syscall 6
now blocks for an exact child or any child, preserves exit-event order, supports
`WAIT_NOHANG`, timeout, and interruption, and reports a child only after its
address space, capabilities, mappings, stack, and owned thread allocations have
reached a safe accounting baseline. At C4 closure, stopped/continued reports
returned `NEVA_STATUS_NOT_SUPPORTED`; C7 now implements both through the same
ordered wait machinery.

The closure gate passed a warning-clean production build followed by an
immediate no-op build, 19/19 native host suites, 20 consecutive event-state host
runs, all four sanitizer fuzz domains at 5,000 inputs each, and reproducible
comparison of all 88 shipped artifacts. Fresh-media production QEMU suites pass
at 1, 4, and 8 vCPUs (56/56, 59/59, and 63/63 checks), followed by five
consecutive clean full 8-vCPU runs. The allocation-failure kernel passes 14/14,
17/17, and 21/21 checks at the same CPU counts; fault-access and structured-panic
injection also pass. The EL0 C4 flow covers capability rights, counter
accumulation and overflow atomicity, FIFO delivery, timeout, signal interruption,
revocation, exit-before-wait, wait-before-exit, no-hang, wait-any ordering, and
single-consumption retry behavior. Item C remains open; C5 is next.

Production work:

1. Replace ad hoc blocked-state fields with a `BlockReason` plus one scheduler
   wait record. A thread can be queued on exactly one wait source, timeout, or
   cancellation path at a time.
2. Add typed event capabilities with counter semantics so signals are not lost.
   Read rights permit wait/poll; write rights permit signal. Closing, revoking, or
   destroying an event wakes waiters with a terminal result.
3. Use intrusive per-object FIFO wait queues instead of scanning the 32-thread
   table. Signal and timeout race through one locked state transition so only one
   wakeup wins.
4. Support infinite wait, monotonic deadline, nonblocking poll, and interruption
   by a deliverable signal. Timer wakeup uses the same wait-completion helper.
5. Rework syscall 6 into a truly blocking `waitpid` core with exact-child and
   any-child selection plus `WNOHANG`. Preserve the existing wrapper's returned
   exit status. Add stopped/continued reporting when job control lands.
6. Child exit publishes status and completes the matching parent wait atomically
   with the zombie transition. Parent death cancels its wait and follows the
   existing orphan-reap rules. Reaping still waits for safe stack/resource
   handoff.

Verification gate:

- A waiting parent becomes `THREAD_BLOCKED` and consumes no scheduler turns until
  exit, signal, or timeout.
- Exit-before-wait, wait-before-exit, any-child ordering, two-child races,
  signal-vs-exit, timeout-vs-signal, kill, orphaning, and event destruction have no
  lost or duplicate wakeups.
- Host race tests and repeated 1/4/8-vCPU QEMU lifecycle tests prove one status is
  reaped once and accounting returns to baseline.

### Milestone C5: Close-on-exec

Status: closed on 2026-08-11. Implementation and focused tests are recorded in
`38814b7`. Handle entries now carry process-local flags independently of rights;
syscalls 48 and 49 read and replace the frozen flag mask without requiring an
object right. Fork copies flags, while duplication, attenuation, and ordinary
IPC transfer create receiver-local entries with flags clear. Successful exec
atomically detaches every `CLOEXEC` entry, advances its generation, and publishes
the prepared replacement address space under the capability lock. TTBR0 changes
with local IRQs masked after that lock is dropped, and event notifications plus
last-reference destructors run afterward. Failed image preparation does not
touch the handle table. libsilt and TCC file adapters mark transient handles
close-on-exec and now release their process-local handle slots on normal close.

The closure gate passed the warning-clean production build followed by an
immediate no-op build, all 19 native host suites, all four sanitizer fuzz domains
at 5,000 inputs each, and reproducible comparison of all 89 shipped artifacts.
Fresh-media production QEMU suites passed at 1, 4, and 8 vCPUs (56/56, 59/59,
and 63/63 checks), followed by a second consecutive clean full 8-vCPU run. The
allocation-failure kernel passed 14/14, 17/17, and 21/21 checks at the same CPU
counts. Host coverage checks flag validation, rights independence, fork
inheritance, transfer and duplicate clearing, atomic multi-handle detach, event
notification, generation reuse, last-close destruction, and separately retained
mapping references. The EL0 exec helper observes a stale flagged token and an
unchanged usable unflagged token after success; invalid ELF plus injected VMA and
page-table preparation failures preserve both handles and flags, and a live SHM
mapping survives explicit closure of its originating handle. Item C remains
open; C6 is next and retains its documented Item B/pager entry dependency.

Production work:

1. Add handle flags separate from capability rights; begin with
   `HANDLE_FLAG_CLOEXEC`. Flags do not grant authority and must be covered by the
   capability lock.
2. Add get/set-handle-flags operations. Fork clones flags. Ordinary IPC transfer
   clears close-on-exec unless the receiving operation explicitly requests it.
3. Successful exec closes flagged handles only after the replacement image is
   fully prepared and the commit point is reached. Failed exec changes no handle,
   generation, reference count, or flag.
4. Collect objects to destroy under the capability lock and run last-reference
   destructors outside it. Do not allow closing a handle to invalidate an SHM/VMA
   mapping that holds its own object reference.
5. Update libsilt/TCC adapters so internal transient executable/file handles are
   close-on-exec by default.

Verification gate:

- An exec helper proves flagged handles are stale and unflagged handles retain the
  same opaque value and rights after successful exec.
- Invalid executable, OOM, and address-space preparation failures preserve all
  handles and flags.
- Last-close destruction, fork inheritance, transfer behavior, generation reuse,
  and SHM mapping lifetime pass host and EL0 tests.

### Milestone C6: Pager-backed memory objects and page cache

C6a froze the versioned pager/VMO contract and allocated object types 35-37 and
syscalls 58-65. The first production object is a typed anonymous
`VmObject` with immutable identity, page-aligned size, maximum protection, and
query ABI. EL0 coverage proves creation, query, explicit refusal of object-backed
`mmap`, and last-handle destruction.

C6b implements `PAGER_CREATE` and the typed `Pager` administration object. The
syscall accepts only the caller's currently bound service port with administrative
authority, retains the exact service domain and port, snapshots the nonzero port
generation, applies the frozen cache-page bound, and publishes no transfer right.
The query ABI exposes only immutable Pager identity/generation, the cache limit,
and zero initial counters. Invalid limits/flags, wrong query sizes, and a real
service transfer attempt fail before widening authority; last close releases both
retained service references. The warning-clean build and all 28 host tests pass.
Canonical 1/4/8-vCPU QEMU suites pass 62/65/69 checks, including two consecutive
clean 69-check SMP-8 runs.

C6c implements `VMO_CREATE_PAGER` and the real `PagerFile` handoff. NevFS derives
the create record from its stable volume/object/generation identity, rounds the
authorized byte extent to the v1 page boundary, applies the read/execute ceiling,
and transfers the resulting VMO capability to its consumer. EL1 validates the
typed Pager authority, exact record, generation, stable identity, bounds, flags,
and W^X before publication. The VMO retains its Pager independently of both
handles; stale-generation and allocation failures restore the exact Pager
reference baseline. Production EL0 checks query the transferred object and prove
that object-backed `mmap` is still explicitly unsupported. The warning-clean
build and all 28 host tests pass. Canonical 1/4/8-vCPU QEMU suites pass 63/66/70
checks, including two consecutive clean 70-check SMP-8 runs.

C6d implements the internal typed `FrameGrant` lifecycle required before fault
cookies can be published. Creation binds one unique grant to the exact Pager,
VMO identity/generation, page index, and nonzero future cookie; allocates and
zeroes one kernel-owned frame; and retains both authority objects. A raw,
unpublished grant does not itself charge an in-flight request. `QUERY` exposes
only immutable identity.
`MAP` creates at most one wired, read/write, non-executable, non-inheritable,
reserved pager mapping per service thread, charged to pinned-page quota;
ordinary `munmap` and `mprotect` cannot alter it. `UNMAP`, exec, process teardown,
quota rejection, metadata/frame/page-table OOM, and last release restore exact
VMA, quota, PMM reference/pin, object-reference, and Pager counter baselines.
All 29 host tests pass. The production QEMU totals remain 63/66/70 because no
fault request or grant is yet published to EL0.

C6e implements the bounded internal pager-request state machine. A request
reserves its exact VMO identity/generation/page key and Pager in-flight charge
before allocating one grant, preventing a concurrent duplicate from allocating
a second frame. Active duplicates receive snapshots of the same monotonic
nonzero cookie and grant. Metadata/frame OOM and stale revalidation roll back the
reservation exactly; request and snapshot bounds fail closed. The internal
terminal-failure path accepts only the frozen error set, revokes an exact wired
mapping and owned frame, releases the request charge once, rejects cookie reuse,
and defers record destruction until all snapshots drain. Failed mapped-thread
validation restores both request and grant to active state. Controlled pthread
coverage repeats the concurrent `PREPARING` collision twenty times without a
duplicate allocation. The warning-clean build, all 29 host suites, and all eight
sanitizer-backed fuzz domains pass. Canonical QEMU regression passes 63/66/70
checks at 1/4/8 vCPUs, including two consecutive clean 70-check SMP-8 runs; the
totals are unchanged because fault waiters, service delivery, grant publication,
and supply commit are not wired.

C6f implements bounded internal fault-waiter ownership on top of the C6e
request state machine. Each FIFO waiter retains the exact scheduler thread and
address space, snapshots its virtual page, access, VMO generation, and page
index, and owns one request borrow until cancellation or terminal completion.
Same-thread duplication, the 64-waiter bound, metadata OOM, closed address
spaces, dying threads, and reference overflow fail without changing the FIFO or
pin baselines. Terminal draining returns the frozen failure status in FIFO order
and keeps request metadata alive through the final waiter. Last-waiter removal
atomically claims and cancels the active request, preventing a new waiter from
joining between unlink and cancellation. This remains an internal lifetime
layer: it does not yet register a scheduler wait reason, block or wake a faulting
thread, validate a live pager-backed VMA, or publish the request/grant to EL0.
The focused concurrency and waiter-lifetime test passes twenty consecutive runs;
the warning-clean build, all 29 host suites, and all eight sanitizer-backed fuzz
domains pass. Canonical QEMU regression remains 63/66/70 checks at 1/4/8 vCPUs,
including two consecutive clean 70-check SMP-8 runs.

C6g attaches the C6f waiter to an exact scheduler-owned pager wait. Admission
links the FIFO record and installs `BLOCK_REASON_PAGER` while the Pager and
scheduler locks still serialize the transaction. A separate scheduler reference,
transferred to deferred cancellation when the wait is detached, makes completion
versus signal/stop teardown safe: terminal failure clears only the matching wait,
queues `SIGBUS`, and releases every waiter, thread, address-space, request, frame,
and quota owner exactly once. Cancellation detaches under the scheduler lock and
unlinks under the Pager lock only after that lock is released, preserving the
global lock order. Controlled pthread coverage races terminal wake against
scheduler cancellation twenty times per focused run and accepts only the two
valid one-owner outcomes. This is still an internal pre-publication seam: no
production VMA fault reaches it, pager requests/grants are not delivered to EL0,
and pager-death or mapped-grant cancellation remains unimplemented. The focused
test passes twenty consecutive executions (400 controlled races); the
warning-clean build, all 29 host suites, and all eight sanitizer-backed fuzz
domains pass. Canonical QEMU regression remains 63/66/70 checks at 1/4/8 vCPUs,
including two consecutive clean 70-check SMP-8 runs.

C6h implements reply-decoupled kernel-to-pager request delivery. A one-shot
publication claim queues the exact versioned fault record against the Pager's
retained service-port generation. The service receives a rights-attenuated,
nontransferable FrameGrant under a receiver-local handle; that handle survives
reply because reply acknowledges delivery rather than completing the cookie or
waking waiters. Queue failure, binding teardown, and last-waiter cancellation
remove the exact call, revoke through the pinned mapped owner or dying-thread
external-map reaper, terminalize the request, and drain waiters with `SIGBUS`.
Receive commits the
invocation and received-handle ownership under the port lock so cancellation
cannot strand a handle between dispatch and publication. Focused host coverage
proves exact single publication, durable grant identity, reply decoupling, and
delivery-failure teardown. The warning-clean build, all 29 host suites, and all
eight sanitizer-backed fuzz domains pass. Canonical QEMU regression remains
63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean 70-check SMP-8
runs.

C6i implements the authorized terminal half of request completion. Syscall 62
requires a typed Pager handle with `ADMIN`, validates its reserved register and
the frozen terminal-status set, consumes one live cookie, revokes its exact
grant, releases the in-flight charge, and drains all FIFO waiters with `SIGBUS`.
Invalid inputs preserve the active request and repeat completion is `STALE`.
The real FSD startup probe verifies wrong-handle, zero-cookie, invalid-status,
and unknown-cookie rejection through the production ABI; focused host coverage
also proves successful one-shot completion and exact thread, address-space,
frame, request, and quota release. The focused test passes twenty consecutive
executions; the warning-clean build, all 29 host suites, and all eight
sanitizer-backed fuzz domains pass. Canonical QEMU regression passes 63/66/70
checks at 1/4/8 vCPUs, including two consecutive clean 70-check SMP-8 runs.

C6j adds the missing EL0-return commit point for a terminal pager wake. Pager
completion marks `SIGBUS` as a synchronous pending signal; synchronous traps,
IRQ switches, scheduler start/idle, and fatal-thread handoffs all pass their
selected frame through one checkpoint before `eret`. An installed unblocked
handler receives the signal and `SIGRETURN` continues after the failed AArch64
instruction. Default, ignored, blocked, and nested synchronous outcomes
terminate without resuming the fault frame. EL1 returns are untouched, and a
safe reaper point protects consecutive fatal handoffs. Focused host coverage
separates synchronous and ordinary signal-PC behavior and exercises every
terminal disposition. The signal-return and pager lifecycle suites pass twenty
consecutive executions; the warning-clean build, all 30 host suites, and all
eight sanitizer-backed fuzz domains pass. Canonical QEMU regression passes
63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean 70-check SMP-8
runs.

C6k publishes pager-backed file VMAs without making their page faults live yet.
`mmap` requires the typed VMO and read authority, intersects immutable object
protection with write/execute-map rights, validates the full rounded extent, and
permits private or read-only shared mappings while writable shared mappings stay
unsupported. A mapping-level owner retains the VMO independently of its handle;
partial unmap and fork retain exact derived-VMA references, while failed
publication, handle close, child exec, parent unmap, and address-space teardown
release them exactly once. Last release defers VMO destruction until after the
VM lock is dropped. The production EL0 probe closes its VMO handle before fork,
execs the child without touching the inherited VMA, and then unmaps the parent.
The fault resolver still rejects `VM_AREA_VM_OBJECT` without enqueueing pager
work, preserving a fail-closed boundary for C6l. The focused lifecycle suite
passes twenty consecutive executions; the warning-clean build, all 30 host
suites, and all eight sanitizer-backed fuzz domains pass. Canonical clean-media
QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including two
consecutive clean 70-check SMP-8 runs.

C6l makes those missing-page faults live through the terminal half of the pager
protocol. The lower-EL trap path pins and snapshots the exact VMA backing,
object, page index, access, and address space, drops the VM lock, creates or
coalesces the request, revalidates the unchanged missing mapping, then links the
waiter before one-shot delivery. The scheduler either switches the blocked
fault or observes a concurrent terminal wake and returns through the synchronous
signal checkpoint. The service receives a queryable, rights-attenuated,
nontransferable FrameGrant; NevFS validates the record/grant tuple and uses
`PAGER_FAIL(IO)` because successful supply is not implemented yet. Invalid
service replies terminalize delivery instead of acknowledging and stranding the
waiter. The production EL0 probe closes the VMO handle, faults the retained VMA,
observes exactly one synchronous `SIGBUS`, and then proves fork/exec/unmap
lifecycle remains intact. Direct same-domain pager recursion fails before
request creation; dependency-chain recursion remains open. The focused pager
lifecycle suite passes twenty consecutive executions; the warning-clean build,
all 30 host suites, and all eight sanitizer-backed fuzz domains pass. Canonical
clean-media QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including
two consecutive clean 70-check SMP-8 runs.

C6m implements successful clean-page supply and bounded kernel residency.
`PAGER_SUPPLY` requires the caller's typed Pager administration authority and
the exact writable FrameGrant handle for the live cookie. Commit removes the
wired pager mapping, transfers the grant's PMM owner into a generation-qualified
VMO page record, zeroes a short final page, installs read-only or read/execute
object-backed leaves for every still-valid waiter, consumes the receiver-local
grant handle, and wakes without a signal. Mapping failure rolls back every leaf,
frame, request, waiter, and charge before waking with `SIGBUS`. Resident plus
in-flight pages share the Pager's hard cache bound; last VMO destruction releases
the cache owner and charge. Later faults revalidate and map the resident frame
without another service request. NevFS now maps the grant, reads the requested
`bin/true` extent through blockd, and supplies the exact valid byte count. The
production probe maps the VMO twice, closes its handle, observes ELF bytes from
the first supply and the second mapping's cache hit, then preserves fork/exec and
both-unmap lifecycle. Focused coverage also forces PTE publication failure and
proves exact rollback. The focused pager lifecycle suite passes twenty
consecutive executions; the warning-clean build, all 30 host suites, and all
eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression
passes 63/66/70 checks at 1/4/8 vCPUs, including two consecutive clean 70-check
SMP-8 runs.

At the C6m boundary, cache eviction/invalidation, dirty/writeback coherence,
dependency-chain recursion detection, and demand paging an executed instruction
stream remained C6 work. The block-backed NevFS supply was not yet a
policy-bearing EL0 page cache, and syscalls 63-65 remained transactionally
`NOT_SUPPORTED`; C6n advances the clean invalidation portion below.

C6n implements generation-qualified clean-unused invalidation through the
`VMO_INVALIDATE` syscall's `PAGER_INVALIDATE_DISCARD_CLEAN` mode. The operation
requires an explicit VMO `ADMIN` capability, a nonempty page-aligned range, zero
`new_size`, and the exact current generation. It rejects the whole transaction
with `BUSY` if any selected page has a PTE/reference, PMM pin, or live pager
request. Commit detaches every selected residency record and decrements the
VMO/Pager charges under their ordered locks, then releases frames and metadata
outside the locks; stale, malformed, busy, and already-empty cases preserve
exact baselines. The production probe retains a rights-bounded administrative
duplicate after closing the originating VMO handle, proves invalidation is busy
while either mapping exists, unmaps both, discards the clean page, observes zero
resident pages, and verifies the next mapping performs a fresh NevFS/blockd
refill with identical ELF bytes before the existing lifecycle teardown. Focused
coverage also proves pinned-frame refusal and idempotent empty-range discard.
The focused pager lifecycle suite passes twenty consecutive executions; the
warning-clean build, all 30 host suites, and all eight sanitizer-backed fuzz
domains pass. Canonical clean-media QEMU regression passes 63/66/70 checks at
1/4/8 vCPUs, including two consecutive clean 70-check SMP-8 runs.

C6o implements ADMIN-authorized aligned shrink truncate for `RESIZABLE`
pager-backed VMOs. The call names the exact old generation and removed suffix.
Preparation lifecycle-pins live address spaces, inventories every affected PTE,
requires clean suffix frames to have only their cache and inventoried mapping
references, and rejects preparing/terminating requests without mutation. Commit
retags prefix residency and active prefix requests, removes suffix PTEs with
ASID-qualified invalidation, publishes the new size and generation once,
detaches suffix cache charges, and only then revokes beyond-EOF grants and wakes
their waiters with `SIGBUS`. The production probe supplies both the first and
last pages of the three-page `bin/true` VMO, truncates the mapped last page,
keeps the mapped prefix byte-identical, rejects a new mapping at the new EOF,
then preserves the C6n clean-discard/refill lifecycle under the new generation.
Focused coverage additionally proves non-resizable, stale, malformed, and
pinned rollback, exact mapped-frame release, suffix-request cancellation, and
atomic retagging of a surviving prefix request. The focused pager lifecycle suite
passes twenty consecutive executions; the warning-clean build, all 30 host
suites, and all eight sanitizer-backed fuzz domains pass. Canonical clean-media
QEMU regression passes 63/66/70 checks at 1/4/8 vCPUs, including two consecutive
clean 70-check SMP-8 runs.

C6p enables writable `MAP_SHARED` pager-backed mappings through a first-write
permission trap. Supplied and cache-hit pages remain read-only until that trap
reserves the page's next nonzero pending dirty generation under the VMO lock,
drops kernel locks to enqueue one kernel-origin `DIRTY` request to the bound
pager service, then commits the generation and accounts the page once. The
fixed fault record carries the dirty generation in
`fault_cookie`, transfers no FrameGrant, and uses the immutable Pager service-port
generation for delivery. A later write fault on another mapping observes the
existing generation, remaps that leaf writable with ASID-qualified invalidation,
and emits no duplicate notification. Delivery failure is retained on the exact
dirty page for the later writeback boundary. `VmObject.QUERY` exposes
`dirty_pages`; clean discard and dirty-suffix truncate reject the page with
`BUSY`. The production NevFS probe creates a read/write PagerFile for its durable
overlay, supplies the first page, performs two writes through one shared mapping,
observes one dirty page and one generation-qualified EL0 notification, unmaps,
and proves clean discard still refuses the dirty page. The warning-clean build,
all 30 host suites, and all eight sanitizer-backed fuzz domains pass. Canonical
clean-media QEMU regression passes 65/68/72 checks at 1/4/8 vCPUs, including two
consecutive clean 72-check SMP-8 runs.

C6q implements a one-page asynchronous `MSYNC` transaction. EL1 write-protects
every shared writable mapping before moving the exact dirty generation into an
in-flight writeback record, transfers a read-only resident FrameGrant in the
fixed `WRITEBACK` request, and accepts `PAGER_MARK_CLEAN` only for that exact
object/page/generation after the provider's journal and flush ordering. A
concurrent write retains a newer dirty generation; failed delivery, provider
failure, or a reply without mark-clean restores dirty state and records I/O
failure. The production NevFS probe persists `C6`, observes zero dirty pages,
discards the clean frame, refills the same bytes, and survives provider/vfsd
restart. Focused host coverage fixes the read-only grant ABI and proves it cannot
transfer frame ownership. The warning-clean build, all 30 host suites, and all
eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression
passes 67/70/74 checks at 1/4/8 vCPUs, including two consecutive clean 74-check
SMP-8 runs.

C6r adds synchronous one-page `MSYNC` with an absolute deadline. A writeback
record owns a terminal event that retains the exact `OK` or `IO` result for
blocked and racing late waiters. Timeout unlinks only the caller and leaves the
provider transaction live. Failed generations remain dirty, later synchronous
calls return `IO`, and an explicit asynchronous retry may clear the error.
Public completion binds the immutable FrameGrant ID, while a kernel-private
monotonic attempt ID prevents either a duplicate completion or an old service
reply from failing a new retry of the same public dirty generation. The NevFS
probe delays `T6` to
prove timeout plus join, injects one `E6` durability failure and observes `IO`,
retries it, then synchronously persists `S6` through discard, refill, and
provider/vfsd restart. The warning-clean build, all 30 host suites, and all eight
sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression passes
69/72/76 checks at 1/4/8 vCPUs, including two consecutive clean 76-check SMP-8
runs.

C6s implements synchronous `MSYNC` batches of two through eight pages within one
shared writable VMA and pager-backed VMO. It preallocates and revalidates the
whole range before atomically publishing new per-page writeback records, joins
already-active pages without duplicate delivery, and waits on one retained
aggregate event. A page-level failure makes the range result `IO`; timeout
removes only the caller. The production NevFS journal now carries a real
two-page file: both distinct dirty pages survive invalid-range rollback, bounded
batch timeout plus join, clean discard/refill, and provider/vfsd restart. The
warning-clean build, all 30 host suites, and all eight sanitizer-backed fuzz
domains pass. Canonical clean-media QEMU regression passes 70/73/77 checks at
1/4/8 vCPUs, including two consecutive clean 77-check SMP-8 runs.

C6t implements synchronous `MSYNC | INVALIDATE` across the same bounded
one-to-eight-page range. Its aggregate completion runs clean eviction only after
every exact writeback generation succeeds, removes all matching live PTEs while
preserving VMAs, and returns only after the range is nonresident. I/O failure or
new dirtiness preserves residency; timeout leaves the admitted transaction and
eventual eviction live. The production one-page and two-page probes observe zero
dirty/resident pages and refault byte-identical persisted data through their
original mappings. The warning-clean build, all 30 host suites, and all eight
sanitizer-backed fuzz domains pass. Canonical clean-media QEMU regression passes
71/74/78 checks at 1/4/8 vCPUs, including two consecutive clean 78-check SMP-8
runs.

C6u extends `NEVA_MSYNC_ASYNC` to two-through-eight-page ranges through the C6s
atomic batch admission path. The caller drops its aggregate observation reference
after publication while record-attached members own the batch to terminal
completion. Already-active pages join without duplicate delivery, later failures
remain observable to synchronous callers, and async calls can explicitly retry
retained I/O errors. The production probe returns while delayed page-one
writeback remains dirty, then joins, invalidates, and refaults durable `A0`/`A1`.
The warning-clean build, all 30 host suites, and all eight sanitizer-backed fuzz
domains pass. Canonical clean-media QEMU regression passes 72/75/79 checks at
1/4/8 vCPUs, including two consecutive clean 79-check SMP-8 runs.

A later SMP-8 follow-up found that reusable ServicePort storage slots could
dispatch a newer `WRITEBACK` before its older `DIRTY` notification. Queued calls
now carry a nonzero monotonic admission sequence and receive selects the oldest
admission independently of slot index. Focused host coverage reproduces the
lower-slot reuse pattern, and the full 82-check SMP-8 suite passes ten
consecutive stress runs after the fix.

C6v implements allocation-free dependency-cycle detection over at most
`NEVA_MAX_THREADS` active pager-service edges. Dispatch records the source pager
identity on the servicing thread; a missing target page is admitted only when
the proposed source-to-target edge cannot reach its source. Terminal wake,
cancellation, and rollback release the thread-owned edge. Focused host coverage
proves multi-hop/direct rejection and edge cleanup/reuse; the full QEMU matrix
regresses the integrated dispatch and lifecycle paths without claiming an
executed cross-provider cycle. The warning-clean build, all 31 host suites, and
all eight sanitizer-backed fuzz domains pass. Canonical clean-media QEMU
regression remains 72/75/79 checks at 1/4/8 vCPUs, including two consecutive
clean 79-check SMP-8 runs.

C6w completes executed-instruction demand paging. Executable page supply performs
ARM64 data-to-instruction cache maintenance before publishing any RX leaf, and a
production child takes a genuine execute-class translation fault, receives one
NevFS-backed page, resumes at the supplied instruction, and returns the expected
sentinel. Canonical regression passes 73/76/80 checks at 1/4/8 vCPUs.

C6x completes deterministic EL0 victim selection and closes C6. Fsd owns a
dedicated two-page cache keyed by stable filesystem/object identity, backing
generation, and page index. It retains one bounded canonical VMO authority per
backing entry so separate opens reuse the same clean residency, assigns monotonic
FIFO sequence numbers, and asks EL1 to invalidate the oldest clean candidate
before admitting a miss over quota. Dirty entries are protected, `BUSY` victims
are skipped, and a full non-evictable cache fails the fault with `NO_MEMORY`.
Append-only Pager and PagerFile queries expose hit, miss, invalidation, policy-
eviction, and busy-victim counters. The production probe proves cross-mapping
hits, a real FIFO eviction, the two-page bound, and the existing writable
coherence path. Pager delivery payloads are borrowed only until the terminal
`PAGER_SUPPLY`/`PAGER_FAIL` call; the provider snapshots the stable identity
needed for its bookkeeping before that call. Syscall 63 implements clean discard
and aligned shrink truncate; syscalls 64-65 implement the bounded C6q-C6u
writeback boundary. C7 is the next Item C milestone.

The Item B dependency is satisfied: the B5/B6 service boundary provides stable
EL0 `PagerFile` entries, and B9 removed the transitional in-kernel VFS from the
production kernel. C6 must not reintroduce a fault-path dependency on paths or
EL1 filesystem policy.

Production work:

1. Add a typed `VmObject` capability for sparse, page-indexed backing. Anonymous
   shared objects are kernel-backed; file objects carry an authorized pager
   endpoint and immutable object identity, size, and maximum protection.
2. Expose pager operations to create an object, supply/fail a page for a fault
   cookie, dirty/clean a page, invalidate/truncate a range, and destroy the object.
   Supplying a page must transfer or grant a frame capability; raw physical
   addresses never cross EL0.
3. On a missing pager page, pin the address space and VMA, enqueue one request per
   `(object, page_index)`, block all duplicate faulting threads on that request,
   and drop kernel locks before IPC. Pager death, request cancellation, unmap,
   exec, and process death must release every waiter and reference.
4. Require pager processes to use wired, quota-bounded bootstrap mappings for
   their fault-service path so the pager cannot recursively fault on the same
   pager. Detect and fail recursive/self-dependent faults.
5. Implement the page cache in the EL0 filesystem service, keyed by stable
   filesystem/object identity plus generation and page index, never by pathname.
   Bound it by a dedicated cache quota and use deterministic clean-page eviction.
6. First ship read-only and `MAP_PRIVATE` file mappings. Then add `MAP_SHARED`
   writable pages, dirty notification, explicit `msync`, writeback ordering,
   truncate invalidation, and error propagation. Do not declare the page cache
   complete while writable coherence is unspecified.
7. Change spawn/exec loading in a later substep to map validated ELF segments from
   an executable pager object instead of retaining a complete kernel heap buffer.
   Preserve the current full ELF validation transaction and static `ET_EXEC`/W^X
   rules; demand loading must not validate headers piecemeal after publication.

Pager data flow:

```text
EL0 access -> EL1 translation fault -> VMA + access validation
          -> coalesced pager request -> EL0 filesystem/page-cache service
          -> block read into granted frame -> supply(cookie, frame capability)
          -> EL1 revalidates VMA/object/generation -> installs PTE -> retry EL0 PC
```

Verification gate:

- Two mappings of the same file page generate one read and observe the same clean
  cache frame. Private writes diverge; shared writes become dirty and survive
  `msync`/remap.
- Short read, I/O error, pager death/restart, truncate while faulting, invalid or
  reused fault cookie, wrong object/frame capability, recursive pager fault,
  unmap/exec while waiting, and cache eviction all fail closed.
- Executable mappings cannot gain write permission and a stale executable object
  cannot silently map different file contents under the same identity.
- Cache limits, hit/miss/eviction counters, PMM references, and dirty writeback are
  verified through real filesystem-service and QEMU block-device paths.

### Milestone C7: Process groups, sessions, and job-control signals

Status: closed on 2026-08-15. The complete version-1 process and job-control
mechanism contract is frozen in
`docs/architecture/item-c-process-job-control-contracts.md`. C7 implements
capability-selected wait, typed JobControl and ProcessGroup objects,
transactional membership, atomic group signal transitions, exact bounded
stop/continue/exit reports, and state events. Fork inherits the exact membership,
suspended spawn attaches before first execution, exec preserves membership, and
exit detaches it. Initd retains the JobControl and manager ServicePort so a
replacement sessiond can enumerate query-only identities, recover only the
generation-matched group authority, rebind the next service generation, and
continue serving the Remote capability already held by the live shell. Libsilt
publishes the documented process-group/session subset without numeric authority.
The closure gate passes the warning-clean build, all 32 host suites, all eight
sanitizer-backed fuzz domains, reproducibility across 106 artifacts, canonical
QEMU at 1/4/8 vCPUs with 80/83/87 checks, two consecutive clean SMP-8 runs, and
the injected VM rollback matrix at 1/4/8 vCPUs. Production coverage includes
rights/stale/forged rejection, exact FIFO saturation and ordering, blocked-wait
stop restoration, fork/exec preservation, manager failure/reconstruction, and
post-restart calls through the pre-existing Remote capability.

Production work:

1. Introduce stable process capabilities rather than extending ambient PID
   authority. PID remains display/legacy metadata; wait, signal, inspect, and
   membership operations validate a process or group capability.
2. Add process-group objects with unforgeable membership and signal authority.
   The EL0 process manager owns create/join/remove policy and delegates only a
   signal-only group capability to the controlling TTY.
3. Store session/PGID metadata in the EL0 process manager. EL1 stores only the
   membership links and capability checks needed for atomic group signalling and
   teardown. Membership changes and group signal delivery share a race-safe
   protocol.
4. Extend signals with `SIGCHLD`, `SIGCONT`, `SIGSTOP`, `SIGTSTP`, `SIGTTIN`, and
   `SIGTTOU`; add `THREAD_STOPPED`. `SIGKILL` and `SIGSTOP` remain uncatchable;
   `SIGCONT` resumes atomically. Wait reports exit, stop, and continue exactly
   once according to options.
5. Implement POSIX-subset `getpgrp`, `setpgid`, `setsid`, `killpg`, and group/session
   queries in libsilt through the process manager. Document all deliberate POSIX
   omissions.
6. Define parent/child inheritance: fork inherits session and group; spawn follows
   the parent unless the process manager requests a new group; exec preserves both;
   exit removes membership and notifies the manager.

Verification gate:

- Cross-session joins, arbitrary group creation, forged IDs, unauthorized group
  signals, and mutation after leader/session constraints are rejected.
- Stop/continue/exit state transitions race safely with wait, kill, exec, and
  orphaning on SMP.
- A process-manager restart reconstructs or is regranted the authoritative live
  membership set without granting extra signal authority.

### Milestone C8: EL0 TTY/PTY and shell integration

Status: closed on 2026-08-15. The production implementation and version-1
contract are complete. The normative ABI, ownership boundary, queue/event
semantics, foreground authority, teardown rules, and closure matrix are in
`docs/architecture/item-c-tty-pty-contracts.md`.

Implemented production boundary:

1. Typed TTY endpoint contracts transport authority while line discipline runs in EL0
   `ttyd`. Provide blocking read/write, canonical and raw modes, echo, erase/kill,
   EOF, window size, hangup, and bounded input/output queues.
2. The early UART/input provider and GUI terminal connect to TTY service endpoints.
   Replace `IpcConsole` PID binding with endpoint capabilities and peer-death
   handling; no proxy stores an ambient server PID.
3. Bounded PTY master/slave pairs give the emulator the master while the shell
   and children inherit the slave as their standard terminal handle. libsilt maps
   stdin/stdout/stderr behavior onto this capability while retaining an early
   console fallback for bootstrap failures.
4. The TTY service tracks controlling session and foreground process-group
   capability. It sends `SIGINT`, `SIGTSTP`, and hangup through delegated group
   authority and applies background read/write rules without root identity.
5. Event-backed blocking reads replace console `GETC` polling and 8 ms sleeps.
   Bounded shell job records implement `jobs`, `fg`, `bg`, foreground wait, and `&`
   handling. Pipelines and general file-descriptor duplication are a separate
   follow-up unless explicitly added to Item C.
6. Fixed queues return atomic backpressure. A dead reader/writer, terminal emulator,
   TTY service, or foreground group must wake blocked peers with a terminal error;
   it must not leave an IPC call or event wait stuck.

Completed verification gate:

- Automated PTY tests cover canonical editing, raw input, EOF, echo, queue
  backpressure, window size, hangup, and service death.
- Behavior-level QEMU tests run a foreground and background job, deliver `^C` and
  `^Z`, use `jobs`/`fg`/`bg`, reject background terminal reads as specified, and
  return terminal control to the shell.
- Both UART and GUI terminal paths are exercised; log output or endpoint
  registration alone is not accepted as rendered/interactive TTY evidence.

### Milestone C9: Integration, performance, and audit closure

Status: complete, 2026-08-15. Direct evidence is recorded in `AUDIT.md`.

1. [x] Remove superseded eager-fork, polling-wait, console polling, and
   whole-executable-buffer paths only after their replacements pass. The C1 SHM
   bump allocator has already been removed after its common-allocator gates passed.
2. [x] Update `AGENTS.md`, syscall tables, public headers, and architecture ledgers to
   describe the implemented contracts, not planned behavior.
3. [x] Add counters for minor/COW/pager faults, resident/committed pages, quota rejects,
   page-cache hit/miss/eviction/writeback, event wake reasons, and TTY queue drops.
   Expose counters without kernel or physical addresses.
4. [x] Benchmark eager versus COW fork, anonymous first-touch, cache hit/miss, pager
   round trips, wait/event wake latency, and TTY throughput. Record QEMU-relative
   results separately from any hardware claim.
5. [x] Run the full release gate below. Mark Item C complete in `AUDIT.md` only after
   every acceptance criterion has direct evidence.

## Cross-cutting failure and teardown rules

- `munmap`, exec, and exit cancel page faults before releasing their VMAs, backing
  objects, frames, or address-space lifetime pin.
- Pager/event/TTY/process-manager death wakes every dependent thread; no wait may
  depend forever on a PID that can be recycled.
- A frame has one explicit owner plus mapping/pin references. COW, cache, SHM,
  pager, DMA, and IPC references remain distinct and are released exactly once.
- VMA metadata and PTEs never disagree after a public function returns. Debug host
  builds should provide `vm_check_invariants()` and compare every present user PTE
  with exactly one VMA and valid backing.
- All range changes are all-or-nothing at the syscall boundary. A late allocation,
  copy, pager, or shootdown failure cannot leave a partially changed range.
- No kernel lock is held across IPC, a blocking wait, object destruction, or a
  faultable userspace copy.
- Quota is charged before publication and released after the last owning
  reference. Counter underflow/overflow is a failed invariant, not a wrapped value.
- Guards, kernel apertures, and transport reservations cannot be removed or
  reprotected by ordinary process authority.

## Test and release matrix

Each milestone adds focused host and EL0 tests. Item C closure additionally
requires all of the following on the final tree:

1. Warning-clean cross-build with the pinned Arm GNU toolchain, followed by an
   immediate no-op incremental build.
2. All host suites, including new VM interval/model, PTE/fault decoder, wait/event,
   handle-flag, pager protocol, and job-control state-machine suites.
3. Sanitizer-backed fuzzing for mmap range arithmetic, VMA operation sequences,
   pager messages/cookies, and TTY control messages.
4. Full QEMU regression at 1, 4, and 8 vCPUs; run the 8-vCPU matrix twice. Preserve
   per-command output isolation and private copies of writable test media.
5. Dedicated long-running stress:
   - randomized map/protect/unmap/fork/exec/exit sequences;
   - concurrent COW faults and ASID rollover;
   - quota/OOM and every allocation-failure rollback point;
   - waiter/event/pager/TTY destruction races;
   - page-cache reclaim, dirty writeback, and filesystem I/O errors.
6. Exact before/after kernel-heap, PMM, object-reference, VMA-node, commit-charge,
   wait-queue, and pager-request baselines after every stress phase.
7. Real consumer checks: demand-paged executables, shared-file visibility and
   writeback, UART interactive job control, and GUI PTY job control.
8. Reproducible-build comparison and the existing fault-access, panic, filesystem
   corruption, page-ownership, hostile-pointer, capability, exec, and lifecycle
   gates.

Compile-only evidence is sufficient for documentation/ABI shape but not for VM,
SMP, pager, page-cache, wait, or TTY correctness.

## Suggested conventional commit sequence

Keep each change reviewable and leave the tree passing at every boundary:

1. `test(vm): add VMA model and fault-decoder coverage`
2. `refactor(vm): introduce transactional virtual memory areas`
3. `fix(mmu): make user mappings non-global and ASID-scoped`
4. `feat(vm): add guarded anonymous mappings and protection`
5. `feat(vm): add quotas and demand allocation`
6. `feat(vm): implement copy-on-write fork`
7. `feat(event): add capability-backed blocking events`
8. `fix(process): make child wait event-driven`
9. `feat(handle): add close-on-exec semantics`
10. `feat(vm): add pager-backed memory objects`
11. `feat(fs): add bounded userspace page cache`
12. `feat(process): add capability-backed job control`
13. `feat(tty): add userspace TTY and PTY services`
14. `test(audit): verify Item C release matrix`
15. `docs(audit): close virtual memory and process primitives`

If a commit implements only containment or an internal prerequisite, describe it
as such and do not remove Item C from the audit. Audit closure is the final commit,
after verification evidence is recorded.

## Explicit non-goals

The following are not required to close Item C unless a later design decision
adds them:

- swap, compressed memory, or optimistic overcommit;
- transparent huge pages;
- destructive `MAP_FIXED`;
- PIE/ASLR and a dynamic linker;
- multiple schedulable threads sharing one process address space;
- a complete POSIX file-descriptor layer, pipes, or shell pipelines;
- memory-mapped device access beyond existing explicitly delegated device/SHM
  capabilities;
- permanent filesystem, page-cache, process-manager, or TTY policy in EL1.

These exclusions do not weaken the required W^X, quota, fault recovery, COW,
file-backed mapping, writable cache coherence, blocking wait, job-control, or TTY
acceptance criteria above.
