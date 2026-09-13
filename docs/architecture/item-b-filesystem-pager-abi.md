# Item B Filesystem, Namespace, and Pager-Entry ABI

Status: B0 ABI v1 frozen and B0 gate closed 2026-08-11; production EL0
filesystem/provider boundary implemented and B5 gate closed 2026-08-14; B6
per-unit namespace enforcement and remote eager-exec bridge closed 2026-08-14

Audit source: `AUDIT.md`, architectural roadmap Item B

Shared definitions: `ports/neva_abi.h`, `ports/filesystem_service.h`

Implementation plan: `docs/plans/item-b-services-filesystem-boundary.md`

## Scope and implementation status

This document freezes the capability-rooted filesystem boundary needed by Item B
B5/B6 and the pager entry needed to start Item C C6. It fixes object and interface
identities, bounds, path semantics, rights, authenticated-subject rules,
generation behavior, ownership, cancellation, restart, and terminal outcomes.

Supervised FAT32, ext4, and NevFS processes now validate their real media through
EL0 `BlockVolume`/`BlockQueue` calls and publish typed `MountProvider`,
`Directory`, `RemoteFile`, and `PagerFile` capabilities. Vfsd validates all three
providers, publishes a typed five-mount `NamespaceView`, performs bounded
component traversal and normalization, and stays out of shared-memory file data
transfer. Vfsd owns the synthetic `dev/null` and `proc/self` objects without
returning policy to EL1. Providers reopen their bounded block queue and retry once
after a blockd restart. The same stable namespace capability has been exercised
after blockd, NevFS provider, and vfsd restarts. Corrupt
FAT32 geometry, unsupported ext4 incompatibility bits, and inconsistent NevFS
free counts fail before provider readiness. EL1 no longer parses disk formats in
normal boot.

NevFS additionally exposes a bounded writable overlay whose create, explicit-
offset write, resize, rename, hard-link, unlink, and sync operations serialize in
the provider. Its checksummed write-ahead record uses payload/commit/home/clear
ordering with flush barriers. The runtime gate kills the provider after a durable
commit record but before home installation, then requires replay and reads the
surviving hard link through the original namespace capability. FAT32 and ext4
mint sparse read-only method ceilings; an attempted write is rejected before
provider delivery. An executable NevFS file mints a stable `PagerFile`; creating
the C6 VM object remains explicitly `NOT_SUPPORTED`. B6 production services use
manifest-derived per-unit views and receive no implicit VFS, system, console, or
catalog grants. Authd's production account reads and provisiond's verification
use their account-only remote views. `SYS_EXEC` is capability-only, and the B6
PagerFile bridge seals provider-read bytes into an immutable executable `File`;
EL1 accepts the typed execute-authorized file and performs no pathname lookup.
B9 removed the global VFS catalog entry and kernel pathname-spawn syscalls from
production, so the legacy EL0 path helper has no production authority source.

The C6 `VmObject`, frame-grant, fault-cookie, dirty, and invalidation protocol is
deliberately not allocated here. Item B's pager obligation ends at the
authorized, stable `PagerFile` entry and eager executable handoff without a
kernel VFS or pathname; Item C C6 owns the kernel fault protocol and EL0 page
cache built on that entry.

## Append-only allocations

### Object types

| Value | Type | Stable identity |
| ---: | --- | --- |
| 29 | `NamespaceView` | immutable mount graph and root authority |
| 30 | `Directory` | provider, object, and directory generation |
| 31 | `RemoteFile` | volume, object, and object generation |
| 32 | `FileDescription` | ephemeral sequential offset and open state |
| 33 | `MountProvider` | volume identity and validated mount generation |
| 34 | `PagerFile` | immutable file identity, size, protection ceiling, and pager port |

These are typed client capabilities even when calls are transported through the
generic `RemoteObject` mechanism. A service reply cannot choose the kernel object
tag. Minting validates the declared interface ID and installs the matching tag.
Legacy `VFS` and `FILE` ABI values remain reserved as 3 and 4 and never alias
these families; B9 removed their policy-bearing implementations from the
production kernel.

### Interface IDs

| Interface | Value |
| --- | ---: |
| `Namespace` | `0x4e4556414e535031` (`NEVANSP1`) |
| `Directory` | `0x4e45564144495231` (`NEVADIR1`) |
| `File` / `FileDescription` | `0x4e45564146494c31` (`NEVAFIL1`) |
| `MountProvider` | `0x4e4556414d4e5431` (`NEVAMNT1`) |
| `PagerFile` | `0x4e45564150475231` (`NEVAPGR1`) |

Interface IDs authenticate a protocol family; they are not authority. The
capability's immutable generic and filesystem-rights ceilings still gate every
operation before delivery.

### Bounds

| Resource | v1 bound |
| --- | ---: |
| submitted path | 1,024 bytes |
| component | 255 bytes |
| expanded path | 4,096 bytes |
| symlink expansions | 16 |
| enumeration records per call | 64 |
| inline control data | 4,096 bytes |
| shared I/O region per call | 256 KiB |
| mounts per namespace view | 64 |
| grants per namespace view | 64 |

All counts and byte ranges are validated with subtraction-before-addition. An
unknown flag, right, method, enum, nonzero reserved field, mis-sized fixed record,
overlap, wrap, unaligned shared range, or range outside its supplied data-region
capability returns `INVALID_ARGUMENT` before state mutation.

## Authority and method rights

Every operation requires `RPC` plus the listed right. The kernel validates the
outer capability ceiling before queueing. The filesystem service validates the
filesystem ceiling and the kernel-authenticated subject before acting or minting
a result.

### NamespaceView

| Method | Operation | Additional right |
| ---: | --- | --- |
| 1 | query immutable view identity/generation | `INSPECT` |
| 2 | derive an attenuated immutable view | `ADMIN` |
| 3 | resolve/open-at | `LOOKUP` plus requested result rights |
| 4 | create-at | `CREATE` |
| 5 | unlink-at | `REMOVE` |
| 6 | rename-at | `RENAME_LINK` |
| 7 | link-at | `RENAME_LINK` |
| 8 | stat-at | `METADATA_READ` |
| 9 | atomically replace mount graph | `MOUNT_ADMIN` |

`DERIVE` may remove mounts, shorten the root, remove grants, make providers
read-only/no-execute, and reduce rights. It cannot add a provider, widen a root,
re-enable execute, or increase a right. Replacement requires a separate
nontransferable mount-administration capability; possession of an ordinary view
does not imply method 9 authority.

### Directory

| Method | Operation | Additional right |
| ---: | --- | --- |
| 1 | query stable identity and generation | `METADATA_READ` |
| 2 | lookup one child | `LOOKUP` |
| 3 | bounded enumeration | `ENUMERATE` |
| 4 | create one child | `CREATE` |
| 5 | remove one child | `REMOVE` |
| 6 | change metadata | `METADATA_WRITE` plus dedicated policy grant |
| 7 | atomically rename one child | `RENAME_LINK` |
| 8 | atomically add one hard link | `RENAME_LINK` |

### RemoteFile and FileDescription

| Object/method | Operation | Additional right |
| --- | --- | --- |
| file 1 | query identity, size, metadata | `METADATA_READ` |
| file 2 | explicit-offset read | `READ_DATA` |
| file 3 | explicit-offset write | `WRITE_DATA` |
| file 4 | create sequential description | requested data rights |
| file 5 | resize | `WRITE_DATA` |
| file 6 | sync | `WRITE_DATA` |
| file 7 | change metadata | `METADATA_WRITE` plus dedicated policy grant |
| file 8 | open pager entry | `EXECUTE_MAP` or authorized mapping right |
| description 1 | query offset/state | matching data right |
| description 2/3 | sequential read/write | `READ_DATA` / `WRITE_DATA` |
| description 4 | seek | matching data right |
| description 5 | sync | `WRITE_DATA` |

A `FileDescription` is generation-specific and becomes `PEER_CLOSED` after
provider death. It is never rebound to a replacement service. A `RemoteFile` may
be reconstructed only under the mount-provider restart rules below.

### Pager-backed exec syscall boundary

`SYS_EXEC` register `x0` is an opaque executable handle, not a user pointer or
pathname. Ordinary runtime callers pass a pager-backed executable `VmObject`
carrying `READ | RPC | EXECUTE_MAP`. EL0 prefaults its bounded ELF metadata and
writable initializer pages; EL1 maps immutable segments from the VMO and
privately initializes writable data before its existing atomic commit. `x1`
and `x2` select the bounded argument byte region. `x3 == 0` retains the legacy
space-delimited form; a nonzero `x3` declares the exact count of NUL-terminated vector entries.
Entries may be empty; whitespace inside an argument is preserved.
An invalid token, wrong object family, attenuated right, unreadable argument
buffer, malformed ELF, or allocation failure leaves the running image and its
close-on-exec set unchanged. Successful commit applies close-on-exec normally.

`SYS_EXEC_IMAGE=67` is the append-only Silt extension of this transaction. In
addition to the executable and argument vector, `x4` and `x5` select at most one
page of caller-owned handoff bytes. Neva treats the bytes as opaque, copies them
before commit, and maps the result read-only at `USER_EXEC_INFO_BASE`. Silt owns
the versioned contents used to reconstruct environment and descriptor state.
An absent or invalid handoff leaves the old image intact; successful commit
publishes argv, the handoff page, and the close-on-exec result together.

`neva_exec_path_compat` remains source compatibility for non-production test
applications, but B9 removed its global VFS authority source and both kernel
pathname-spawn syscalls. Production consumers ask the remote file for its
`PagerFile`, then request method 2, `CREATE_VM_OBJECT`. `SYS_EXEC` consumes that
object without a pathname, whole-file buffer, or EL1 VFS call. PagerFile method
3 and ServicePort method 5 remain reserved append-only ABI holes. Only verified
BootBundle `File` objects use the eager loader during fixed bootstrap before the
pager graph exists.

### MountProvider and PagerFile

| Object/method | Operation | Additional right |
| --- | --- | --- |
| provider 1 | query volume/root identity | `INSPECT` |
| provider 2 | open root directory | `LOOKUP` |
| provider 3 | query health | `INSPECT` |
| provider 4 | flush | `WRITE_DATA` |
| provider 5 | remount read-only | `ADMIN` |
| provider 6 | prepare unmount | `ADMIN` |
| pager 1 | query stable file/pager identity | `INSPECT` |
| pager 2 | create C6 `VmObject` | `EXECUTE_MAP` and requested protection |
| pager 3 | reserved; eager executable snapshot retired | none |
| pager 4 | query bounded C6 cache policy and counters | `INSPECT` |

`CREATE_VM_OBJECT` uses the frozen C6 Pager/VMO protocol. It never invokes the
EL1 VFS or eagerly opens the path as a fallback. `QUERY_CACHE` accepts exactly
one `NevaPagerCacheInfoV1` record and reports the stable backing identity,
dedicated quota, current resident-entry count, Pager hit/miss/invalidation
counters, deterministic policy evictions, and skipped busy victims. The method
is observational and cannot widen the PagerFile's mapping authority.

## Wire and transport rules

Fixed records in `ports/filesystem_service.h` are little-endian. Remote services
decode untrusted payloads bytewise and validate exact sizes before reading a
field. Control calls use the service-port payload ceiling. File data and
enumeration strings use a quota-charged shared region or page grant named by a
typed capability, offset, and length. No wire field is an EL0 pointer meaningful
in another process.

The authenticated call envelope contains the kernel-supplied caller credential,
caller service-domain identity, port generation, interface ID, remote object ID,
object generation, and immutable rights ceiling. A proxy cannot replace these
fields. Caller-supplied UID, GID, PID, unit ID, path owner, or interface ID is
data only and never authorizes an operation.

Successful operations publish one complete result and any returned handle
atomically. Insufficient output capacity returns the required count/length and no
partial records or handle. Copy-to-user failure closes the unpublished result
handle and leaves provider state unchanged unless the operation's documented
durability commit already occurred; mutation protocols therefore separate commit
status from result delivery.

## Capability-rooted resolution

`NevaFsResolveV1` contains a `Directory` handle or zero for the view root and one
explicit-length path region. Path bytes are UTF-8 restricted in v1 to canonical
ASCII bytes `0x20..0x7e` excluding NUL and backslash. `/` is the only separator.
An empty submitted path is invalid.

Resolution performs one bounded transaction:

1. snapshot the namespace, root, start-directory, mount, and provider generations;
2. validate the whole path and normalize repeated `/` and `.` components;
3. reject every `..` component before provider calls;
4. walk only from the supplied directory/root using `LOOKUP` authority;
5. expand at most 16 symlinks and at most 4,096 total bytes;
6. interpret an absolute submitted path or absolute symlink at the immutable view
   root, never at a machine-global root;
7. enforce `NOFOLLOW`, `BENEATH`, `NO_XDEV`, and `DIRECTORY` at every step; and
8. revalidate every observed directory, mount, and provider generation before
   atomically publishing the result capability.

`BENEATH` rejects an absolute submitted path and any absolute symlink. `NO_XDEV`
returns a dedicated cross-device `NOT_SUPPORTED` result in v1; it never silently
stops at a mount point. `DIRECTORY` rejects a non-directory terminal object.
`NOFOLLOW` applies to the terminal component; intermediate symlinks still obey
the common depth and authority rules.

The resolver never follows a provider reply naming a capability outside the
view's provider set. Every returned child identity must be minted by the provider
capability already selected for that step. A stale generation restarts at most
once from the original immutable snapshot; a second conflict returns `STALE`.

Rename and link pin both directories, validate both generations, and acquire the
provider mutation lock in ascending `(volume_id, object_id)` order. Different
volume identities return `NOT_SUPPORTED` without mutation. Replacement, source
removal, target insertion, journal commit, and returned generations are one
provider transaction.

Enumeration cookies authenticate provider ID, directory ID, directory generation,
and next position. They are opaque to callers. A generation mismatch returns
`STALE`; a service never guesses a new position that could skip or repeat an
attacker-controlled entry.

## Stable identity and rights

Cache and live-object identity is `(volume_id, object_id, object_generation)`.
Paths, names, directory offsets, PIDs, and service generations are never file
identity. A volume identity is derived from validated immutable filesystem
identity plus the delegated `BlockVolume` identity; mounting the same bytes on a
different unauthorized volume cannot alias existing objects.

The result rights are:

```text
requested rights
  intersect starting namespace/directory ceiling
  intersect provider/mount read-only and execute policy
  intersect authenticated subject permissions
  intersect object-specific maximum rights
```

An empty intersection fails `ACCESS_DENIED`; minting never substitutes broader
legacy `HANDLE_RIGHT_ALL`. Chmod/chown can reduce access for future lookups but
cannot widen a live capability. Administrative revocation is required to revoke a
live grant. UID 0 does not imply mount, metadata, device-node, setuid-execute, or
provider-mint authority.

## Namespace construction and per-service views

A namespace view is immutable after publication. Vfsd prepares a complete sorted
mount table and grant table off to the side, validates root reachability, provider
types/generations, nonoverlap of writable grants, read-only executable content,
quota ceilings, and rights attenuation, then swaps one generation. Allocation or
provider failure leaves the prior view published.

`Root=empty` has no mounts and is the default. `Root=system-ro` includes only the
immutable system provider and cannot contain a writable alias. State, runtime,
temporary, device, proc, and preopened grants are separate capabilities attached
at declared presentation points. A child receives only the sealed result view;
it does not receive mount administration or provider enumeration.

Existing directory and file capabilities retain their original object identity
after a view replacement. New name resolution uses the new graph. No replacement
retargets an already-open capability.

The earlier empty, system-ro, and account-only object-ID ranges remain reserved
for ABI compatibility and focused regression evidence. Production views use
`NEVA_NAMESPACE_UNIT_VIEW_BASE + unit_id`. Each capability is named `fs.root`,
is nontransferable, and exposes only `QUERY` and `RESOLVE`.

Vfsd parses the same verified manifest artifact as initd and derives root
fallback, all declared filesystem rules, and `PrivateTmp` from the bounded unit
identity. Rule targets use longest component-prefix matching and map the suffix
to the declared source beneath the NevFS provider. `Root=system-ro` supplies the
read/metadata/execute fallback; `Root=empty` supplies none. Read-write, state,
runtime, and temporary ceilings exclude execute-map. `ReadOnlyNoExec` is the
append-only manifest kind used for account data. `Directory` grants only lookup,
enumeration, and metadata-read rights; a more specific leaf rule is still
required to read file data. Query reports the rights union for diagnostics,
while resolution enforces the selected path-specific ceiling.

Private temporary state is bounded and indexed by unit, so identical `/tmp`
paths in different views name different objects. Authd cannot resolve another
unit's temporary file. Authd and provisiond receive account-only views; shell and
the hostile consumer receive system-ro roots plus only their declared state
grants. Factory-spawned services and their fork descendants cannot recover the
bootstrap catalog through `SYS_NS_LOOKUP`. Console, system, device, and bundle
capabilities exist only when named in the compiled unit manifest; B9 removed the
compatibility VFS entirely. These boundaries and denials reconstruct unchanged
after vfsd restart.

## Mount, I/O, durability, and restart

A provider publishes `READY` only after full superblock/geometry validation,
journal recovery, device-generation validation, and required flush barriers. A
writable provider reports a write or metadata operation complete only after its
existing P1.4 ordering contract permits that result. `dirty_bytes` is diagnostic;
zero does not replace a successful `FLUSH` completion.

Provider death has one terminal path:

- queued and in-flight calls complete once with `PEER_CLOSED`;
- ephemeral descriptions and enumeration cookies become stale permanently;
- new resolution through the mount fails `PEER_CLOSED` or a sealed read-only
  recovery view;
- dirty state is never described as durable without the acknowledged barrier;
- BindsTo dependents receive the provider terminal event; and
- every shared range, call slot, waiter, reference, and quota charge is released
  exactly once.

A read-only provider may rebind its stable mount identity after proving the exact
volume identity and a monotonic generation. A writable provider may rebind only
after reset completion, journal recovery, volume identity validation, and a new
health generation. Old replies return `PEER_RESTARTED`. A process reaching
`READY` with the same unit name is insufficient.

## Pager entry and dependency safety

`NevaPagerFileInfoV1` seals volume/object/generation, byte size, maximum
protection, pager service-port identity, and read/write-shared/execute ceiling.
The filesystem service creates it only from an already-authorized live file
capability. Vfsd and init are not in the data or fault path.

Pager-critical services use wired, quota-bounded anonymous/bootstrap mappings.
The dependency graph records the pager service domain and every block/provider
domain below it. A requested mapping whose fault path would reach its own domain
or a dependent pager is rejected before publication. C6 must revalidate this
cookie on each fault and must complete unmap, exec, caller death, pager death,
cancellation, and recursion through one terminal waiter path.

## Ownership, accounting, and lock order

| Resource | Owner and charge | Release point |
| --- | --- | --- |
| namespace/mount graph | vfsd domain | last view and admin transaction reference |
| remote object identity | filesystem provider domain | last remote capability or provider teardown |
| service-call payload | caller process and domain | terminal reply/cancel/death path |
| shared I/O region | creating process/domain; peer borrows | terminal call and unmap acknowledgement |
| directory enumeration data | caller process/domain | call completion |
| cached file frame | filesystem pager domain cache quota | eviction/invalidation/provider teardown |
| pager fault frame | C6 `VmObject`/mapping owner | unmap/object destruction after pager handoff |
| block request and bounce bytes | caller/provider and blockd domains | terminal block completion/reset/death |

The global order is:

```text
capability pin -> service-port state -> namespace snapshot -> provider object
state -> shared-region bookkeeping -> block-queue submission
```

Code may acquire only the next lock while retaining an earlier one. No EL1 or EL0
lock is held across receiver execution, IPC wait, pager wait, block I/O, journal
flush, user copy, allocation, destructor, or scheduler handoff. Provider mutation
locks use ascending stable identity. Cancellation marks terminal state under the
owning state lock, detaches resources, and performs wakeups/destruction outside.

## Confused-deputy and failure matrix

| Threat | Required fail-closed evidence |
| --- | --- |
| malicious manifest widens a grant | compiler and init decoder reject widening; spawn receives no view |
| compromised init child forwards a root | nontransferable root and move-only handoff reject copy |
| forged caller UID/PID/unit | kernel-authenticated envelope controls subject checks |
| path `..`, NUL, overflow, or symlink escape | bounded resolver returns `INVALID_ARGUMENT`/`ACCESS_DENIED` with no provider escape |
| malicious provider returns foreign capability | interface, mint authority, provider set, object ID, and generation reject it |
| concurrent rename/mount replacement | generation revalidation or atomic provider transaction; never partial publication |
| stale enumeration cookie | `STALE`, no guessed continuation |
| disk metadata corruption | full format validation before root publication |
| restart during call/I/O/fault | one old-generation terminal result and exact charge release |
| queue/shared-region exhaustion | `LIMIT_REACHED`/`QUOTA_EXCEEDED`, no partial pin or handle transfer |
| DMA or block corruption | B4 typed resource and block-ring validation, no raw DMA authority |
| pager recursion or pager death | prepublication dependency rejection or one terminal C6 fault failure |

Every allocation and publication point in namespace derivation, remote-object
minting, enumeration, mutation, shared I/O, provider binding, and pager entry must
be injectable. The pre/post oracle includes handles, object references, namespace
generation, provider generation, directory generation, service queue slots,
shared/pinned bytes, block requests, dirty state, and domain/process quotas.

The B5 runtime gate proves normalized nested traversal, bounded enumeration,
sparse read-only method ceilings, synthetic files, executable/PagerFile identity,
successful writable mutations, conflict rollback before commit, flush-ordered
journal commits, committed-record replay after provider death, queue reopen, and
provider/vfsd restart recovery through the original stable capabilities at
1/4/8 vCPUs. The first B6 slice additionally injects eager executable-load
preparation failure and proves both commit and rollback through a preopened
BootBundle file capability. The empty-view slice proves a nontransferable root
cannot resolve NevFS, dev, proc, or account paths, rejects traversal escape, lacks
mutation and mount-administration methods, and preserves the same denial after
vfsd restart. The system-ro slice resolves and reads the system provider root,
obtains an execute-authorized file, denies the full compatibility mount names and
write rights, rejects traversal, and preserves its identity/read-only ceiling
after vfsd restart. The account-view slice proves actual passwd/shadow reads,
denies sibling system and synthetic paths, traversal, write, execute, directory
mutation, and mount replacement, then repeats the account read/write boundary
after vfsd restart and completes an auth login request through that restarted
path. The closing gate additionally creates and removes state-grant data, proves
cross-unit private-temp and ambient-catalog denial, verifies provisiond's
account-only cutover, and executes a real remote PagerFile VMO through
capability-only `SYS_EXEC`. The historical B6 snapshot bridge is retired by C9.

## B0 performance baseline contract

`test_item_b_baseline` is the reproducible QEMU-relative pre-migration workload.
It reports architectural counter frequency; median and p99 of 256 synchronous
legacy endpoint round trips after subtracting the median bounded System-RPC clock
pair (raw and clock figures are retained); and ticks for a sequential 1 MiB, 4 KiB-block
create/write/seek/read/unlink flow through the current mounted filesystem. The
runner records CPU count, QEMU Cortex-A72 model, and current uncontrolled scheduler
placement. Media are private per run.

These values are a comparison baseline, not a hardware claim and not proof of an
EL0 service boundary. B1 adds affinity-controlled same-core/cross-core and
contention cases when service domains/ports can bind placement. B4/B5 rerun the
same complete storage workload through EL0 block/filesystem paths and add flush,
metadata, and failure cases. B7 closes the network, compositor, and input
workload boundary in `docs/architecture/item-b-device-services.md`.

No permanent EL1 exception is accepted without a named end-to-end workload,
median/p99/throughput on QEMU and supported physical ARM64 hardware, the optimized
IPC/shared-ring result, an explicit budget, and a reviewed trusted-code/blast-
radius exception in `kernel-model.md`.

The closing 2026-08-11 QEMU matrix used a 62.5 MHz architectural counter and
private media. Ticks include QEMU scheduling effects; placement was uncontrolled:

| vCPUs | IPC median | IPC p99 | 1 MiB write | 1 MiB read | reporting CPU |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 3,134 | 5,918 | 871,047,372 | 12,118,824 | 0 |
| 4 | 13,172 | 320,118 | 897,905,107 | 16,956,535 | 1 |
| 8 | 128,429 | 2,202,667 | 1,065,976,216 | 36,569,759 | 4 |
| 8 repeat | 162,712 | 2,444,389 | 1,098,627,317 | 31,221,935 | 4 |

The large SMP tail and run-to-run spread are findings for the affinity/queue work
in B1, not grounds for retaining service policy in EL1.

## B0 gate

B0 closed after all Item B headers compiled in both freestanding production and
native ABI tests, shared production decoders/fuzzers covered every untrusted
format, and the current 1/4/8-vCPU baseline was recorded. The closing gates were
24 host tests, seven 5,000-input sanitizer fuzz domains, 58/61/65 full QEMU checks
at 1/4/8 vCPUs plus a second 65-check 8-vCPU run, and reproducibility across 95
artifacts. Runtime construction and migration belong to B1-B9.
