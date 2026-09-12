# Item C Foundation Contracts

Status: frozen v1, 2026-08-09

Applies to: milestones C0 through C5 in
`docs/plans/item-c-vm-process-primitives.md`

## Decision and change control

This document freezes the contracts needed to implement the VM foundation,
anonymous mappings, demand allocation, copy-on-write fork, events and blocking
child wait, and close-on-exec handle flags. Numeric values and observable
semantics in this document are compatibility contracts.

A change to a numeric value, accepted input, result meaning, inheritance rule,
address boundary, or failure atomicity guarantee requires all of the following:

1. a new contract version in this document;
2. an explicit migration note for kernel and userspace callers;
3. compile-time ABI checks and behavior tests updated in the same change;
4. no reuse of a published syscall number, flag bit, status value, or object
   type value for a different meaning.

Internal structure layout, helper names, and algorithms are not ABI. They may
change if the observable rules and invariants below remain true.

The pager/VMO, process/job-control, and TTY/PTY wire protocols are frozen
separately as v1 in `item-c-pager-vmo-contracts.md`,
`item-c-process-job-control-contracts.md`, and
`item-c-tty-pty-contracts.md`. They are not frozen by this foundation document;
their versioned amendments govern milestones C6-C8.

## Canonical ABI source

The first implementation change creates one leaf public ABI header containing
the values in this document. Kernel dispatch includes it directly; the userspace
header either includes it or consumes a mechanically generated mirror. Handwritten
duplicate syscall tables are not permitted. Static assertions cover every public
numeric value in both build domains.

All new syscall results use a signed 64-bit interpretation of `x0`. A nonnegative
value is success where the call returns a value; a negative value is a
`NevaStatus`. Pointer-returning wrappers translate any negative result to
`MAP_FAILED`. Status-returning wrappers preserve the named status until a later
POSIX compatibility layer deliberately translates it.

```c
typedef enum {
    NEVA_STATUS_OK               = 0,
    NEVA_STATUS_INVALID_ARGUMENT = -1,
    NEVA_STATUS_NO_MEMORY        = -2,
    NEVA_STATUS_BAD_HANDLE       = -3,
    NEVA_STATUS_ACCESS_DENIED    = -4,
    NEVA_STATUS_ALREADY_EXISTS   = -5,
    NEVA_STATUS_NOT_FOUND        = -6,
    NEVA_STATUS_BUSY             = -7,
    NEVA_STATUS_WOULD_BLOCK      = -8,
    NEVA_STATUS_INTERRUPTED      = -9,
    NEVA_STATUS_TIMED_OUT        = -10,
    NEVA_STATUS_NOT_SUPPORTED    = -11,
    NEVA_STATUS_QUOTA_EXCEEDED   = -12,
    NEVA_STATUS_IO               = -13,
    NEVA_STATUS_PEER_CLOSED      = -14,
    NEVA_STATUS_OVERFLOW         = -15,
    NEVA_STATUS_CANCELLED        = -16,
    NEVA_STATUS_NO_CHILD         = -17,
    NEVA_STATUS_FAULT            = -18,
} NevaStatus;
```

The v1 syscall allocation is:

| Number | Name | Contract |
| ---: | --- | --- |
| 42 | `SYS_MMAP` | Create one mapping transaction. |
| 43 | `SYS_MUNMAP` | Remove an ordinary mapped range transactionally. |
| 44 | `SYS_MPROTECT` | Change current protection transactionally. |
| 45 | `SYS_EVENT_CREATE` | Create a typed counter event. |
| 46 | `SYS_EVENT_SIGNAL` | Add tokens to an event. |
| 47 | `SYS_EVENT_WAIT` | Consume one token or block. |
| 48 | `SYS_HANDLE_GET_FLAGS` | Read process-local handle flags. |
| 49 | `SYS_HANDLE_SET_FLAGS` | Replace process-local handle flags. |

Syscall 6 remains `SYS_WAIT`; v1 changes its implementation from polling to the
blocking contract below without allocating a second wait syscall number.

The existing object-type values zero through 14 remain unchanged. V1 allocates
`NEVA_OBJECT_EVENT = 15`. Values 16 and above remain unallocated; the deferred
VMO, process, process-group, and TTY contracts must allocate rather than infer
their object types.

## User virtual-address layout

All boundaries are 4 KiB aligned and ranges are half-open. `USER_MMAP_TOP` and
`USER_STACK_TOP` are exclusive. These values replace the legacy stack placement
at `0x7F000000`, which could collide with a sufficiently large identity-mapped
RAM aperture.

```c
#define USER_PAGE_SIZE          0x00001000ULL
#define USER_CODE_BASE          0x00010000ULL
#define USER_DEFAULT_BRK_RESERVE 0x00800000ULL
#define USER_IMAGE_LIMIT        0x037FF000ULL
#define USER_SHM_BASE           0x04000000ULL
#define USER_SHM_TOP            0x07C80000ULL
#define USER_IPCBUF_BASE        0x07C80000ULL
#define USER_SIGTRAMP_BASE      0x07D00000ULL
#define USER_ARGV_BASE          0x07D80000ULL
#define USER_TRAMPOLINE_BASE    0x07E00000ULL
#define USER_MMAP_BASE          0x10000000ULL
#define USER_MMAP_TOP           0x3F000000ULL
#define USER_STACK_GUARD_BASE   0x3FFEF000ULL
#define USER_STACK_BASE         0x3FFF0000ULL
#define USER_STACK_TOP          0x40000000ULL
```

| Range | Classification and rule |
| --- | --- |
| `[0, USER_CODE_BASE)` | Permanent null/low guard. It never has an EL0 PTE. |
| `[USER_CODE_BASE, USER_IMAGE_LIMIT)` | Static `ET_EXEC` image. The page-rounded ELF break may equal `USER_IMAGE_LIMIT`. |
| `[brk_base, brk_limit)` | Per-process heap reservation. `brk_limit = brk_base + USER_DEFAULT_BRK_RESERVE`; overflow or a result above `USER_SHM_BASE - USER_PAGE_SIZE` rejects the image. |
| `[brk_limit, brk_limit + USER_PAGE_SIZE)` | Permanent per-process heap guard. |
| `[USER_SHM_BASE, USER_SHM_TOP)` | Legacy SHM compatibility arena, allocated by the common VMA allocator with explicit no-inherit semantics. |
| `[USER_IPCBUF_BASE, USER_MMAP_BASE)` | Permanent transport reservation. Only the named IPC, signal trampoline, argv, and exit trampoline pages may receive their typed internal mappings. |
| `[USER_MMAP_BASE, USER_MMAP_TOP)` | Ordinary anonymous and pager-backed mapping arena, allocated top-down. |
| `[USER_MMAP_TOP, USER_STACK_GUARD_BASE)` | Permanent gap separating ordinary mappings from the stack and RAM aperture. |
| `[USER_STACK_GUARD_BASE, USER_STACK_BASE)` | Permanent stack guard with no PTE. |
| `[USER_STACK_BASE, USER_STACK_TOP)` | Fixed 64 KiB stack VMA. |
| `[USER_STACK_TOP, MMU_USER_VA_TOP]` | Excluded from user VMA operations; includes the RAM identity aperture, MMIO, and kernel mappings. |

The ELF validator rejects any load segment whose page-rounded end is above
`USER_IMAGE_LIMIT`. It also validates the complete default heap reservation and
guard before publishing the image. The VMA/layout classifier, not the absence of
a PTE, decides whether an address range is available.

Compile-time assertions prove the ordering above, the 64 KiB stack size, the
one-page guards, and that the ordinary arena ends below the QEMU RAM base at
`0x40000000`.

## Mapping and protection ABI

```c
typedef enum {
    VM_PROT_NONE  = 0,
    VM_PROT_READ  = 1U << 0,
    VM_PROT_WRITE = 1U << 1,
    VM_PROT_EXEC  = 1U << 2,
} VmProt;

typedef enum {
    VM_MAP_PRIVATE         = 1U << 0,
    VM_MAP_SHARED          = 1U << 1,
    VM_MAP_ANONYMOUS       = 1U << 2,
    VM_MAP_FIXED_NOREPLACE = 1U << 3,
    VM_MAP_INHERIT         = 1U << 4,
    VM_MAP_DONTFORK        = 1U << 5,
} VmMapFlags;
```

Exactly one of `VM_MAP_PRIVATE` and `VM_MAP_SHARED`, and exactly one of
`VM_MAP_INHERIT` and `VM_MAP_DONTFORK`, is required. Unknown protection or map
bits are invalid. `WRITE` requires `READ`; `EXEC` requires `READ`; `WRITE|EXEC`
is always denied.

The raw register ABI is:

```text
MMAP:     x0=hint, x1=length, x2=prot, x3=flags, x4=object, x5=offset
          -> x0=address or negative NevaStatus
MUNMAP:   x0=address, x1=length
          -> x0=NevaStatus
MPROTECT: x0=address, x1=length, x2=prot
          -> x0=NevaStatus
```

For all three calls, length must be nonzero and is rounded up after checking
addition and rounding overflow. `MUNMAP` and `MPROTECT` require a page-aligned
address. A fixed-noreplace hint must be nonzero and page aligned. A non-fixed
hint is rounded down; it is used only if the complete range is valid and free,
otherwise allocation restarts from the top of the ordinary arena. A zero hint
always starts the top-down search. Selection is deterministic until ASLR is a
separately accepted contract.

An anonymous call requires `object == NEVA_INVALID_HANDLE` and `offset == 0`.
A non-anonymous call requires a typed memory-object handle and a page-aligned,
overflow-safe object offset. C1 implements anonymous private mappings. C6k
adds pager-backed read-only and private mappings whose rounded range fits the
object; anonymous-VMO mappings and writable `MAP_SHARED` remain
`NEVA_STATUS_NOT_SUPPORTED` until their owning C6 cache/coherence stages land.

The initial maximum protection is derived, never supplied by the caller:

- anonymous private mappings have immutable `max_prot = READ|WRITE`;
- image mappings use the validated ELF segment maximum;
- SHM/device mappings intersect object type, capability rights, and device
  policy;
- pager mappings intersect object maximum protection, capability rights, and
  pager policy.

The requested current protection must be a subset of `max_prot`. Anonymous
execution, writable executable mappings, and executable SHM, IPC, or device
windows are denied. `PROT_NONE` keeps the mapping, commitment, backing reference,
and resident frame but installs no EL0-accessible hardware mapping.

`MUNMAP` treats holes as success. Contact with any guard, transport mapping,
trampoline, stack, image, legacy SHM mapping, device mapping, or other reserved
VMA rejects the complete operation with no change. Their owning subsystem uses
typed internal removal. `MPROTECT` requires the complete input range to be
covered by ordinary mutable VMAs; a hole or protected VMA rejects the complete
operation.

## VMA model and transaction contract

`VmArea` is a sorted, non-overlapping half-open interval containing:

- start, end, and backing offset;
- current and immutable maximum protection;
- private/shared and inherit/dontfork state;
- grow-down, locked, and reserved state;
- kind: anonymous, image, heap, stack, guard, trampoline, SHM, IPC window,
  device, wired pager grant, or mapped VM object;
- an optional pinned `VmObject` reference;
- committed and resident accounting attribution.

The limits are `VM_MAX_AREAS_PER_PROCESS = 64` and
`VM_GLOBAL_AREA_NODES = 1024`. The global nodes come from a dedicated static
pool; no VMA operation falls back to the general kernel heap. Permanent and
subsystem reservations count against the per-process limit. A transaction may
reserve temporary nodes from the global pool, but its published result may not
exceed the per-process limit.

Adjacent areas merge only when every semantic attribute matches and object
offsets are contiguous. Guards and reservations with different owners or
purposes never merge. A split preserves the original backing identity,
protection maximum, inheritance, accounting, and offset relation.

Every public range mutation follows this order:

1. validate the complete range and operation-specific authority;
2. calculate every required split, merge, page-table, frame-reference, object,
   and quota change without mutation;
3. reserve all metadata and other fallible resources;
4. commit under the address-space VM lock using non-failing operations;
5. complete the required address-space-scoped shootdown before releasing any
   frame or page-table page that could be reused;
6. publish counters and release superseded references.

Failure before commit leaves VMAs, PTEs, object/frame references, contents, and
all counters byte-for-byte unchanged. A shootdown is a required, non-failing
kernel primitive, not a recoverable late syscall step.

Each address space has an IRQ-safe VM lock and an explicit lifetime reference.
The lock order is:

```text
scheduler/lifecycle pin -> VM lock -> VM object lock -> PMM lock
```

The scheduler lock itself is not held while taking the VM lock; the lifecycle
pin is acquired first and the scheduler lock is released. No scheduler,
capability, VM-object, VM, or PMM lock is held across IPC, an event wait, object
destruction, pager work, or a faultable/large user copy.

## Memory accounting and quota contract

All counts are unsigned 64-bit page counts. Overflow, underflow, or releasing a
charge owned by a different account is a failed kernel invariant. Each process
tracks these distinct quantities:

- `reserved_pages`: pages covered by non-reserved user VMAs, whether present or
  committed;
- `committed_private_pages`: future private frames promised by writable private
  mappings, including lazy anonymous pages and potential COW copies;
- `resident_pages`: present EL0 mappings, counted once per process even when the
  frame is shared;
- `shared_mapped_pages`: pages mapped from SHM or shared VM objects;
- `pinned_pages`: pages pinned for IPC, DMA, pager bootstrap, or another
  non-reclaimable operation.

The v1 hard per-process maxima are:

```c
#define VM_LIMIT_RESERVED_PAGES         65536ULL // 256 MiB of VA
#define VM_LIMIT_COMMITTED_PRIVATE_PAGES 4096ULL // 16 MiB
#define VM_LIMIT_RESIDENT_PAGES          8192ULL // 32 MiB
#define VM_LIMIT_SHARED_MAPPED_PAGES     4096ULL // 16 MiB
#define VM_LIMIT_PINNED_PAGES             4096ULL // 16 MiB
#define VM_SYSTEM_RESERVE_MIN_PAGES       1024ULL // 4 MiB
```

A platform may configure a lower per-process limit at boot; it may not exceed a
v1 hard maximum without a contract revision. The system reserve is
`max(VM_SYSTEM_RESERVE_MIN_PAGES, managed_pages / 16)`. Boot fails closed if it
cannot establish the reserve after permanent kernel and PMM metadata pages are
accounted.

Private commit is a global credit as well as a per-process charge. Anonymous
private writable reservations, writable heap/stack reservations, and a child's
possible COW copies acquire credit before publication. Read-only image pages and
shared/cache pages do not consume private commit. A committed fault consumes its
credit rather than acquiring a second charge. Global credit never includes the
system reserve, and unrelated pageable allocation cannot consume credited
capacity.

Reserved and commitment charges are taken for the transaction's complete final
range. Resident, shared, and pin charges are taken before installing or pinning
the corresponding mapping. Unmap, exec, exit, COW resolution, and object teardown
release each charge exactly once after the last ownership that justifies it is
gone. Quota failure returns `NEVA_STATUS_QUOTA_EXCEEDED`; physical or metadata
allocation failure after a valid charge returns `NEVA_STATUS_NO_MEMORY` and
rolls back the transaction.

## PTE and TLB contract

Neva v1 uses a 4 KiB, 48-bit, stage-1 EL1&0 translation regime with
`TCR_EL1.DS == 0`. Every present EL0 page descriptor contains `PTE_NG` and exactly
one backing value. Bits `[58:55]` are the only PTE software field:

```c
#define PTE_BACKING_SHIFT     55U
#define PTE_BACKING_MASK      (7ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_PRIVATE   (1ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_SHM       (2ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_IPC       (3ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_DEVICE    (4ULL << PTE_BACKING_SHIFT)
#define PTE_BACKING_VM_OBJECT (5ULL << PTE_BACKING_SHIFT)
#define PTE_SW_COW            (1ULL << 58)
#define PTE_SOFTWARE_MASK     (PTE_BACKING_MASK | PTE_SW_COW)
```

Backing values zero, six, and seven are invalid for a present EL0 PTE. A COW PTE
must be present, private-backed, hardware read-only, covered by a private VMA
whose current protection includes write, and backed by a referenced frame.
Invalid/non-present PTEs are zero. Lazy, guard, and pager-wait state lives in the
VMA/object model and is never inferred from software payload in an invalid PTE.

Compile-time masks assert that the software field does not overlap descriptor
validity, output address, memory type, access, shareability, access flag, or
execute-never fields. This allocation follows Arm's stage-1 descriptor definition,
which reserves bits `[58:55]` for software use in the
[Armv8-A Address Translation guide][arm-address-translation].
A future translation feature or regime change must revalidate and version this
allocation before it is enabled.

Callers provide `VmProt`, page state, mapping kind, and backing identity to a
single PTE constructor. They never assemble arbitrary user leaf flags.

Normal address-space invalidation uses inner-shareable, ASID-qualified
operations. A single-page invalidation uses `VAE1IS` with both the target ASID
and virtual page number; a whole-address-space invalidation uses `ASIDE1IS`.
`VAAE1IS` and `VMALLE1IS` are reserved for explicit all-ASID or bootstrap
paths. The helpers include the required store barrier, TLBI, completion barrier,
and instruction synchronization. Output-address or memory-type replacement uses
Arm break-before-make. Address-space destruction completes shootdown on all
participating CPUs before page-table or data frames become reusable.

Each user address space owns a unique eight-bit ASID from allocation through
retirement, including unpublished fork/exec candidates. Tag zero is reserved for
the kernel. Pool exhaustion fails address-space creation; live tags are never
reassigned through an epoch rollover. One IRQ-safe lock serializes tag ownership,
TTBR0 installation, per-CPU active-space publication, invalidation and retirement.
After VM pins drain, retirement rejects any installed CPU reference and completes
an inner-shareable ASID shootdown before returning the tag to the pool. See
[D4 ASID lifetime](d4-asid-lifetime.md) for the protocol and evidence boundary.

Kernel-only access permissions are not a substitute for `PTE_UXN`; Arm defines
data access (`AP`) and EL0 execution (`UXN`) as separate descriptor attributes in
the [AArch64 memory model][arm-memory-model]. Every kernel identity and MMIO leaf
visible in a process page table therefore has `PTE_UXN`. Before the first EL0
entry, the temporary bootstrap RAM mapping is replaced with kernel text as
EL1-RX/EL0-XN, rodata as EL1-RO/EL0-XN, and all remaining RAM as
EL1-RW/EL0-XN. No writable kernel leaf remains executable. Kernel-mapping copy
asserts both the absence of `PTE_USER` and the presence of `PTE_UXN`.

## Event and blocking-wait contract

An event is a typed kernel object with a `uint64_t` counter, a fixed nonzero
maximum, and an intrusive FIFO waiter queue. It is not a condition-variable bit:
successful signals accumulate and successful waits consume exactly one token.

```c
#define NEVA_DEADLINE_INFINITE UINT64_MAX
#define EVENT_WAIT_NONBLOCK    (1U << 0)
#define EVENT_WAIT_SIGNAL_EPOCH (1U << 1)
#define EVENT_WAIT_PEEK        (1U << 2)

#define WAIT_REPORT_EXITED     (1U << 0)
#define WAIT_REPORT_STOPPED    (1U << 1)
#define WAIT_REPORT_CONTINUED  (1U << 2)
#define WAIT_NOHANG            (1U << 3)

typedef enum {
    WAIT_KIND_EXITED = 1,
    WAIT_KIND_STOPPED = 2,
    WAIT_KIND_CONTINUED = 3,
} WaitKind;
```

The event syscall ABI is:

```text
EVENT_CREATE: x0=initial_count, x1=maximum_count, x2=flags(0)
              -> x0=event handle or negative NevaStatus
EVENT_SIGNAL: x0=event handle, x1=count
              -> x0=NevaStatus
EVENT_WAIT:   x0=event handle, x1=absolute monotonic deadline_ns, x2=flags
              -> x0=NevaStatus
```

Creation rejects `maximum_count == 0`, `initial_count > maximum_count`, and
unknown flags. A new event handle has read, write, and transfer rights. Wait
requires read; signal requires write. Signal count must be nonzero. A signal that
arrives with queued waiters first assigns one token to each oldest waiter. Any
remaining tokens are added to the counter. If that remainder would exceed the
maximum, the whole signal fails with `NEVA_STATUS_OVERFLOW` and wakes nobody.
A wait consumes an existing counter token before it can enqueue. Therefore a
nonzero counter and a nonempty waiter queue are never simultaneously published.
A deadline is an absolute monotonic nanosecond value;
`NEVA_DEADLINE_INFINITE` means no timeout. A nonblocking wait ignores the deadline
and returns `NEVA_STATUS_WOULD_BLOCK` if no token is available.

The appended `EVENT_WAIT_PEEK` flag requires `EVENT_WAIT_NONBLOCK`. Under the
same scheduler lock it observes readiness or sticky completion without consuming
a token, reserving readiness, or joining the wait queue. It requires the same
READ right as a consuming wait. A later wait may observe different state. Unknown
flags and a blocking peek return `NEVA_STATUS_INVALID_ARGUMENT`. When combined
with `EVENT_WAIT_SIGNAL_EPOCH`, the caught-signal epoch check in x3 still takes
precedence and can return `NEVA_STATUS_INTERRUPTED` without consuming anything.
This permits lifecycle observers such as sessiond to detect terminal-service
replacement without stealing a reader's readiness notification. See
`d4-terminal-observer-wakeup.md` for the reproduced failure and acceptance.

One locked state transition chooses the winner among signal, timeout,
deliverable-signal interruption, cancellation, revocation, and object death.
Exactly one path removes a wait record and makes the thread runnable. Object
death returns `NEVA_STATUS_PEER_CLOSED`; process teardown returns
`NEVA_STATUS_CANCELLED`; a deliverable signal returns
`NEVA_STATUS_INTERRUPTED`. A thread owns one scheduler wait record and may be
queued on only one source at a time.

Syscall 6 has this raw ABI:

```text
WAIT: x0=child selector (0 means any child), x1=report/options bits,
      x2=absolute monotonic deadline_ns
      -> x0=NevaStatus, x1=reported child PID,
         x2=signed 32-bit status, x3=WaitKind
```

At least one report bit is required; unknown bits are invalid. Before job-control
support lands, requesting stopped or continued reports returns
`NEVA_STATUS_NOT_SUPPORTED`. `WAIT_NOHANG` returns
`NEVA_STATUS_WOULD_BLOCK` when matching children exist but no report is pending.
No matching child returns `NEVA_STATUS_NO_CHILD`. A successful report is consumed
once. Wait-any chooses the oldest pending report by a kernel event sequence, not
by PID or table position. The existing `sys_wait(pid)` wrapper passes
`WAIT_REPORT_EXITED` with an infinite deadline and continues to return the
child's exit status directly.

This parent-scoped wait does not grant general PID authority. The later process
capability protocol must add capability-based operations without reinterpreting
the frozen syscall-6 selector.

## Handle-flags contract

```c
#define HANDLE_FLAG_CLOEXEC (1U << 0)
#define HANDLE_FLAGS_MASK   HANDLE_FLAG_CLOEXEC
```

The flags are process-local metadata and never grant or attenuate object rights.
Possession of a valid local handle is sufficient to read or replace its local
flags; no object right is consumed by the operation.

```text
HANDLE_GET_FLAGS: x0=handle -> x0=flags or negative NevaStatus
HANDLE_SET_FLAGS: x0=handle, x1=replacement flags -> x0=NevaStatus
```

Unknown flags are invalid. Fork copies flags with the handle. Ordinary IPC
transfer clears all flags in the receiver; a future transfer operation that
preserves or supplies flags requires a versioned explicit option. Duplicate or
attenuated handles start with flags clear unless their API explicitly states
otherwise.

Exec preparation does not touch handles. At the successful image commit point,
the kernel atomically detaches every close-on-exec entry, advances each detached
slot generation, and publishes the new image. Object releases and last-reference
destructors occur after dropping the capability lock. Failed exec leaves every
handle token, generation, right, flag, and reference unchanged. A VMA or SHM
mapping keeps its own object reference and is not invalidated merely because the
originating handle closes.

## Implementation entry gate

The v1 design is frozen by this document. The first C0 implementation change
must add mechanical checks that confirm:

- every frozen address and interval is ordered, aligned, and non-overlapping;
- kernel and userspace consume one syscall/status/flag table;
- the host ABI test asserts every frozen numeric value;
- C0 tests begin from the exact limits and transaction semantics above;
- no C6-C8 production protocol is inferred from milestone prose alone.

Passing these checks locks the frozen design into code; it does not prove VM,
SMP, wait, fork, pager, or TTY correctness. Those claims require the milestone
and release gates in the Item C plan.

[arm-address-translation]: https://documentation-service.arm.com/static/5efa1d23dbdee951c1ccdec5
[arm-memory-model]: https://documentation-service.arm.com/static/6298a839b334256d9ea8af70
