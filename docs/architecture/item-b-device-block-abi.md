# Item B Device and Block Service ABI

Status: device-resource and block-transport ABI v1 frozen 2026-08-11;
production EL0 read/write/flush path implemented 2026-08-13; B4 closed 2026-08-14

Audit source: `AUDIT.md`, architectural roadmap Item B

Shared definitions: `ports/device_abi.h`, `ports/block_service.h`

Implementation plan: `docs/plans/item-b-services-filesystem-boundary.md`

## Scope and current implementation state

This document freezes the B0 boundary from a platform device catalog through one
delegated device and its IRQ, MMIO, and DMA resources to a bounded EL0 block
service protocol. It defines authority, layouts, limits, state transitions,
ordering, ownership, rollback, and terminal failure behavior before migration.

Production constructs the typed catalog and Device/IRQ/MMIO/DMA objects and
delegates the block-device catalog only to supervised `blockd`. Blockd owns the
four QEMU block transports, uses event-backed IRQ delivery and kernel-allocated
no-IOMMU DMA buffers, and publishes four stable `BlockVolume` identities plus
ephemeral shared-memory `BlockQueue` objects. The filesystem volumes refer to
the actual FAT32, ext4, and NevFS devices; the fourth device is isolated scratch
media for destructive read/write/flush tests. EL1 no longer probes a VirtIO
block queue or parses a disk filesystem during normal boot.

`BlockVolume` and `BlockQueue` remain EL0 service interfaces carried by the
remote-object mechanism frozen in `item-b-service-abi.md`; they are not new
kernel object types. Per-open IRQ capabilities now retain an immutable device
reset generation over the boot-lifetime interrupt source, so reset makes old
IRQ/MMIO/DMA capabilities stale without retargeting their handles. Domain stop
masks and detaches an IRQ binding before a new supervised driver can rebind;
object destruction is deferred out of the scheduler lock.

The runtime gate kills and restarts blockd, resets scratch media while an
asynchronous flush is admitted, and forces the operation through the invalidated
driver mapping. The old call terminates once with `PEER_RESTARTED`, the replacement
driver binds fresh resources, and its volume generation reflects the newer device
reset generation. A separate removal transaction withdraws the catalog entry,
invalidates every old resource generation, and leaves old Device handles terminal.
Caller death reclaims orphaned queue mappings, handles, and exact charges. The
allocation-failure matrix covers every typed resource object and handle publication,
MMIO mapping, and DMA buffer allocation without changing heap, PMM, queue, or domain
accounting. A real write/FUA/flush/read/restore/flush sequence supplies durability
ordering evidence. These gates close B4; filesystem-service behavior remains B5.

Filesystem, namespace, mount-provider, file, directory, boot-bundle binary,
signature, and pager/VM-object protocols remain separate B0 work.

## Kernel object allocations

| Value | Object | Purpose |
| ---: | --- | --- |
| 23 | `DeviceCatalog` | bounded view of platform-authorized devices |
| 24 | `Device` | immutable identity plus attenuable resource-opening authority |
| 25 | `Irq` | one interrupt source and generation-safe event binding |
| 26 | `MmioRegion` | one allow-listed device-memory extent |
| 27 | `DmaDomain` | device-scoped allocation and DMA isolation policy |
| 28 | `DmaBuffer` | one pinned, charged, device-authorized buffer |

The catalog is not a global ambient singleton. Bootstrap receives one private root
catalog and delegates filtered catalog or Device capabilities to `devmgr`. A
driver receives one Device and cannot enumerate or open sibling devices.

## Common validation and method rules

All v1 input and output records have exact sizes, versions, magic values, known
flags, and zero reserved fields. Pointer/length inputs are copied once through the
EL0 access boundary before validation. Output is copied only from a complete
kernel snapshot. Unknown rights, methods, enum values, flags, or nonzero reserved
fields fail without state mutation.

Every RPC requires `HANDLE_RIGHT_RPC` plus the method right below. Methods that
return a handle reserve the caller slot before object publication. Returned rights
are the intersection of the parent resource ceiling, method request, factory
ceiling, and caller authority; text or device metadata cannot widen them.

No object method accepts a physical address, interrupt ID, or device-tree path as
authority. Numeric IDs in query replies are diagnostic identity only.

## DeviceCatalog and Device

### Catalog methods

| Method | Input/result | Additional right |
| ---: | --- | --- |
| `QUERY=1` | exact `NevaDeviceCatalogInfoV1` | `INSPECT` |
| `LIST=2` | exact `NevaDeviceCatalogListV1` plus bounded entries | `ENUMERATE` |
| `OPEN=3` | exact `NevaDeviceCatalogOpenV1`, returns Device | `LOOKUP` |

The catalog contains at most 64 entries. `LIST` returns the required count without
partial output if capacity is insufficient. Names are unique, printable ASCII,
NUL-terminated in fixed 32-byte fields, and unused bytes are zero. Enumeration
cookies include the catalog generation; hotplug or policy replacement makes an
old cookie `STALE` rather than retargeting an index.

`OPEN` returns a Device capability only if the entry still has the expected
stable 64-bit device ID and generation. A filtered catalog cannot open a device
outside its immutable allow-list.

### Device methods

| Method | Input/result | Additional right |
| ---: | --- | --- |
| `QUERY=1` | exact `NevaDeviceInfoV1` | `INSPECT` |
| `OPEN_IRQ=2` | exact `NevaDeviceResourceOpenV1`, returns IRQ | `ADMIN` |
| `OPEN_MMIO=3` | exact `NevaDeviceResourceOpenV1`, returns MmioRegion | `ADMIN` |
| `OPEN_DMA_DOMAIN=4` | exact `NevaDmaDomainCreateV1` | `ADMIN` |
| `RESET=5` | exact `NevaDeviceResetV1` | `ADMIN` |
| `REMOVE=6` | exact `NevaDeviceRemoveV1` | `ADMIN` |

One Device has at most eight IRQ and eight MMIO resources. The immutable resource
tables come from validated platform discovery and kernel policy, not caller
addresses. Opening the same resource may return attenuated references to one
underlying object, but exclusive resources admit only one owner domain.

Reset first closes resource admission, masks IRQs, retires event bindings, stops
DMA, and invalidates all mappings. It then performs the platform reset and
increments the nonzero reset generation. Old resource objects become `STALE` and
cannot operate on the reset device. Reset completion does not claim storage
durability.

Remove requires both the current reset generation and catalog generation. It
performs the same synchronous device-stop boundary, makes the Device terminal,
withdraws it from catalog enumeration, decrements the published count, and
increments the catalog generation atomically. Old Device handles return
`PEER_CLOSED`; old catalog cookies return `STALE`; an index can never silently
retarget another device.

## IRQ capability

`NevaIrqInfoV1` reports one immutable INTID, edge/level trigger, polarity,
binding generation, and fixed flags. The raw INTID cannot be used with any other
kernel API.

| Method | Input/result | Additional right |
| ---: | --- | --- |
| `QUERY=1` | exact IRQ info | `INSPECT` |
| `BIND_EVENT=2` | exact `NevaIrqBindV1` | `ADMIN` |
| `UNBIND=3` | exact `NevaResourceGenerationV1` | `ADMIN` |
| `MASK=4` | exact `NevaResourceGenerationV1` | `WRITE` |
| `UNMASK=5` | exact `NevaResourceGenerationV1` | `WRITE` |
| `COMPLETE=6` | exact `NevaIrqCompleteV1` | `WRITE` |

Binding requires a writable Event capability, an expected generation, and the
device's owning ServiceDomain. Success increments the generation and installs one
binding. Replacement, unbind, reset, or domain death retires the old generation
before the Event or driver address space can be reclaimed.

Delivery increments a 64-bit kernel count and signals the Event. Level-triggered
sources and resources with `MASK_ON_DELIVERY` remain masked until `COMPLETE`
acknowledges the exact observed count. A stale or repeated completion returns
`STALE`; it cannot unmask a newer binding. Edge sources preserve count rather than
collapsing repeated interrupts into one boolean notification.

The kernel performs architecture interrupt-controller acknowledge/deactivate.
Device-specific status acknowledgement remains MMIO work by the authorized
driver. No EL0 process runs in interrupt context, and no IRQ lock crosses Event
signal, scheduler wakeup, or driver execution.

## MMIO capability

An MmioRegion has one opaque resource ID, byte length, page offset, immutable
read/write ceiling, and mapping generation. Query does not reveal the physical
base. `NevaMmioMapV1` requests a canonical offset/length subset and read/write
flags.

| Method | Input/result | Additional right |
| ---: | --- | --- |
| `QUERY=1` | exact `NevaMmioInfoV1` | `INSPECT` |
| `MAP=2` | exact map request, returns EL0 virtual address | requested `READ`/`WRITE` |
| `UNMAP=3` | exact `NevaResourceGenerationV1` | `WRITE` |

Offset plus length is overflow-checked and confined to the resource. Mapping is
page-granular internally but the returned view exposes only the authorized byte
range. PTEs are user, device-memory, non-global, nonexecutable, `DONTFORK`, and
outside image, heap, stack, startup, transport, and general mmap regions.
`mprotect` cannot add execute or exceed the original ceiling.

One process has at most its existing eight external SHM/device mappings. A map is
charged before publication. Failure preserves VMA nodes, PTEs, resident/pinned
counts, mapping slots, and generation. Close, exec, process exit, domain death,
device reset, and final object release unmap every view before resource reuse.

## DMA domain and buffer capabilities

DMA modes are `NONE=0`, `BOUNCE=1`, and `IOMMU=2`. A device without an IOMMU may
receive only kernel-owned bounce buffers. It cannot pin caller pages, construct an
arbitrary bus address, or DMA directly into unrelated EL0/shared/kernel memory.

A DmaDomain has at most 64 live buffers and 16 MiB charged bytes. A buffer is at
most 1 MiB, has power-of-two alignment no larger than its length, and declares a
nonempty subset of CPU-read, CPU-write, device-read, and device-write flags.

| Object/method | Input/result | Additional right |
| --- | --- | --- |
| `DmaDomain QUERY=1` | exact `NevaDmaDomainInfoV1` | `INSPECT` |
| `DmaDomain ALLOCATE=2` | exact `NevaDmaAllocateV1`, returns DmaBuffer | `ADMIN` |
| `DmaBuffer QUERY=1` | exact `NevaDmaBufferInfoV1` | `INSPECT` |
| `DmaBuffer MAP_CPU=2` | zero input, returns EL0 mapping | matching `READ`/`WRITE` |
| `DmaBuffer UNMAP_CPU=3` | exact `NevaResourceGenerationV1` | `WRITE` |
| `DmaBuffer SYNC_FOR_DEVICE=4` | exact `NevaDmaSyncV1` | `WRITE` |
| `DmaBuffer SYNC_FOR_CPU=5` | exact `NevaDmaSyncV1` | `READ` |

Allocation reserves domain and process pinned-page/byte quota, PMM frames, IOMMU
entries or bounce metadata, object storage, and caller handle before publication.
Any failure restores every charge and mapping. The device address in the query is
valid only for this DmaDomain and buffer lifetime. In bounce mode it identifies a
kernel-owned bounce extent and cannot be converted into a general physical-memory
capability.

Noncoherent ownership is explicit. `SYNC_FOR_DEVICE` completes CPU writeback and
makes the declared slice device-owned. `SYNC_FOR_CPU` waits/copies back as needed
and makes it CPU-owned. Wrong direction, range, owner, or generation returns
`BAD_STATE` or `STALE`. Reset/domain death revokes device ownership, waits for or
forces the platform-specific DMA stop, and only then releases pages.

## BlockVolume remote interface

`NEVA_BLOCK_VOLUME_INTERFACE_ID` identifies the v1 interface. A filesystem service
receives an attenuated RemoteObject for exactly one volume generation with some
subset of read, write, flush, and discard flags. It receives no Device, MMIO, IRQ,
DMA domain, sibling partition, or catalog authority.

Volume methods are:

| Method | Input/result | Required volume flag |
| ---: | --- | --- |
| `QUERY=1` | exact `NevaBlockVolumeInfoV1` | read |
| `OPEN_QUEUE=2` | exact `NevaBlockQueueOpenV1`, returns BlockQueue RemoteObject | read or write |
| `FLUSH=3` | exact `NevaBlockFlushV1` | flush |
| `DISCARD=4` | exact `NevaBlockDiscardV1` | discard |
| `QUEUE_STATS=5` | exact `NevaBlockQueueStatsV1` | read |

Volume identity is a nonzero 64-bit value derived from the authorized device and
partition identity, not a pathname or probe order. Generation changes on media
replacement, reset, repartition, or recovery that cannot preserve identity. Old
queues and replies become `STALE` or `PEER_RESTARTED` and are never rebound to
different media.

Logical block size is a power of two from 512 through 4096. Physical block size
is a power-of-two multiple of it. Sector count and every request range are
overflow-checked in logical-block units.

`QUEUE_STATS` reports active queues, admitted requests, shared-memory charge, and
the cumulative caller-death reclamation count. It is an accounting snapshot, not
a mutable control surface. The acceptance gate waits for a deliberately orphaned
queue to reach zero active/inflight/charged values and a nonzero reclaimed count.

## Block queue creation

The client supplies two transferable shared-memory capabilities:

- a request ring of exactly one 4 KiB page; and
- a data region no larger than 256 KiB.

`OPEN_QUEUE` uses `SYS_SERVICE_CALL_PAIR`: the request-ring capability is `x4`
and the data-region capability is `x7`. The numeric handle fields in
`NevaBlockQueueOpenV1` identify the same caller-local capabilities and must match
those registers before admission; blockd consumes the kernel-authenticated
borrowed handles returned by `SYS_SERVICE_RECV` in `x6` and `x8`, never the
caller-local token values. This binding prevents payload substitution and makes
the two-capability move atomic.

Both must be private to the client/server pair or sealed against new writable
mappings before queue publication. The ring is writable by both endpoints. The
data region rights match the queue direction: a read-only volume never grants the
server permission to consume client write requests.

Queue depth is 1 through 32. Maximum sectors per request is nonzero and no greater
than 128 or the volume ceiling. The server snapshots and validates both shared
objects, reserves queue/inflight/pinned byte charges and a result handle, then
publishes the queue atomically. Failure leaves transferred handles and mappings
unchanged.

The returned BlockQueue interface supports `QUERY=1`, `KICK=2`, and `CLOSE=3`.
QUERY returns exact `NevaBlockQueueInfoV1`; KICK and CLOSE have zero input bytes.
KICK is a hint after release-publishing requests; missed or coalesced kicks do not
lose work because counters are authoritative. CLOSE rejects new requests and
completes admitted requests, then releases the ring/data references exactly once.

## Ring layout and memory ordering

`NevaBlockRingHeaderV1` is 64 bytes followed by `queue_depth` 64-byte
`NevaBlockDescriptorV1` records. Unused bytes in the page are zero at creation.
The magic, version, sizes, depth, queue generation, volume ID, flags, and reserved
fields are immutable after queue validation.

The client is the single request producer and completion consumer. Blockd is the
single request consumer and completion producer. Counters are monotonically
wrapping `uint32_t` values. Distances are computed modulo 2^32 and must never
exceed queue depth. An impossible distance is a protocol violation that fails the
queue and all admitted requests.

The client may publish a descriptor only when
`request_producer - completion_consumer < queue_depth`; therefore a slot is not
reused until its prior completion is consumed. It writes the complete descriptor,
performs a release store to `request_producer`, and kicks. Blockd acquire-loads
that counter, validates and snapshots the descriptor, then release-stores
`request_consumer`.

Completions are published in request order. Blockd writes status, transferred
bytes, and the queue generation, then release-stores `completion_producer`. The
client acquire-loads it before reading results and release-stores
`completion_consumer` after consuming. Neither side trusts mutable descriptor
fields after its snapshot.

`request_id` is nonzero and unique among live requests. `user_cookie` is opaque
and returned unchanged. Read/write data offsets and lengths are confined to the
data region, do not overlap another live request, and equal sector count times
logical block size. Flush has zero sector/data fields. Discard has a sector range
and zero data fields. Unknown opcode/flags, nonzero reserved fields, range
overflow, or rights mismatch completes that request with `INVALID` without device
I/O.

## Durability and ordering

Requests enter device order by request counter. A successful write completion
means the device accepted the data, not that it is durable, unless `FUA` was
authorized and honored. A successful flush completion means all writes submitted
before that flush are durable before any write submitted after it is reported
durable. Unsupported flush is never reported successful.

Filesystem journal commit follows data/write, flush, commit-record write, flush.
Blockd, adapters, and filesystem services must preserve this sequence across the
remote queue. Queue batching may improve throughput but cannot reorder across
flush/FUA barriers.

Discard is advisory only after successful completion and cannot cross the volume
range. Failure or unsupported discard leaves logical data semantics unchanged.

## Death, reset, and cancellation

Client death closes its queues and releases shared-memory handles, mappings, and
payload charges after blockd can no longer access them. Blockd identifies dead
owners through the bounded process snapshot before accepting more work. Blockd
death completes every queued or inflight service call once with
`PEER_CLOSED`/`PEER_RESTARTED`; it never leaves a filesystem waiter blocked.
Driver-domain stop resets the VirtIO transport and observes device status zero
before the process reaper may release DMA pages, then masks IRQ delivery and
retires queue and volume generations. Failure to prove transport quiescence is a
fail-stop kernel condition rather than permission to reclaim device-visible pages.

A replacement blockd may rebind the stable service port, but an old BlockQueue is
ephemeral and never recovers across restart. A BlockVolume may be republished with
the same stable identity with the current device reset generation only after
device identity and partition geometry match. Current read-only filesystem
providers reopen their bounded shared regions as a new queue and retry once after
`STALE`/`PEER_RESTARTED`; writable recovery still occurs above blockd before a
mount provider is rebound.

No device, IRQ, DMA, port, scheduler, VM, or capability lock is held across block
service execution, a device wait, flush, cancellation wakeup, or destructor.
Teardown pins the next object, removes publication under the owning lock, releases
the lock, and performs blocking/unmap/destructor work afterward.

## Failure matrix and acceptance gate

The runtime test directly covers driver kill/rebind, reset-generation staleness
for IRQ/MMIO/DMA resources, reset after an admitted operation, one in-flight
terminal result, block queue reopen, caller-death reclamation, device removal, and
real post-restart filesystem reads at 1/4/8 vCPUs. Invalid descriptor and range
tests cover request snapshot rejection without device I/O. Destructive scratch
media tests cover write, FUA, flush, read verification, restoration, and a final
recovery flush.

The allocation matrix injects failure at catalog open, every IRQ/MMIO/DMA-domain
object and handle publication, MMIO VMA/page-table installation, and DMA object,
frame, quota, and handle publication. Each failure compares exact heap and PMM
availability plus resource counters before continuing through the real service
path.

This slice is implemented only when:

- no migrated driver can obtain arbitrary MMIO, IRQ, physical, or DMA authority;
- bounce-only behavior is enforced on QEMU virt and other no-IOMMU targets;
- kill/reset/rebind races pass with one terminal completion at 1, 4, and 8 vCPUs;
- real filesystem format/recovery tests run through EL0 blockd and the bounded
  queue, including flush-order evidence; and
- transitional `NEVA_OBJECT_DRIVER`, `NEVA_OBJECT_BLOCK`, and direct filesystem
  access to kernel block adapters leave the normal boot path.

Closure evidence on 2026-08-14: the strict cross-build and all 25 host tests pass;
all eight sanitizer fuzz domains pass; two isolated builds match across 104
artifacts;
the capability-native allocation-failure suite passes 35/38/42 checks at 1/4/8
vCPUs; and three consecutive focused SMP-8 runs pass 42/42 checks, including every
B4 death/reset/removal/durability marker. B4 is closed. Item B remains open at B5.
