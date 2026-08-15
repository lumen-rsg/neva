# Item C Pager and Memory-Object Contracts

Status: frozen v1, append-only C6x/C9 extension, 2026-08-15

Applies to: milestones C6 and C9 in
`docs/plans/item-c-vm-process-primitives.md`

Dependencies: Item C foundation contract v1 and Item B filesystem/pager-entry
ABI v1

## Decision and boundary

This document freezes the EL1 mechanism and EL0 pager wire contract for C6.
Numeric values and observable behavior are append-only. Changes require a new
contract version, an explicit migration note, updated compile-time ABI checks,
and behavior tests in the same change.

EL1 owns memory-object identity, mapping authorization, frame ownership, fault
cookies, request coalescing, cancellation, page-table installation, dirty-state
enforcement, and bounded accounting. The EL0 pager owns filesystem reads,
stable-identity page-cache policy, read-ahead, eviction choice, writeback, and
filesystem ordering. No page-fault path may open a pathname, parse filesystem
metadata, or call a kernel VFS.

The Item B `PagerFile` is the authority-bearing entry. Its stable filesystem,
object, and generation values seed a pager-backed `VmObject`; a pathname never
becomes VMO identity. C9 retires the eager executable-snapshot bridge for
ordinary runtime execution. Verified BootBundle `File` objects remain the one
bounded bootstrap compatibility exception.

## Canonical ABI

`ports/neva_abi.h` owns syscall and object-type values. `ports/pager.h` owns the
records, flags, method values, bounds, and layout assertions below. Kernel and
userspace include those leaf headers directly; handwritten mirrors are not
permitted.

### Allocations

| Value | Object type | Meaning |
| ---: | --- | --- |
| 35 | `VmObject` | Sparse page-indexed mapping identity. |
| 36 | `Pager` | Nontransferable pager administration and request endpoint. |
| 37 | `FrameGrant` | One kernel-owned frame delegated for one fault cookie. |

| Syscall | Number | Contract |
| --- | ---: | --- |
| `VMO_CREATE_ANONYMOUS` | 58 | Create a sparse kernel-backed object. |
| `PAGER_CREATE` | 59 | Bind a pager service port and cache quota. |
| `VMO_CREATE_PAGER` | 60 | Create a file VMO under a pager authority. |
| `PAGER_SUPPLY` | 61 | Consume a cookie and its exact frame grant successfully. |
| `PAGER_FAIL` | 62 | Complete one cookie with an allowed terminal error. |
| `VMO_INVALIDATE` | 63 | Invalidate or truncate an authorized object range. |
| `MSYNC` | 64 | Request dirty writeback for a mapped range. |
| `PAGER_MARK_CLEAN` | 65 | Complete one exact dirty generation and FrameGrant. |

Unimplemented calls return `NOT_SUPPORTED`. They must not partially allocate,
enqueue a request, change a generation, or fall back to eager I/O. C6a implements
syscall 58 and `VmObject.QUERY`; C6b implements syscall 59 and `Pager.QUERY` with
an immutable service-domain, service-port, and port-generation binding. Syscall
60 is implemented by C6c with `NEVA_PAGER_VMO_CREATE_MAGIC` (`"VMC1"`) as the
create-record discriminator. C6d implements the internal typed `FrameGrant`
lifecycle and wired bootstrap mapping, but does not publish grants or cookies to
EL0. C6e implements the internal request reservation, coalescing, cookie, and
terminal-failure core. C6f adds bounded FIFO waiter ownership and terminal
draining. C6g atomically admits a waiter into a scheduler-owned pager block and
adds race-safe terminal wake and cancellation. C6h adds one kernel-origin
`NEVAPAGE` service delivery per request, a durable receiver-local FrameGrant
handle, reply acknowledgement that is separate from cookie completion, and
delivery cancellation on last-waiter or binding teardown. The trap fault path
still cannot create that wait or invoke delivery. C6i implements syscall 62 as
an ADMIN-authorized, one-shot terminal-failure transaction that revokes the
exact grant and drains all cookie waiters. Syscalls 61 and 63-65 remain at the
explicit boundary until supply and cache commit are connected. C6j adds the
common EL0-return signal checkpoint required before production pager waits can
resume. C6k publishes typed pager-backed VMAs with durable mapping-level VMO
ownership. C6l admits a missing page from one of those VMAs into the established
request, scheduler, service-delivery, and terminal-failure path. Successful
supply and cache residency remain unsupported. C6m implements syscall 61,
transfers the exact grant frame into one bounded kernel residency record, maps
all still-valid waiters read-only, and services later missing mappings from that
record without a second EL0 request. C6n implements the
`VMO_INVALIDATE(DISCARD_CLEAN)` suboperation for unused resident pages. Truncate
invalidation arrives in C6o. C6p adds the first shared-write dirty transition.
C6q implements one-page asynchronous writeback and exact-generation clean
completion; synchronous deadlines, multi-page ranges, and invalidate-after-sync
remain unsupported. C6r adds one-page synchronous waiting with absolute
deadlines and exact terminal error observation. C6s batches bounded synchronous
ranges. C6t implements synchronous `MSYNC | INVALIDATE` for the same bounded
one-to-eight-page range. C6u extends `NEVA_MSYNC_ASYNC` to bounded multi-page
ranges. C6v closes dependency-chain recursion detection. C6w adds mandatory
ARM64 instruction-cache synchronization for executable supply. C6x adds
read-only Pager statistics and the bounded deterministic EL0 cache policy.

The register ABI is:

```text
VMO_CREATE_ANONYMOUS(size, max_prot, flags, reserved) -> handle/status
PAGER_CREATE(service_port, cache_pages, flags, reserved) -> handle/status
VMO_CREATE_PAGER(pager, request_ptr, request_size) -> handle/status
PAGER_SUPPLY(pager, cookie, frame_grant, valid_bytes) -> status
PAGER_FAIL(pager, cookie, terminal_status) -> status
VMO_INVALIDATE(vmo, offset, length, new_size, expected_generation, flags)
    -> status
MSYNC(address, length, flags, absolute_deadline_ns) -> status
PAGER_MARK_CLEAN(pager, object_id, page_index, dirty_generation, status,
                 frame_id)
    -> status
```

Every unused/reserved register is zero. Handles are 32-bit opaque tokens and
reject nonzero upper bits. Fault request values are `PAGE_IN=1`, `DIRTY=2`, and
`WRITEBACK=3`; access values are `READ=1`, `WRITE=2`, and `EXECUTE=3`.

### Object methods

`VmObject.QUERY=1` requires `RPC | INSPECT` and writes one exact
`NevaVmObjectInfoV1`. `Pager.QUERY=1` has the same authority rule and writes one
exact `NevaPagerInfoV1`; append-only `Pager.QUERY_STATS=2` writes one exact
`NevaPagerStatsV1` with the immutable Pager identity/generation and monotonic
cache-hit, cache-miss, invalidation, and recursion-reject counters.
`FrameGrant.QUERY=1` requires `RPC | INSPECT`, `MAP=2` requires `RPC | WRITE`,
and `UNMAP=3` requires `RPC | ADMIN`.
`FrameGrant.QUERY` uses `(record_ptr, record_size, reserved=0)`; `MAP` and
`UNMAP` require all three message arguments to be zero. `MAP` returns the wired
user address, while `UNMAP` returns a status.

Page-in grants have zero flags and map read/write so the provider can populate
the new frame before `PAGER_SUPPLY`. A `WRITEBACK` grant sets exactly
`FRAME_GRANT_FLAG_READ_ONLY`, retains the existing resident frame, maps it
read-only, and cannot transfer frame ownership. `PAGER_MARK_CLEAN` revokes that
wired provider window before publishing the clean or failed result.

Unknown methods return `NOT_SUPPORTED`. Wrong record sizes, nonzero reserved
fields, unknown flags, overflow, or misalignment return `INVALID_ARGUMENT`
before mutation. User-copy failure returns `FAULT` without publishing a handle
or consuming a cookie.

## VmObject identity and protection

A VMO has an immutable nonzero 64-bit object ID, kind, maximum protection,
pager identity, and initial stable backing identity. Its generation starts at
one and advances only for an accepted truncate or backing-generation change.
IDs are not handles and never authorize an operation.

Sizes and offsets are byte values but must be 4 KiB aligned in v1. Size is
nonzero and at most `NEVA_VMO_MAX_SIZE` (16 GiB). All offset-plus-length checks
use subtraction before addition. Anonymous objects accept `READ` or
`READ | WRITE`, reject execute, and set `ANONYMOUS`; the caller may additionally
request `RESIZABLE`. Pager-backed objects set `PAGER_BACKED`, may set
`EXECUTABLE` or `RESIZABLE`, and derive `max_prot` and resize authority from the
`PagerFile` capability ceiling, mount/provider policy, the create request, and
W^X.

No later operation may widen `max_prot`. An executable object never permits a
writable mapping. A stale stable-object generation returns `STALE`; it cannot be
silently rebound to different contents.

`mmap` requires a typed VMO plus rights matching the requested protection. The
mapping range must fit the current object size. `MAP_PRIVATE` writable mappings
start from the shared clean frame and become ordinary private COW pages on first
write. Read-only and private mappings are the first pager-backed stage.
Writable `MAP_SHARED` is admitted starting in C6p with a generation-qualified
first-write dirty transition. C6q adds bounded asynchronous writeback for one
resident page; broader range and synchronous semantics remain unsupported.

A VMA owns a strong VMO reference independently of its originating handle.
Splits, fork, `mprotect`, partial unmap, exec, and exit preserve exact VMA and
object references. Closing or revoking the handle cannot invalidate an existing
mapping. VMO destruction begins only after the last handle, VMA, in-flight
request, cache-frame, and writeback reference is gone.

## Pager creation and recursion boundary

`PAGER_CREATE` accepts one typed `ServicePort` with receive authority, a cache
limit from one through `NEVA_PAGER_MAX_CACHE_PAGES`, and zero flags in v1. The
returned `Pager` administration capability is nontransferable. The bound service
domain and port generation are immutable. Port death advances the pager
generation, fails every pending fault with `PEER_CLOSED`, revokes every frame
grant, and leaves existing clean mapped frames valid until invalidated or
unmapped. New misses fail closed until a newly authorized pager/VMO is created;
objects never rebind by service name.

Pager code, request records, receive stack, service-port queue, block-I/O control
buffers, and frame-grant mapping metadata use locked, prefaulted mappings charged
to the pager domain's pinned-page quota. A pager thread faulting on a VMO owned
by its own pager, or a dependency chain returning to an active
`(pager, object, page)` request, receives `SIGBUS`; EL1 emits no recursive
request. The scheduler, capability, VM, PMM, and service-port locks are never
held while waiting for pager work.

C6v stamps each thread with the pager identity of its currently dispatched
kernel-origin pager call. Before that servicing thread can block on a missing
page owned by another pager, EL1 attempts to add one thread-owned edge from the
source pager to the target pager in an allocation-free graph bounded by
`NEVA_MAX_THREADS`. Because each bound service has one active receiver, graph
nodes are conservatively pager identities: any path from the proposed target
back to the source would strand the source receiver and is rejected as
`BAD_STATE` before request creation. The lower-EL trap converts that result to
synchronous `SIGBUS`, increments the target's bounded recursion-reject counter,
and emits no recursive delivery. Pager terminal wake, scheduler cancellation,
and every pre-block rollback remove the exact owner edge; unrelated acyclic
chains remain admitted. Graph traversal holds only its private IRQ-safe lock and
never waits or nests a Pager, VM, scheduler, capability, PMM, or service-port
lock.

## Fault request and frame grant

The request key is `(VmObject identity, object generation, page index)`. At most
one live request exists per key. EL1 pins the address space and VMA, creates a
monotonic nonzero cookie, allocates one zeroed private frame, wraps it in a
`FrameGrant`, and queues `NevaPagerFaultV1` with request `PAGE_IN`. Duplicate
faults join the request FIFO and do not allocate another frame or issue another
read.

C6e implements the pre-publication subset of that state machine. A `PREPARING`
record reserves the key and in-flight quota before frame allocation, so a
concurrent duplicate returns `BUSY` without allocating a second frame. Once the
request is `ACTIVE`, internal snapshots coalesce on the same cookie and grant;
snapshot-reference overflow fails closed. Allocation or revalidation failure
removes the reservation and restores the exact request, frame, VMO, and Pager
baselines. C6e alone has no fault-waiter FIFO; scheduler blocking,
service-port delivery, and EL0 grant publication remain later C6 work.

C6f adds the internal waiter FIFO beneath that publication boundary. Each
waiter holds one bounded request borrow, an exact scheduler lifecycle reference,
and an address-space lifetime pin together with its virtual page, access, VMO
generation, and page index. Duplicate admission by the same thread, the
64-waiter bound, closed address spaces, dying threads, and metadata exhaustion
fail before list mutation. Terminal draining preserves FIFO order and carries
the exact terminal status; the final waiter releases terminal request metadata.
Removing the final active waiter claims `TERMINATING` under the Pager lock and
cancels the request in the same operation, so a new waiter cannot race between
last-unlink and cookie cancellation. C6f does not yet attach these records to
`SchedulerWaitRecord`, block a faulting thread, validate a production VMA, or
publish a service call.

C6g adds `BLOCK_REASON_PAGER` and makes blocked admission one transaction across
the Pager and scheduler locks: a waiter is linked and its exact
`SchedulerWaitRecord.source` is installed before either lock is released. The
scheduler owns a separate waiter reference while that record is live. Terminal
drain clears only the matching record, makes the thread runnable, records
`SIGBUS`, and then releases the scheduler and FIFO owners outside the scheduler
lock. Signal interruption, explicit unblock rollback, and process stop instead
detach the scheduler record, transfer its reference to deferred cancellation,
and only then acquire the Pager lock to unlink and possibly cancel the last
waiter. This two-phase rule prevents scheduler-to-Pager lock inversion and
prevents a racing terminal completion from freeing the waiter while cancellation
still owns its pointer. Pager waits have no deadline in C6g; delivery,
pager-death propagation, mapped-grant owner resolution, live-VMA fault
validation, and trap-path entry were left to later C6 slices.

C6h makes request publication a separate one-shot transition. EL1 queues the
exact `NevaPagerFaultV1` on the Pager's retained port only while its snapshotted
generation is current. The call uses the fixed `NEVA_PAGER_INTERFACE_ID`
(`"NEVAPAGE"`) and transfers the exact FrameGrant with read, write, and RPC
rights plus the inspect right required by `QUERY`, but no transfer right.
Receive creates a receiver-local handle, writes that opaque token into
`frame_handle`, and atomically publishes the server invocation and
received-handle ownership under the port lock. A racing cancellation therefore
either owns the complete dispatched call or observes no published invocation;
it cannot strand a mapping or capability. A non-OK service reply is a failed
delivery, not an acknowledgement, and terminalizes the request so a malformed
pager response cannot strand a waiter.

The FrameGrant is durable service state, not an ordinary borrowed call handle.
A successful service reply acknowledges only that the pager accepted delivery;
the handle remains in the pager's table for later map and supply/fail work, and
no fault waiter is woken. Queue failure, stale generation, service unbind/death,
or last-waiter cancellation removes the exact queued or dispatched call,
revokes an exact mapped grant through the retained server thread when necessary,
or marks it terminal for the dying-thread external-map reaper when no new owner
pin is legal. It terminalizes the cookie and drains waiters with `SIGBUS`. C6h
still has no production VMA/trap entry and implements no supply or fail syscall.

C6i exposes that established failure transaction as syscall 62. The dispatcher
requires an exact 32-bit typed Pager handle with `ADMIN`, rejects a nonzero
reserved register, and accepts only the frozen terminal-status set. A successful
call consumes one live cookie, cancels any outstanding delivery, revokes its
grant or exact wired mapping, releases the in-flight charge, and drains every
waiter with the same terminal status and `SIGBUS`. Invalid status and handle
inputs do not mutate the request; repeated or unknown cookies return `STALE`.
The syscall does not make pager-backed mappings reachable, so no production
fault can block on this path until the VMA and fault-admission slices land.

C6j closes the scheduler-to-signal handoff for terminal pager wakes. Pager
failure marks `SIGBUS` as both pending and synchronous while completing the
exact scheduler wait. Every assembly path that may return a saved frame to EL0
passes that selected frame through one signal checkpoint: synchronous trap, IRQ
switch, scheduler start/idle, and fatal-thread handoff. The checkpoint ignores
EL1 frames. For an installed unblocked handler it forges the signal frame and
advances only the frame restored by `SIGRETURN` past the failed AArch64
instruction. Default, ignored, blocked, or nested synchronous delivery
terminates before `eret`, so none can recreate the same fault indefinitely. A
return-stack safe point retires the prior exception stack before that fatal
handoff can select another thread.

C6k implements the first pager-backed `mmap` publication transaction. The
kernel requires a typed VMO with read authority, intersects its immutable
maximum protection with write and execute-map rights, checks the complete
rounded object range, and rejects writable `MAP_SHARED`. Each original mapping
owns one retained VMO reference through a mapping-level backing record. VMA
splits and fork clones acquire node references to that record; handle close,
partial unmap, failed clone, exec, and address-space teardown release them
exactly once. The final release is queued under the VM lock and performs object
destruction only after that lock is dropped. The production test closes the VMO
handle before fork, discards the inherited child VMA through exec, and unmaps
the parent VMA without touching it. C6k deliberately leaves `VM_AREA_VM_OBJECT`
faults outside lazy-anonymous resolution, so an early access fails as an invalid
mapping instead of publishing a request until C6l connects fault admission.

C6l connects direct lower-EL faults on `VM_AREA_VM_OBJECT` to the existing pager
transaction. EL1 pins the address space and mapping-level backing, snapshots the
exact object, generation-qualified page index, protection, and access, then
drops the VM lock before reserving the request. It reacquires the VM lock to
revalidate that the same VMA/backing/object/page is still missing before linking
the waiter and installing `BLOCK_REASON_PAGER`. The waiter is visible before
the one-shot service publication; delivery then occurs with no VM, scheduler,
Pager, capability, or PMM lock held. Admission failure cancels a newly created
request and restores every snapshot, address-space, scheduler, frame, and
in-flight owner.

The production NevFS pager validates the delivered `NevaPagerFaultV1` and its
queryable nontransferable FrameGrant. C6l used terminal `PAGER_FAIL(IO)` as its
fail-closed production probe; C6m maps the grant, reads the requested NevFS file
extent through blockd, and supplies the valid byte count. A failed service reply
remains a terminal delivery failure. Direct self-recursion by the Pager's own
service domain is rejected before request creation and increments the bounded
recursion-reject counter. Dependency-chain recursion remains later C6 work.

The fault record carries the exact pager/object generations, access kind, page
index, cookie, and transferred frame-grant handle. The grant is bound to that
cookie, VMO, generation, and page index. `MAP` creates one wired, non-executable,
non-inheritable pager bootstrap mapping. It never returns a physical address.
The pager may ask blockd to fill that mapping, then calls `PAGER_SUPPLY` with the
same cookie and handle.

Supply succeeds once. It validates the pager holder, cookie, frame identity,
current VMO generation, valid-byte count, and every waiting VMA before installing
PTEs. A short final page is zero-filled from valid bytes to the page boundary;
any other short read is `IO`. Successful supply removes the grant mapping,
consumes the handle, installs read-only `PTE_BACKING_VM_OBJECT` leaves, wakes all
still-valid waiters, and publishes one cache residency reference. Reuse, a wrong
frame, wrong pager, stale generation, or an already terminal cookie returns
`STALE` or `BAD_HANDLE` without installing a PTE.

C6m implements that success transaction for clean pages. Request admission
reserves capacity against the sum of resident and in-flight pages. The Pager's
configured cache limit bounds that sum, while `PAGER_REQUEST_MAX_IN_FLIGHT`
independently bounds concurrent requests; it does not cap clean resident pages
below the configured cache limit. Supply pins
the bounded waiter set, transitions the request out of the active namespace,
removes the pager's wired mapping, transfers the grant's original PMM owner,
zeroes a short final page, and publishes read-only or read/execute leaves only
after exact VMA/object/page revalidation. A mapping or quota failure removes any
leaves already installed, releases the transferred owner, terminalizes the
request with the failure, and drains its waiters with `SIGBUS`. Success consumes
the receiver-local grant handle, publishes one VMO/Pager residency charge, and
wakes waiters with `OK`. A later fault acquires the resident frame, revalidates
the mapping, installs another non-owning leaf, and releases the temporary pin;
last VMO destruction releases the cache owner and Pager charge. There is no
eviction or dirty/writeback policy in this slice.

`PAGER_FAIL` accepts only `IO`, `PEER_CLOSED`, `STALE`, `CANCELLED`, or
`NO_MEMORY`. It consumes the live cookie, revokes the grant, and wakes waiters
with `SIGBUS`. A protection, guard, or invalid-address fault remains `SIGSEGV`
and never reaches the pager.

The failure core validates the exact live cookie, transitions the
request through `TERMINATING`, revokes any exact wired grant mapping and owned
frame, decrements the request charge once, and makes subsequent cookie use
`STALE`. Terminal request metadata remains alive until all internal snapshots
are released. If mapped-thread validation prevents revocation, both the grant
and request return to active state. C6i connects that core and its complete FIFO
waiter drain to the authorized EL0 `PAGER_FAIL` boundary.

Unmap, exec, process death, object invalidation, pager death, timeout, and signal
interruption unlink the affected waiter. The request is cancelled when its last
waiter disappears. Cancellation revokes the grant and makes the cookie terminal;
a racing supply must revalidate and either commit completely or return `STALE`.
No terminal path leaks a pin, frame, VMO, request, waiter, or quota charge.

## Cache, dirty state, and invalidation

The EL0 cache key is `(stable filesystem ID, stable object ID, object generation,
page index)`. Paths, remote handles, service PIDs, and transient descriptions are
not cache identity. EL1 accounts cache frames against the pager cache quota;
the pager chooses deterministic clean victims and requests invalidation. A frame
with PTE, request, grant, private-COW, or writeback references is not evictable.

C6x instantiates that policy in `fsd` with a dedicated two-page metadata quota.
The provider retains one canonical administrative VMO handle per bounded backing
entry and returns rights-derived duplicates, so independent opens and mappings
of the same filesystem/object/generation/size reuse one kernel residency. Each
successful supply receives a monotonic FIFO sequence. Before supplying a miss
over quota, the service selects the lowest-sequence clean entry and requests
generation-qualified `DISCARD_CLEAN`; dirty entries are never candidates,
`BUSY` candidates are counted and skipped, stale metadata is removed, and no
evictable entry causes terminal `NO_MEMORY`. `PagerFile.QUERY_CACHE=4` requires
`RPC | INSPECT` and one exact `NevaPagerCacheInfoV1`; it reports stable identity,
quota/residency, the Pager counters, policy evictions, and busy victims without
granting mutation authority. A delivered pager record and its mapped payload are
borrowed through terminal `PAGER_SUPPLY` or `PAGER_FAIL` only. Provider cache
bookkeeping must snapshot all required identity fields before that call.

Shared writable support adds a dirty generation per page. The first write trap
transitions clean to dirty once and emits `DIRTY`; further writes do not duplicate
the notification. In the fixed v1 request record, `DIRTY` uses `fault_cookie` as
the nonzero dirty generation, sets access to `WRITE`, and transfers no frame
handle. `MSYNC` snapshots dirty generations and emits `WRITEBACK`.
`PAGER_MARK_CLEAN` succeeds only for the exact supplied generation and immutable
writeback FrameGrant identity after durable provider ordering. A concurrent
write keeps the newer generation dirty. Async
sync may return after queueing; synchronous sync waits to its absolute deadline.
I/O failure remains observable on the mapping and causes later synchronous sync
to return `IO`.

C6q accepts exactly one aligned page, `NEVA_MSYNC_ASYNC`, and a zero deadline.
It lifecycle-pins every live address space, revalidates all shared writable
mappings of the resident frame, and write-protects their leaves with
ASID-qualified invalidation before snapshot publication. The dirty generation
moves to one pager-owned writeback record without decrementing `dirty_pages`.
The fixed v1 `WRITEBACK` request sets access to `WRITE`, places the dirty
generation in `fault_cookie`, and transfers the read-only resident FrameGrant.
The EL0 provider copies from that grant, completes its journal and flush ordering,
then calls `PAGER_MARK_CLEAN` for the exact object, page, and generation. Success
clears the page and decrements its dirty charge only when no concurrent write
created a newer generation; failure or a provider reply without prior clean
completion restores the snapshot as dirty with an observable I/O error. Duplicate
or stale completion returns `STALE`. Clean and absent pages are no-op success.
Unknown flags and nonzero async deadlines return `INVALID_ARGUMENT`; synchronous,
multi-page, and invalidate-after-sync calls remain outside this boundary without
partial mutation.

C6r accepts the same aligned one-page range with zero flags and either an
absolute monotonic deadline or `NEVA_DEADLINE_INFINITE`. The first caller starts
the C6q transaction; concurrent synchronous callers join its exact kernel-private
writeback-attempt identity. Each record owns a terminal completion event, so a
waiter queued before completion and a waiter racing just after completion observe
the same retained `OK` or `IO` result. Deadline expiry returns `TIMED_OUT` and
unlinks only that waiter; it does not cancel or alter the provider transaction.
Signal and process teardown reuse the event wait cleanup path. A failed
generation remains dirty with `dirty_error=IO`, and every later synchronous call
returns `IO` until an explicit asynchronous retry completes successfully. The
public completion also supplies the immutable FrameGrant ID, so a delayed or
duplicate completion cannot match a retry of the same dirty generation. The
private monotonic attempt ID is not part of the EL0 ABI and gives the delivery
callback the same protection. Clean and absent pages still complete immediately
without checking an already-expired deadline because no wait is required.

C6s accepts a synchronous range of two through eight pages when the complete
range belongs to one shared writable VMA and one pager-backed VMO. EL1 validates
every page, allocates every new record, FrameGrant, delivery context, and
completion object, and validates every alias before publishing any page. Under
the common VMO-to-Pager lock order it then write-protects and publishes all new
dirty generations together. Clean pages are no-ops, and pages already in an
active writeback attach to the batch without a duplicate provider request. A
single retained aggregate event completes only after every attached page reaches
its exact terminal result; any page failure yields `IO`, while deadline expiry
unlinks only the range waiter and leaves every admitted transaction live. Invalid
alignment, overflow, range size, VMA boundary, protection, or backing identity
fails before mutation. Asynchronous multi-page ranges remain unsupported.

C6t accepts `NEVA_MSYNC_INVALIDATE` only on a synchronous one-to-eight-page
range accepted by C6r/C6s; combining it with `NEVA_MSYNC_ASYNC` is invalid. Each
request owns an aggregate completion even for one page. After every attached
generation completes successfully, EL1 lifecycle-pins every live address space,
revalidates the VMO and Pager generation, proves that the range has no dirty,
pending-dirty, writeback, request, pin, or unexplained frame reference, removes
every matching VMO PTE with ASID-qualified invalidation, and releases the clean
resident owners. The VMAs remain intact, so later access faults and refills the
same object pages. A clean or absent range performs that eviction immediately.
An I/O failure skips invalidation and retains the dirty resident page. A newer
dirty generation or other eviction conflict completes the invalidate aggregate
with `BUSY` and leaves the whole range resident. Caller timeout unlinks only the
waiter: admitted writeback and its eventual clean eviction continue.

C6u accepts `NEVA_MSYNC_ASYNC` with a zero deadline for the same aligned
one-to-eight-page range. One page retains the C6q transaction; two through eight
pages reuse the C6s prepare/revalidate/commit path, including all-or-nothing
record, grant, delivery, alias-protection, and dirty-generation publication.
The caller releases its aggregate observation reference immediately after
admission, while the batch remains owned by its attached records until every
page reaches a terminal result. Already-active pages join without duplicate
delivery, and clean or absent ranges return immediate success. A later provider
failure restores the exact generation and I/O error for synchronous observation;
an explicit asynchronous call may retry an errored dirty page. Invalidate remains
synchronous-only, and any nonzero async deadline is invalid.

Pager notifications use the ServicePort's strict admission FIFO. In particular,
a `WRITEBACK` admitted after the matching `DIRTY` notification cannot overtake it
when a lower reusable call-array slot becomes free. The provider therefore sees
each public dirty generation before any writeback request that names it.

Invalidation is page-aligned and generation-qualified. Clean unused pages may be
discarded; synchronous invalidate-after-writeback may also remove matching live
PTEs while preserving their VMAs. Truncate first advances object generation and
size, cancels requests beyond EOF, removes affected PTEs with ASID-qualified
invalidation, and then wakes faults. A partial final page is zeroed past EOF.
Dirty-page discard is rejected as `BUSY` unless the completed writeback
generation matches.

C6n implements only the clean-unused discard boundary. The syscall requires an
exact typed VMO capability with `ADMIN`, a page-aligned nonempty range, zero
`new_size`, the current VMO generation, and exactly
`PAGER_INVALIDATE_DISCARD_CLEAN`. Under the VMO-to-Pager lock order, EL1 first
rejects any request in the range, then requires every selected frame to have
exactly its cache-owner reference and zero pins. Any live PTE, cache-hit pin,
request, grant, or malformed/stale input leaves the entire range and both
residency counters unchanged. Commit detaches all selected records and updates
the VMO/Pager charges atomically, then releases frames and metadata after both
locks are dropped. An already-empty range succeeds with zero mutation. Truncate
and dirty-page invalidation remained unsupported at the C6n boundary.

C6o implements aligned shrink-only truncate for a `RESIZABLE` pager VMO. The
ADMIN-authorized call must name the exact current generation and the exact
removed suffix: `offset == new_size`, `length == old_size - new_size`, and
`0 < new_size < old_size`. Preparation lifecycle-pins every live address space,
rejects a preparing or already-terminating request, inventories every suffix
PTE, and requires each removed clean frame to have only its cache owner plus
those inventoried mapping references and no PMM pin. Malformed, stale,
unauthorized, busy, or corrupt preparation leaves size, generation, PTEs,
requests, frames, and counters unchanged.

Commit advances size and generation once under the VMO-to-Pager lock order.
Clean prefix residency and active prefix requests are retagged to the new
generation; suffix PTEs are removed with address-space-qualified TLB
invalidation, suffix residency and Pager charges are detached atomically, and
frames are released after the locks are dropped. Active suffix requests are
claimed before commit, then their deliveries and FrameGrants are revoked and
their waiters receive terminal `SIGBUS` only after the new EOF is published.
The VMA itself remains, so a later access or `mmap` beyond the new EOF fails
closed instead of silently widening the object. Page-aligned v1 sizes make the
partial-final-page zeroing rule vacuous in this slice; growth and dirty-page
truncate remain unsupported.

C6p implements the clean-to-dirty half of shared writable coherence. Pager-backed
`MAP_SHARED` mappings may request write protection when the VMO ceiling and
mapping capability allow it, but every supplied or cache-hit page is initially
installed read-only. The first write permission fault revalidates the mapping,
resident frame, object generation, and page index; under the VMO lock it reserves
the next nonzero pending dirty generation, drops all kernel locks to enqueue one
`DIRTY` request through the Pager's immutable service-port generation, then
commits `VmObject.QUERY.dirty_pages` under the VMO lock. A competing writer that
sees the pending generation yields and retries. Only after commit is the faulting
leaf remapped `PTE_USER_VM_OBJECT_RW` with
address-space-qualified invalidation. Other shared mappings remain read-only
until their first local write fault, where they observe the existing generation
and become writable without another notification. A failed delivery remains an
error on the exact dirty generation for the later synchronous writeback path.
Clean discard and dirty-suffix truncate return `BUSY`; no operation silently
discards the dirty frame.

C6q completes the first durable half-cycle described above. Its production
NevFS probe writes `C6` through a shared mapping, queues one asynchronous
writeback, observes exact-generation durable completion and zero dirty pages,
discards the now-clean frame, and refills the persisted bytes through the block
provider. Provider restart replays and exposes those same bytes. Synchronous
waiting/deadlines, multi-page batching, explicit writeback-error query/reporting,
dependency recursion, execution-backed demand paging, and deterministic EL0
victim selection remain open.

C6r extends that production probe with a deliberately delayed `T6` writeback:
an expired synchronous deadline returns `TIMED_OUT`, a second infinite waiter
joins the still-live transaction, and the completed page refills as `T6`. NevFS
then injects one durable failure for `E6`; both the blocked caller and a later
synchronous call observe `IO` while the exact dirty generation remains charged.
An asynchronous retry clears that error. A final infinite-deadline synchronous
writeback persists `S6`, which survives clean discard, block-backed refill,
provider restart, and vfsd restart. Multi-page batching, invalidate-after-sync,
dependency recursion, execution-backed demand paging, and deterministic EL0
victim selection remain open.

C6s expands the NevFS mutable-file journal to a genuine two-page payload in the
filesystem's reserved journal region. The production probe dirties both distinct
resident pages, proves a three-page VMA overrun is rejected while both dirty
charges remain, times out without cancelling a delayed second-page completion,
then joins the exact two-page range and observes one aggregate success only after
both generation-qualified provider transactions complete.
Both `M0` and page-one `M1` survive clean discard, pager refill, provider restart,
and vfsd restart. Bounded synchronous batching is therefore implemented;
asynchronous multi-page ranges, invalidate-after-sync, dependency recursion,
execution-backed demand paging, and deterministic EL0 victim selection remain.

C6t changes the final one-page and two-page production writebacks to synchronous
`MSYNC | INVALIDATE`. An expired one-page waiter leaves its admitted transaction
and eviction action live; a joining invalidate waiter observes completion. The
probe then observes zero dirty and resident pages while retaining the original
VMA, and direct access refaults `T6`, `S6`, `M0`, and `M1` byte-identically. The
injected `E6` durability failure proves that failed invalidate-after-sync keeps
one dirty resident page. Asynchronous multi-page writeback, dependency recursion,
execution-backed demand paging, and deterministic EL0 victim selection remain.

C6u redirties the two-page production mapping as `A0` and `A1`, injects a
bounded provider delay on page one, and admits both generations with one
asynchronous call. The immediate VMO query still observes a dirty charge, proving
the call returned before durable completion. A synchronous invalidate joins the
same records without duplicate delivery, waits for both pages, evicts them, and
refaults `A0`/`A1`; provider and vfsd restart preserve those bytes. Invalid
three-page asynchronous admission leaves both dirty charges unchanged, and a
clean absent async range is an immediate no-op. Dependency recursion,
execution-backed demand paging, and deterministic EL0 victim selection remain.

C6v adds no new userspace ABI. Focused host coverage builds three active edges,
rejects both a multi-hop cycle and a direct cycle, rejects a second edge from one
servicing thread, removes a middle edge, and proves the formerly cyclic edge and
released owner can be reused. The production QEMU matrix is regression evidence
for the integrated dispatch stamp and wake/cancel cleanup; it does not fabricate
a cross-provider cycle in the deployed service graph. Executed-instruction
demand paging and deterministic EL0 victim selection remain.

C6w completes executed-instruction demand paging. Successful executable supply
cleans the supplied range to the point of unification, invalidates the matching
instruction-cache range using CTR_EL0 line sizes, and synchronizes before any RX
leaf becomes visible. The production child takes a genuine instruction-fetch
fault and resumes at the provider-supplied instruction to return an exact
sentinel.

C6x completes the stable-key, quota-bounded deterministic cache described above.
The production probe proves two cross-mapping kernel cache hits, more misses than
the two-entry quota can retain, a real EL0 FIFO clean eviction, exact observable
counters, and continued shared-dirty/writeback behavior. C6 is closed.

## Transactions, locks, and accounting

Fault publication, supply, invalidation, and truncate are prepare/commit
transactions. All allocations, VMA pins, frame grants, PTE-table reservations,
and waiter records are prepared before publication. At commit, EL1 revalidates
the address space, VMA interval/protection, VMO identity/generation, cookie, and
frame. Failure restores the exact pre-operation PTEs, VMA references, frame
references, counters, and generations.

Lock order is capability identity, address-space lifetime pin, VMO/request lock,
VM lock, and PMM/frame bookkeeping. Operations drop all of those locks before
service delivery, blocking, user copy, or destruction. TLB changes use the
foundation contract's break-before-make and ASID-qualified invalidation rules.

The observable accounting set includes per-process shared-mapped and resident
pages, pager pinned bootstrap pages, pager cache resident pages, in-flight
requests, live frame grants, cache hits/misses/evictions, dirty pages, writeback
failures, and recursion rejects. Each reference and counter is acquired and
released exactly once on every success, cancellation, death, and OOM path.

## Acceptance

C6 is closed by the combined C6a-C6x evidence. The implementation provides the
frozen typed ABI, immutable Pager/VMO identity and authorization, bounded wired
FrameGrant delivery, coalesced fault requests and FIFO waiters, race-safe
blocking/cancellation/death teardown, one-shot terminal supply/failure, mapped
clean residency and reuse, generation-qualified invalidation/truncate, shared
dirty transitions, asynchronous and synchronous bounded-range writeback,
invalidate-after-sync, exact error/deadline observation, dependency-cycle
rejection, and executable instruction-fetch demand paging with required ARM64
cache maintenance.

The final C6x acceptance adds the previously missing policy-bearing cache:
stable-key canonical VMO reuse, a dedicated two-page EL0 quota, deterministic
oldest-clean FIFO invalidation, dirty and busy victim protection, fail-closed
non-evictable exhaustion, and exact Pager/PagerFile statistics. Host ABI and
object tests cover record layout and counter behavior. The production NevFS
probe exercises cross-mapping hits, block-backed misses, an actual policy
eviction, quota/residency bounds, exact query sizing, writable coherence, and
provider-visible counters. The full warning-clean build, host and fuzz suites,
reproducibility comparison, and 1/4/8-vCPU QEMU matrix including two consecutive
clean SMP-8 runs are the closure gate recorded in `AUDIT.md`.

This C6 closure did not claim the later process-manager/group, session, TTY/PTY,
or executable-handoff work. C7-C9 now close those milestones under their own
acceptance evidence in `AUDIT.md`.

## C9 executable-VMO and observability extension

Normal-runtime `SYS_EXEC` accepts an execute-map-authorized, pager-backed,
executable `VmObject`. EL0 maps and touches only the first metadata page and
file-backed writable initializer pages before entering EL1. Shipped application
ELFs are linked with 4 KiB-congruent `PT_LOAD` offsets and virtual addresses.
EL1 validates all headers from that bounded metadata page, rejects overlapping,
noncongruent, out-of-object, non-W^X, or generation-changing images, publishes
immutable segments as private `VM_AREA_VM_OBJECT` mappings, and privately copies
only writable initializer bytes. Writable BSS remains first-touch private.
Failure removes every VMA, mapping, backing reference, frame, and quota charge
before returning to the old image. A successful replacement retains the
existing atomic exec/CLOEXEC commit point.

PagerFile method 3 and ServicePort method 5 are reserved numeric holes. No
runtime implementation mints an eager executable snapshot. The fixed verified
BootBundle `File` path remains eager because it is needed before the supervised
filesystem pager graph exists; it is not available through ordinary PagerFile
or ServicePort APIs.

`SYSTEM_RPC_ITEM_C_DIAGNOSTICS` returns only the versioned, fixed-size
`NevaItemCDiagnosticsV1` record. It exposes saturating minor/COW/pager fault,
live resident/committed-page, quota-rejection, pager cache/writeback, and event
wake-reason counters without virtual, physical, kernel, object, process, or
thread addresses. PTY master method 9 and slave method 10 separately expose
packed cumulative input/output queue-rejection counts. Counter
reads are observational and confer no mutation or inspection authority over
the underlying objects.
