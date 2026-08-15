# Item B Capability-Native Service ABI

Status: B1 ABI v1 frozen and kernel implementation complete 2026-08-11

Audit source: `AUDIT.md`, architectural roadmap Item B

Shared definitions: `ports/neva_abi.h`, `ports/service.h`

Implementation plan: `docs/plans/item-b-services-filesystem-boundary.md`

## Scope and implementation status

This document defines the kernel-facing process, service-domain, bootstrap, and
stable service-port boundary implemented for Item B B1. The production runtime
constructs the allocated typed objects, enforces method rights, and implements
syscalls 50 through 54 with bounded admission, deadlines, cancellation, and
generation-qualified replies.

Kernel bootstrap grants the root ProcessFactory only to init through its named
startup page. Capability-native descendants receive exactly their declared named
bindings; the legacy spawn path remains a compatibility adapter without factory
or domain authority. B1 runtime evidence and the exact verification matrix are
recorded in `AUDIT.md` and the B1 plan milestone.

Filesystem-provider, namespace, and pager-entry protocols are frozen separately
in `item-b-filesystem-pager-abi.md`. Device/DMA and block transport are frozen in
`item-b-device-block-abi.md`; the bundle format and authentication boundary are
frozen in `item-b-boot-bundle-abi.md`.

## Append-only allocations

### Status values

| Value | Name | Meaning |
| ---: | --- | --- |
| -19 | `NEVA_STATUS_STALE` | generation or observation cookie is obsolete |
| -20 | `NEVA_STATUS_BAD_STATE` | valid object cannot perform the operation in its current state |
| -21 | `NEVA_STATUS_PEER_RESTARTED` | a dispatched operation belonged to a retired service generation |
| -22 | `NEVA_STATUS_LIMIT_REACHED` | bounded object-local queue, count, or rate limit is full |

`QUOTA_EXCEEDED` remains a charged resource-budget failure. `LIMIT_REACHED` means
an object-local hard bound was reached without consuming additional quota.

### Object types

| Value | Type | Stable identity |
| ---: | --- | --- |
| 16 | `Process` | one published process instance and its terminal result |
| 17 | `ProcessFactory` | authority to create domains, processes, and service ports |
| 18 | `ServiceDomain` | lifecycle and resource-accounting owner for processes |
| 19 | `ServicePort` | stable activation and routing identity across permitted restarts |
| 20 | `RemoteObject` | attenuated call authority for one service interface |
| 21 | `ServiceBinding` | generation-specific server receive/reply lease |
| 22 | `BootBundle` | immutable authenticated bootstrap artifact directory |

`NevaThread` remains an internal scheduler representation. It must not be
published as `Process`; a stable process capability cannot alias recycled thread
storage or a PID.

### Syscalls

| Number | Name | Purpose |
| ---: | --- | --- |
| 50 | `SYS_SERVICE_CALL` | synchronous call through a `RemoteObject` |
| 51 | `SYS_SERVICE_RECV` | receive through a current `ServiceBinding` |
| 52 | `SYS_SERVICE_REPLY` | complete one received invocation |
| 53 | `SYS_SERVICE_ASYNC_CALL` | submit a nonblocking remote call |
| 54 | `SYS_SERVICE_WAIT` | collect one asynchronous completion |
| 55 | `SYS_HANDLE_DUP` | duplicate and attenuate a process-local capability |
| 56 | `SYS_SERVICE_CALL_PAIR` | synchronous call transferring two capabilities |
| 57 | `SYS_SERVICE_ASYNC_PAIR` | nonblocking call transferring two capabilities |

The legacy endpoint syscalls retain their existing values and behavior. New
service objects never silently fall back to raw PID endpoints.

### Rights

Bits 0 through 3 retain their existing read, write, RPC, and transfer meanings.
`HANDLE_RIGHT_ALL` deliberately remains `0x0f`; changing it would amplify every
legacy inheritance site. New rights are:

| Bit | Name | Authority |
| ---: | --- | --- |
| 4 | `EXECUTE` | use immutable executable content for process creation |
| 5 | `SIGNAL` | signal or terminate a process/domain |
| 6 | `INSPECT` | read process/domain state and terminal metadata |
| 7 | `ADMIN` | bind ports, create children, or alter lifecycle policy |
| 8 | `LOOKUP` | resolve one namespace component |
| 9 | `ENUMERATE` | enumerate directory/catalog entries |
| 10 | `READ_DATA` | read file or shared data content |
| 11 | `WRITE_DATA` | modify file or shared data content |
| 12 | `CREATE` | create namespace children |
| 13 | `REMOVE` | remove namespace children |
| 14 | `RENAME_LINK` | rename or link namespace children |
| 15 | `EXECUTE_MAP` | create executable mappings from file content |
| 16 | `METADATA_READ` | inspect metadata |
| 17 | `METADATA_WRITE` | modify metadata |
| 18 | `MOUNT_ADMIN` | replace or administer a namespace mount graph |

All public APIs reject unknown rights. Attenuation is intersection-only. The
filesystem rights are allocated here so init manifests and later namespace
objects share one numeric contract; allocating them does not expose a filesystem
object yet.

## Object methods and method rights

Every method requires `RPC` in addition to its listed authority. Pointer/length
pairs name caller memory and are copied through the user-access boundary before
state mutation. Output is written only after the operation has a stable snapshot.

### ProcessFactory

| Method | Name | Input | Result | Additional right |
| ---: | --- | --- | --- | --- |
| 1 | `CREATE_DOMAIN` | exact `NevaDomainLimitsV1` | new `ServiceDomain` handle | `ADMIN` |
| 2 | `SPAWN` | exact `NevaSpawnSpecV1` blob | new `Process` handle | `ADMIN` |
| 3 | `CREATE_SERVICE_PORT` | exact `NevaServicePortCreateV1` | new `ServicePort` handle | `ADMIN` |

The private bootstrap factory given to init may create critical domains and ports.
An attenuated factory given to another process has a kernel-held ceiling on
domain quotas, child count, port count, and critical flags. Text fields cannot
raise that ceiling.

### Process

| Method | Name | Input/result | Additional right |
| ---: | --- | --- | --- |
| 1 | `QUERY` | writes exact `NevaProcessInfoV1` | `INSPECT` |
| 2 | `SIGNAL` | signal number | `SIGNAL` |
| 3 | `TERMINATE` | terminal status/reason | `SIGNAL` |
| 4 | `DUP_EXIT_EVENT` | returns read-only `Event` handle | `INSPECT` |
| 5 | `RESUME` | no payload | `ADMIN` |

`RESUME` succeeds exactly once for a process created with `START_SUSPENDED`.
Failure to resume before domain termination still produces a normal terminal
process result and signals the exit event.

### ServiceDomain

| Method | Name | Input/result | Additional right |
| ---: | --- | --- | --- |
| 1 | `QUERY` | writes exact `NevaDomainInfoV1` | `INSPECT` |
| 2 | `TERMINATE` | reason and absolute deadline | `SIGNAL` |
| 3 | `DUP_EMPTY_EVENT` | returns read-only `Event` handle | `INSPECT` |

Domain termination is idempotent. It closes admission, cancels queued unpublished
spawns, requests every member to terminate, and becomes empty only after all
threads, address spaces, borrowed IPC windows, handles, service bindings, quota
charges, and scheduler references are released. Deadline expiry escalates to
forced termination but does not publish a false empty event.

### ServicePort, RemoteObject, and ServiceBinding

| Object | Method | Name | Input/result | Additional right |
| --- | ---: | --- | --- | --- |
| `ServicePort` | 1 | `MINT_REMOTE` | `NevaRemoteMintV1`, returns `RemoteObject` | `ADMIN` |
| `ServicePort` | 2 | `BIND` | `NevaServicePortBindV1`, returns `ServiceBinding` | `ADMIN` |
| `ServicePort` | 3 | `QUERY` | writes `NevaServicePortInfoV1` | `INSPECT` |
| `RemoteObject` | 1 | `QUERY` | writes `NevaRemoteObjectInfoV1` | `INSPECT` |
| `ServiceBinding` | 1 | `UNBIND` | no payload | `ADMIN` |
| `ServiceBinding` | 2 | `QUERY` | writes `NevaServiceBindingInfoV1` | `INSPECT` |

A binding is a lease for one port generation, not the stable port authority.
Dropping or explicitly unbinding the lease retires that generation. Only the
current binding may receive or reply. A stale lease returns `STALE` and cannot
unbind a replacement.

### BootBundle

| Method | Name | Result | Additional right |
| ---: | --- | --- | --- |
| 1 | `OPEN_EXECUTABLE` | immutable `File` handle with execute ceiling | `EXECUTE` |
| 2 | `OPEN_MANIFEST` | immutable read-only `File` handle | `READ` |
| 3 | `LIST` | array of `NevaBootArtifactV1` | `ENUMERATE` |
| 4 | `VERIFY` | exact `NevaBootBundleInfoV1` | `INSPECT` |

Bundle names are canonical ASCII capability names, not paths. Opening never
falls through to a mounted filesystem. Artifact handles retain the verified
bundle storage until their final reference is released.

`OPEN_*` takes a caller name pointer and explicit length of 1 through 31 bytes.
`LIST` takes a caller array and entry capacity no greater than 64 and returns the
required count without partial output when capacity is insufficient. Artifact
names are NUL-terminated fixed 32-byte fields, unused bytes are zero, kind is
executable, manifest, or data, and the SHA-256 digest covers the exact immutable
artifact bytes. Artifact flags report the frozen `REQUIRED` and `RECOVERY` bundle
properties. `VERIFY` reports the authenticated descriptor digest and
content-derived bundle ID. Its `EXTERNAL` flag and rollback index are zero for a
kernel-embedded bundle; an external bundle reports both the flag and its
authenticated nonzero rollback index. The binary and signature policy are fixed
by `item-b-boot-bundle-abi.md`; these replies never expose unchecked bytes.

## Atomic spawn specification

`NevaSpawnSpecV1` is a bounded blob of at most 4,096 bytes. Its 64-byte header is
followed by three canonical contiguous regions in this exact order:

1. argument bytes;
2. `binding_count` 24-byte `NevaSpawnHandleV1` records; and
3. the binding-name string table.

Offsets are relative to the beginning of the blob. Gaps, overlaps, integer
overflow, trailing bytes, unknown flags, and nonzero reserved fields are invalid.
Records are byte-decoded and do not require caller alignment. The kernel copies
the complete blob once into bounded kernel memory before parsing, so caller
mutation cannot change a validated field.

The argument region contains exactly `argument_count` nonempty NUL-terminated
strings and no trailing bytes. It is at most 1,024 bytes and contains at most 32
arguments. Strings contain printable ASCII in v1. The kernel constructs the
ordinary `argc`/`argv` page; the child never sees the spawn blob.

`unit_id` and the nonzero `instance_generation` are manager-selected identity
metadata copied unchanged into the startup page. They do not grant authority;
the generation-bound control capability installed by the same spawn transaction
is authoritative for readiness and watchdog messages.

The executable handle names immutable content and requires `READ`, `RPC`,
`EXECUTE`, and `EXECUTE_MAP`. The domain handle requires `ADMIN`. Neither handle
is inherited. The executable is completely validated before any child state is
published.

There are at most 16 bindings. Each binding has:

- one live source handle in the caller;
- a nonzero subset of the source rights and known handle flags;
- transfer mode `COPY=1` or `MOVE=2`; and
- a unique 1-to-31-byte bootstrap name using `[A-Za-z0-9._-]`.

Names, not slot numbers, are the child ABI. The kernel chooses handle slots and
emits the mapping in the startup page. `MOVE` consumes the exact source token only
at commit; a recycled token with the same slot but another generation is not the
same source.

### Spawn commit protocol

The implementation must use this all-or-nothing order:

1. copy and validate the complete blob;
2. pin the factory, domain, executable, and every source capability, validating
   object type, generation, requested rights, flags, and domain ceilings;
3. reserve all domain process/handle/VM quota and all kernel metadata;
4. create the process, address space, Process object, exit event, handle table,
   startup page, and executable image while they remain unpublished;
5. prepare child capability references and source `MOVE` removals under the
   capability lock without making either side observable;
6. atomically commit child handles and source removals, then publish domain
   membership, scheduler state, and the caller's Process handle; and
7. release temporary pins outside locks and start execution unless suspended.

Any failure before step 6 leaves source handles, generations, object references,
domain membership, quotas, scheduler queues, address-space state, and free-page
counts exactly unchanged. No destructor, allocator, ELF validation, page-table
operation, or scheduler publication runs while the capability lock is held.

If publication of the caller's Process handle cannot be reserved in step 3, spawn
does not proceed. A successful spawn can therefore never create an unmanageable
or ambiently PID-addressed child.

## Startup information page

Every capability-native spawn maps one kernel-built page at
`USER_STARTUP_INFO_BASE` (`0x07e01000`). The page is user-readable, nonwritable,
nonexecutable, `DONTFORK`, replaced on exec, and excluded from user `mmap`,
`munmap`, and `mprotect`.

`DONTFORK` means generic VM cloning never propagates this authority metadata.
The fork transaction instead reconstructs a private read-only page with the
child PID, an incremented page generation, and a fresh nonce. Capability-native
exec similarly reconstructs the page before publishing the replacement address
space. A sandboxed fork or exec fails closed if its source page is absent or
malformed. The sealed init-death rescue launch receives a separate startup page
containing only its explicitly installed console capability.

The 64-byte `NevaStartupInfoV1` header is followed by a canonical array of up to
16 `NevaStartupHandleV1` records and a string table of at most 512 bytes. The
complete structure fits in one page; gaps, duplicate names, unknown flags/rights,
and nonzero reserved fields are impossible in a kernel-produced page.

Each record publishes the opaque handle token, exact rights and flags, object type,
and bootstrap name. Userspace discovers `console`, `process`, `domain`, `control`,
`clock`, `boot`, and other declared handles by name. A missing name is
`NOT_FOUND`; libraries must not fall back to fixed slots. The page generation
changes on exec and never authorizes a stale token by itself—the handle table
generation remains authoritative.

The page also carries the manager-selected unit ID and instance generation from
the committed spawn specification. Libraries expose these as immutable metadata
and never accept them as a substitute for the named control capability.

The bootstrap flag identifies the kernel-spawned init instance. Only that startup
page may contain the private root `ProcessFactory` and `BootBundle` authorities.
Ordinary descendants receive only manifest-declared attenuated bindings.

## Domain accounting and process identity

`NevaDomainLimitsV1` fixes hard maxima for process count, total live handles, and
reserved, committed-private, resident, shared-mapped, and pinned pages. A domain
charge is acquired before the corresponding per-process charge becomes visible.
Release occurs exactly once after the last owning resource is detached. Overflow,
zero mandatory limits, values above the factory ceiling, and combinations that
would violate the system reserve fail before domain publication.

A Process object has a nonreusable 32-bit process ID during boot plus a nonzero
instance generation. PID is diagnostic metadata only. Signal, inspect, wait,
terminate, and parent ownership use Process capabilities. The Process object
retains terminal metadata after scheduler teardown until the last handle and
waiter reference is released.

An exit event is level-preserving: once terminal it remains observable to every
authorized duplicate. Querying before exit reports a live state; querying after
exit reports the immutable terminal status. There is no check-then-sleep window
between query and event wait.

## Stable service call protocol

### Port lifecycle

A ServicePort has one stable identity, a nonzero monotonically advancing binding
generation, one interface ID, a queue ceiling no greater than eight, and an
inflight ceiling no greater than 32. At most four service calls per caller process
may be live. One port may pin at most 32 KiB of payload and all ports together may
pin at most 256 KiB. Queue slots, payload pages, borrowed handles, and waiter
references are charged before a call is admitted.

Queued calls dispatch in strict admission order. Reusing a lower internal slot
cannot let a later call overtake an older call; this ordering also applies to
kernel-originated pager `DIRTY`, `PAGE_IN`, and `WRITEBACK` deliveries.

An activatable unbound port may queue calls and signal its activation event. A
nonactivatable unbound port returns `PEER_CLOSED`. Queue exhaustion returns
`LIMIT_REACHED` without transferring a handle or retaining caller memory.

Binding uses an expected generation. A mismatch returns `STALE`. Successful bind
increments the generation, creates one ServiceBinding lease, and makes queued
undispatched calls eligible for the new server. There is never more than one
current binding.

Calls already dispatched to a retired binding complete with `PEER_RESTARTED`.
Their replies and transferred handles cannot cross into the replacement
generation. Calls still queued and never observed by the old server may be
dispatched to the replacement. This distinction is stored in kernel state, not
in user-provided generation fields.

### Register ABI

`SYS_SERVICE_CALL` and `SYS_SERVICE_ASYNC_CALL` use:

| Register | Meaning |
| --- | --- |
| `x0` | `RemoteObject` handle |
| `x1` | interface method |
| `x2` | scalar argument 0 or payload address |
| `x3` | scalar argument 1 |
| `x4` | optional transferred handle |
| `x5` | payload length, zero for scalar-only calls |
| `x6` | absolute monotonic deadline |

`SYS_SERVICE_CALL_PAIR` and `SYS_SERVICE_ASYNC_PAIR` are the append-only v1
extension for a frozen method that owns two capabilities. They use the same
register layout and place a required, distinct second transferred handle in
`x7`. A pair is admitted atomically: both handles require `TRANSFER`, both object
references and all call charges are pinned before queue publication, and either
both caller handles move or neither moves. Supplying zero, an out-of-range token,
or the same token twice returns `INVALID_ARGUMENT` or `BAD_HANDLE` without
consuming either handle.

Payload length is at most 4,096 bytes. The kernel copies or pins the complete
payload before admission and never exposes the caller's raw pointer to the server.
The transferred handle requires `TRANSFER`; ownership changes only when the call
is admitted. Synchronous call returns the service result in `x0` and an optional
reply handle in `x1`. Async call returns a slot 0 through 3.

`SYS_SERVICE_RECV` uses `x0=binding`, `x1=absolute deadline`. It returns status in
`x0`, invocation ID in `x1`, method in `x2`, scalar/payload metadata in `x3-x5`,
and optional borrowed handles in `x6` and `x8`. A one-handle call returns zero in
`x8`. Invocation IDs are binding-generation qualified and cannot alias after wrap
or rebind. `x7` returns the immutable caller PID as authenticated routing
metadata; it does not grant process authority. Both borrows end together on
reply, timeout, cancellation, caller death, server death, or binding retirement.

`SYS_SERVICE_REPLY` uses `x0=binding`, `x1=invocation ID`, `x2=result`, and
`x3=optional reply handle`. Exactly one reply commits. Wrong binding, generation,
or invocation returns `STALE` without consuming the reply handle.

`SYS_SERVICE_WAIT` uses `x0=slot or UINT64_MAX`, `x1=absolute deadline`. It returns
the completed slot in `x0`, service result in `x1`, and optional reply handle in
`x2`. Caller exit cancels queued and dispatched calls, releases every charge and
borrow, and prevents later copy-back into reclaimed memory.

### Locking and cancellation

Port queue/binding state has one IRQ-safe lock. It nests inside neither scheduler,
VM, capability, nor allocator locks. Operations pin object references, reserve
memory and capability-transfer metadata, then take the port lock only to validate
generation and publish queue state. Blocking and destructor work occur after all
locks are released.

Server-domain death retires all its bindings before address-space teardown. It
completes dispatched calls with `PEER_RESTARTED`, removes borrowed receive windows,
and wakes waiters before frames can be reclaimed. Port destruction is possible
only after all RemoteObjects, bindings, queued calls, dispatched calls, activation
references, and admin handles are gone.

## Threat and failure requirements

The B1 implementation and tests must assume:

- the spawn blob changes concurrently while copied;
- handles close, revoke, move, or recycle during validation;
- a malicious executable has adversarial ELF metadata;
- domain limits overflow or race with parallel spawns/exits;
- the caller dies at every spawn publication step;
- readiness is forged by a process outside the current service generation;
- a server dies before receive, after receive, during reply, or during rebind;
- stale binding leases and invocation IDs are replayed after generation wrap;
- queue and async-slot limits are deliberately exhausted; and
- output pointers become invalid while an operation blocks.

Failure injection must cover every allocation, reference acquisition, quota
charge, mapping, child-handle installation, capability move, scheduler publication,
port admission, receive-window construction, and reply-handle commit. Tests compare
exact pre/post handles, generations, references, quotas, queues, address-space
state, free pages, and waiter state.

## B1 acceptance gate

This contract slice is implemented only when:

- production objects use the allocated types and enforce method-specific rights;
- legacy spawn remains an explicit compatibility adapter with no factory/domain
  authority and no implicit inheritance in the new path;
- atomic spawn failure matrices pass at every publication step;
- startup-page consumers use names and reject missing or duplicate bindings;
- process/domain kill, exit, last-handle, and concurrent-wait races pass;
- port activation, crash, rebind, cancellation, stale reply, queue exhaustion,
  and caller/server death pass at 1, 4, and 8 vCPUs; and
- the audit records real capability-native init consumer evidence rather than ABI
  tests alone.

This gate passed on 2026-08-11. B1 is closed; B2-B9 and Item B subsequently
closed. The B7 device-service extension is frozen in
`docs/architecture/item-b-device-services.md`; the derived user-factory and
session policy extension is frozen in `docs/architecture/item-b-session-policy.md`.
