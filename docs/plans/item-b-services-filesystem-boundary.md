# Audit Item B: Isolated Services and Filesystem Boundary

Status: complete as of 2026-08-14; B0-B9 and Item B are closed

Audit source: `AUDIT.md`, architectural roadmap Item B

Architecture source: `docs/architecture/kernel-model.md`

VM dependency: `docs/plans/item-c-vm-process-primitives.md`, milestone C6

## Goal

Move policy-bearing services out of EL1 and replace the current launch script with
a capability-native service manager. The resulting system must provide:

- one small, supervised EL0 init process that owns service policy;
- declarative, bounded, versioned unit definitions and transactional dependency
  handling;
- parallel and on-demand activation without using timing or process IDs as
  readiness signals;
- explicit restart, watchdog, rate-limit, shutdown, and recovery behavior;
- stable service capabilities that remain valid across a permitted service
  restart;
- an immutable, bounded bootstrap path that does not require the root filesystem;
- block drivers, filesystem implementations, namespace policy, and page-cache
  policy in isolated EL0 processes;
- per-service filesystem views rooted in directory capabilities, with no ambient
  global filesystem handle; and
- a real EL0 filesystem/pager boundary that can safely support Item C milestone
  C6 without calling a kernel VFS from the page-fault path.

Item B is not complete merely because `init` parses more configuration or because
filesystem source files move between directories. The protection boundary must be
enforced by distinct EL0 address spaces and least-authority capability sets, and
the former EL1 implementations must be removed from the normal runtime path.

The repository already records Item C milestones C0-C5 as complete. This plan is
therefore the prerequisite for C6, not C5. C6 may begin after the B6 filesystem
boundary gate below passes; Item B remains open until the later device and process-
policy migrations also pass.

## Current implementation and gaps

The plan is based on the current tree:

- `core/kmain.c` probes block devices, parses and mounts FAT32, ext4, and NevFS,
  builds a global mount table, creates devfs/procfs, initializes the kernel
  nameserver, initializes normal-runtime devices, spawns `authd`, and then spawns
  `init`.
- Every ordinary spawn receives console, global VFS, and system handles with all
  rights. A child also receives a PID-bound endpoint for its parent in a fixed
  slot. This is ambient authority, not a service sandbox.
- `task_spawn_ext()` accepts a path-like name. EL1 searches every registered VFS,
  opens the executable, reads the complete file into the kernel heap, and then
  loads it. Neither the caller nor the child supplies an executable capability or
  a filesystem view.
- `apps/init.c` reads a 512-byte `init.cfg`, ignores `after=`, spawns declarations
  sequentially, yields once after each spawn, and then spins forever. It does not
  establish readiness, observe child exit, stop services, restart failures, enforce
  limits, or enter a defined recovery target.
- Service discovery is a 16-entry EL1 global registry. Names are treated as
  discovery and authority at once. Published endpoints contain an immutable PID,
  so all clients must rediscover a service after it restarts.
- `core/mountvfs.c` performs global absolute-path and bare-name lookup in EL1.
  Bare names search mounts in order, namespace views are not process-specific, and
  mount policy shares the kernel fault domain.
- Filesystem objects are EL1 `NevaObject` implementations. The current RPC
  machinery has no general representation for a capability whose implementation
  lives in an EL0 service.
- The kernel has no IRQ, MMIO, or bounded DMA delegation objects suitable for an
  isolated driver; no service-lifetime domain equivalent to systemd's cgroup
  ownership; and no atomic spawn operation that installs only an explicit handle
  set.
- Current blocking waits, typed events, close-on-exec flags, endpoint peer-death
  behavior, quota accounting, and transactional exec provide useful foundations,
  but do not by themselves supply the missing service boundary.

These transitional paths remain supported during migration, but no new service
may depend on the global VFS, global nameserver, fixed bootstrap handle numbers, or
PID-based endpoint discovery.

## Design principles

### Policy in EL0, enforcement in EL1

EL1 owns only mechanisms that cannot safely be delegated: address-space creation,
capability validation and transfer, scheduling, process lifecycle, IPC, events,
frame ownership, page-table installation, IRQ routing, and bounded MMIO/DMA grants.

EL0 owns unit policy, dependency selection, restart decisions, device matching,
mount layout, path resolution, filesystem parsing, access policy, cache eviction,
writeback policy, service discovery policy, and recovery targets.

### Capabilities are authority; names and paths are labels

A unit name, service name, PID, device label, path, inode number, or pager cookie
does not grant authority. Authority always arrives as an opaque process-local
capability. Names and paths select objects only inside an already-authorized
catalog, namespace view, or directory capability.

### Default deny at process construction

A new process starts with an empty handle table except for capabilities explicitly
listed in its validated spawn specification. There are no implicit handles 1-3,
no implicit parent endpoint, and no implicit global filesystem or nameserver.
Standard input/output, clocks, logging, executable access, service endpoints,
filesystem roots, device resources, and credentials are ordinary named bootstrap
capabilities.

### Bounded, transactional state

Every manifest, graph, queue, namespace view, spawn operation, restart window,
and bootstrap capability set has a hard bound. Publication is all-or-nothing.
Allocation failure, malformed input, dependency cycles, peer death, or stale
generation must preserve the previously published state.

### Recovery is designed before migration

Each migrated service must specify what happens to queued calls, in-flight calls,
open object capabilities, dirty data, device ownership, and dependent units when
it exits. A service is not considered isolated merely because its happy path runs
at EL0.

## Ideas adopted from systemd

Neva should take the following proven service-manager ideas while implementing
them with Neva capabilities rather than Linux file descriptors, D-Bus, cgroups,
and mount namespaces:

- declarative units with requirement edges separate from ordering edges;
- transactional activation and parallel startup of independent units;
- manager-owned activation endpoints created before the service starts;
- foreground services, explicit readiness notification, start/stop deadlines,
  watchdog heartbeats, restart policies, and start-rate limiting;
- manager retention of service endpoints across restart, analogous to socket
  activation and the systemd file-descriptor store;
- immutable per-activation credentials rather than secrets in inherited
  environment variables; and
- read-only system content, explicitly declared writable state, private runtime
  directories, and private temporary storage.

The relevant upstream descriptions are systemd's
[service-manager overview](https://systemd.io/),
[file-descriptor store](https://systemd.io/FILE_DESCRIPTOR_STORE/),
[service credentials](https://systemd.io/CREDENTIALS/), and
[temporary-directory isolation](https://systemd.io/TEMPORARY_DIRECTORIES/).

Neva deliberately does not copy the following:

- no D-Bus dependency in the trusted bootstrap path;
- no PID files, double-forking, or daemon self-detachment;
- no cgroups as the authority model; kernel service-domain capabilities provide
  membership and teardown without importing Linux's resource hierarchy;
- no global POSIX mount namespace granted to every process;
- no unbounded text parsing, generators, or shell execution inside init; and
- no path-based ambient device, service, or credential lookup.

## Target system decomposition

```text
EL1 mechanisms
  boot image + process factory + service domains + capabilities + IPC/events
  IRQ/MMIO/DMA grants + VM/pager validation + minimal UART/panic path
                |
                v
EL0 initd ------+------ logd
  unit graph    +------ named (dynamic capability directory)
  transactions  +------ devmgr --> blockd instances
  supervision   +------ vfsd --> nevfsd/ext4d/fat32d
  activation    +------ inputd/gpud/networkd
                +------ authd/session/process-policy services
                             |
                             v
                    ordinary applications
```

`initd` owns lifecycle policy and the system unit graph. It does not parse disk
filesystems, implement device drivers, resolve ordinary application paths, retain
application secrets, or proxy normal data-plane traffic.

`named` owns optional dynamic name lookup and per-user registry policy. System
units do not require it during bootstrap: init resolves declared dependencies into
capabilities before spawn. A dynamic lookup returns only capabilities the caller's
catalog view already authorizes.

`devmgr` receives the platform device catalog and delegates individual, attenuated
hardware-resource capabilities to driver instances. It does not receive arbitrary
physical-memory or kernel-address authority.

`vfsd` owns namespace graphs, mount policy, and path traversal across mounted
providers. Filesystem services own on-disk formats, inode state, data I/O,
journaling, and page-cache/pager policy. Normal file data does not flow through
`initd` or `named`.

## Kernel mechanisms required by Item B

### Process factory and atomic spawn

Replace path-based `SYS_SPAWN` as the privileged construction primitive with a
versioned spawn transaction invoked through a `ProcessFactory` capability. The
v1 request contains:

- an executable file or executable-image capability, never a pathname;
- bounded argv data; v1 has no inherited environment block;
- a service-domain capability;
- up to 16 named handle bindings, each with requested rights, handle flags, and
  copy-or-move semantics; and
- the unit ID and monotonically increasing instance generation placed in a
  read-only startup-information page.

The kernel validates the complete executable, credential transition, quota set,
domain membership, and handle transfer set before publishing the child. Failure
leaves the parent handles, generations, references, and service-domain membership
unchanged. A move binding closes the source handle only at the spawn commit point.

The new child has no numerically special handles. `NevaBootstrapInfoV1` maps
bounded names such as `stdio.out`, `control`, `log`, `fs.root`, `state`, and
`service.auth` to process-local tokens. Libraries resolve those names once at
startup. The startup page is read-only and cannot grant authority beyond the
installed handles.

Legacy path spawn remains temporarily behind a compatibility service. It must not
be used by migrated system units and is removed from the normal boot path before
Item B closes.

### Stable process and service-domain capabilities

Spawn returns both display metadata and an unforgeable `Process` capability.
Signal, inspect, wait, and lifecycle operations use that capability; PID is not
accepted as authority in new protocols.

Each service instance belongs to one kernel-enforced `ServiceDomain`:

- membership is assigned atomically at spawn and inherited across fork/spawn;
- only a delegated domain-admin capability can move or detach a process;
- domain exit notification occurs only after every member has stopped and its
  externally visible resources are in the defined teardown state;
- domain kill reaches all members and cannot race a child escaping the domain;
- process, resident, committed, shared, pinned, IPC-buffer, and CPU-time limits
  are charged to the domain as well as to individual processes; and
- service domains are distinct from POSIX process groups and sessions, which
  remain Item C C7 policy.

This supplies the reliable service ownership that systemd obtains from cgroups
without putting service policy in EL1.

### Rebindable service ports and remote-object capabilities

Current IPC endpoints are tied to one PID and cannot support transparent restart
or EL0 implementations of kernel-style objects. Add two typed mechanisms:

1. A `ServicePort` has a stable identity, a bounded request queue, an activation
   event, a current receiver generation, and separate send, receive, bind, mint,
   and administration rights. Only init's delegated port-admin capability may
   bind a replacement receiver for a system service.
2. A `RemoteObject` capability contains a service-port reference, interface ID,
   opaque server object ID, object generation, and immutable maximum rights.
   Calls carry the authenticated caller identity and object ID to the bound EL0
   receiver. Only a matching mint capability may create child remote objects.

V1 permits at most eight queued activation calls per port, 32 KiB of pinned
payload per port, and 256 KiB globally. Additional calls return
`NEVA_STATUS_WOULD_BLOCK`; they are never silently discarded. Queue limits and
payload pages are charged to the caller and service domain.

Binding increments the receiver generation. Replies from an old generation are
rejected. Stable advertised service ports may survive restart. Ephemeral remote
objects such as open files fail with `NEVA_STATUS_PEER_CLOSED` after server death
unless their interface explicitly defines recovery and the replacement service
proves it reconstructed the same object generation.

No kernel lock is held across receiver execution or blocking IPC. Port death,
unbind, cancellation, timeout, caller exit, receiver exit, and queue overflow have
one terminal completion path and exact reference/accounting rollback.

### Hardware delegation

EL0 driver migration requires typed resources rather than physical addresses:

- `Irq` capabilities bind one interrupt source to one event/receiver and define
  mask, acknowledge, and ownership-transfer rules;
- `MmioRegion` capabilities map only an aligned allow-listed range with fixed
  device attributes and no executable permission;
- `DmaDomain` and `DmaBuffer` capabilities expose only kernel-owned, pinned,
  quota-charged buffers authorized for that device; and
- `Device` capabilities group immutable identity and an attenuable set of IRQ,
  MMIO, DMA, and reset controls.

On hardware without an IOMMU or equivalent device-side isolation, arbitrary EL0
physical DMA is forbidden. The implementation must use bounded kernel-mediated
bounce buffers or retain a narrowly documented EL1 transport mechanism. A driver
address-space split alone does not contain a bus-mastering device.

## Unit and service-manager model

### Unit types

The first implementation supports four unit types:

| Type | Meaning |
| --- | --- |
| `service` | One supervised service domain and its main process. |
| `endpoint` | A manager-created activation port advertised independently of a running service. |
| `mount` | A declarative request to `vfsd`; init never performs the mount itself. |
| `target` | A named synchronization and policy state with no process. |

Device availability is represented by endpoint/unit state published by `devmgr`.
Timer and path activation may be added later as ordinary event sources; neither is
required for the Item B filesystem boundary.

### Source and compiled manifest

Human-readable unit sources use a small INI-like syntax and live in the packaging
tree. A host tool compiles them into `NevaUnitManifestV1`. Init consumes only the
compiled representation during early boot.

The v1 manifest is little-endian, length-delimited, checksummed, and bounded to:

- 64 units;
- 512 total dependency edges;
- 16 dependencies, 8 provided/required capabilities, and 16 filesystem rules per
  unit;
- 16 bootstrap handle bindings per service;
- 256 bytes of argv data per unit; v1 passes configuration and credentials as
  named capabilities rather than an inherited environment block;
  and
- 63-byte UTF-8 unit and capability names restricted to a conservative validated
  subset for v1.

The compiler rejects duplicate keys, unknown required keys, invalid enum values,
ordering cycles, unsatisfied hard dependencies, capability type/rights mismatch,
overlapping writable filesystem grants, and limit overflow. Init validates all
offsets, counts, strings, graph indices, and the whole-file checksum again before
publication.

A manifest describes requested authority; it never creates authority. Init can
resolve a request only from a capability catalog already delegated to that unit or
from a provider whose policy explicitly authorizes the unit. Administrator
overrides may attenuate an existing grant by default. Widening a device,
filesystem, credential, process-factory, or service-catalog grant requires a
separate signed/physical-administrator policy capability, not merely a root-owned
text file. Compromise of a writable root filesystem must not mint bootstrap or
hardware authority.

Vendor definitions are sourced from `/usr/lib/neva/units`, administrator
overrides from `/etc/neva/units`, and transient definitions from `/run/neva/units`,
with later layers overriding earlier layers by exact unit name. These are
administrator namespace paths resolved by `unitc`/`vfsd`, not ambient paths made
visible to services. V1 supports reload by asking an isolated `unitc` process to
produce a complete replacement binary manifest. Init validates and installs it as
one graph transaction; it does not load plugins, execute generators, or invoke a
shell while parsing.

### Dependency semantics

Requirement and ordering edges are independent:

- `Requires=` pulls in another unit and fails the transaction if it cannot become
  active.
- `Wants=` pulls in another unit but does not fail the requester if it fails.
- `After=` and `Before=` define readiness ordering only; they do not pull a unit
  into the transaction.
- `Conflicts=` prevents both units from being active and adds an ordered stop to
  the transaction.
- `BindsTo=` stops the dependent unit when the named provider or device
  disappears.
- `PartOf=` propagates explicit stop/restart operations but does not propagate an
  ordinary failure by itself.
- `OnFailure=` starts a bounded recovery target after the original transaction
  has reached a terminal failed state.

Init computes the complete start/stop job set, validates conflicts and all hard
requirements, detects ordering cycles, reserves required ports/resources, and
only then publishes jobs. Independent jobs run in parallel. A requirement is
satisfied by the required unit's `READY` state, while an endpoint dependency may
be satisfied as soon as the stable activation capability exists.

There is no implicit ordering by file position, unit name, process creation, or a
single scheduler yield.

### Service state machine

```text
inactive -> queued -> starting -> ready -> stopping -> inactive
                         |          |          |
                         v          v          v
                       failed <-----+----------+
                         |
                         +-> backoff -> queued
                         +-> recovery target
```

State transitions are keyed by `(unit_id, instance_generation)`. Stale readiness,
watchdog, exit, or reply messages from an earlier generation are ignored and
audited.

Services run in the foreground. `Type=simple` becomes ready after the spawn
transaction commits and is reserved for processes with no initialization
dependency. `Type=notify` is the default for system services and requires a
generation-bound `READY` control message. A service may also send bounded status,
watchdog, stopping, and timeout-extension messages. The control channel accepts
messages only from the process/domain capability installed for that instance.

Startup and shutdown have absolute monotonic deadlines. Timeout extension is
bounded by both a per-message maximum and a unit-wide maximum. Stop first sends the
configured graceful signal/request, waits to the deadline, then kills the complete
service domain. Init never waits forever for a noncritical service.

### Restart and failure policy

V1 supports `Restart=no`, `on-failure`, and `always`; a fixed initial delay;
exponential backoff with a declared cap; a burst limit within a monotonic interval;
and an optional stable-ready interval that resets backoff.

Exit code, signal, start timeout, watchdog timeout, dependency loss, resource
failure, and protocol violation are distinct results. Units declare which clean
exit codes suppress restart. Reaching the rate limit leaves the unit failed and
activates `OnFailure=`; it never creates a hot restart loop.

Critical bootstrap units declare one of these explicit terminal policies:

- enter an immutable rescue target using the early console and boot bundle;
- reboot through a narrowly scoped capability; or
- halt after recording a structured fatal boot result.

Init itself is special only in lifecycle, not authority. If it exits, the kernel
revokes its one-shot bootstrap authorities, terminates its managed domains, records
the failure, and enters the immutable recovery action selected at boot. The kernel
does not silently spawn a new policy manager with the old authority set.

### Activation and capability distribution

Init creates declared `endpoint` units before starting their services and injects
attenuated send capabilities directly into authorized consumers. The first call
may signal service activation and wait in the bounded port queue. When the service
binds and reports ready, it drains pending calls. A permitted restart rebinds the
same stable port, so clients neither poll the nameserver nor race republishing.

System capability dependencies are resolved during spawn from the unit manifest.
Dynamic users receive a restricted catalog capability from `named`; catalog views
list only explicitly delegated names. Registering a textual name never upgrades or
widens the rights of the registered capability.

Secrets are activation-scoped sealed-data capabilities. Init passes an immutable
credential handle or a private read-only credential directory capability only to
the declared service instance. Credentials are not placed in argv, environment,
logs, the global namespace, or inheritable child handles. They are revoked and
zeroed when the activation ends.

### Observability

Every unit receives a write-only structured log capability. `logd` records unit
ID, instance generation, monotonic timestamp, severity, and bounded message data;
the kernel supplies authenticated source metadata. A service cannot forge another
unit's identity. Init exposes read-only unit status and boot-transaction records
through an attenuated control capability, not through writable `/proc` files.

The minimal UART/panic path remains available if `logd` is unavailable. Normal
service logging must not require direct console or kmsg authority.

## Strict filesystem architecture

### Service split

```text
Device capability -> blockd -> BlockVolume capability
                                  |
                                  v
                         nevfsd/ext4d/fat32d
                         inode + journal + cache
                                  |
                    MountProvider + Pager capabilities
                                  |
                                  v
                                vfsd
                     namespace views + traversal
                                  |
                     directory/file capabilities
                                  v
                              applications
```

`blockd` owns queue setup and block I/O for one delegated device. Filesystem
services receive a `BlockVolume` with explicit read/write/flush/discard rights and
bounded shared rings; they do not receive MMIO, IRQ, or unrelated partitions.

Each filesystem instance owns exactly one mounted volume identity. It validates
the complete superblock and geometry before publishing a root object, retains its
existing fail-closed journal/flush ordering, and exposes typed directory, file,
metadata, and pager objects through remote-object capabilities.

`vfsd` owns a mount graph made from provider root capabilities. It does not parse
filesystem metadata or cache file contents. Mount administration requires a
separate nontransferable capability held by the declared mount-management unit.

`devfsd` maps pre-authorized device capabilities into selected namespace views;
it never converts an arbitrary name into a device capability. `procfsd` renders
data obtained through attenuated process/system-inspection capabilities and has no
direct scheduler-memory access.

### Capability-rooted namespace

There is no system-wide VFS handle in an ordinary process. A filesystem view is an
immutable `NamespaceView` capability containing a versioned mount graph and a root
directory boundary. A process may receive:

- one `fs.root` namespace/directory capability;
- an optional `fs.cwd` directory capability;
- explicitly preopened file or directory capabilities; and
- no filesystem capability at all.

Path operations use an `openat`-style directory capability and a relative path.
An absolute-looking path is interpreted only relative to the caller's `fs.root`;
it never refers to an ambient machine root. Bare-name search across filesystems is
removed. Current working directory is a userspace-held directory capability, not a
kernel string.

The resolver must enforce these rules in one bounded transaction:

- reject embedded NUL, invalid encoding, component or total-length overflow;
- normalize repeated separators and `.` without changing authority;
- reject or clamp `..` at the namespace root, with v1 choosing rejection for
  security-sensitive service calls;
- cap symlink expansion depth and total expanded length;
- interpret absolute symlink targets relative to the namespace-view root;
- support `NOFOLLOW`, `BENEATH`, `NO_XDEV`, and `DIRECTORY` resolution flags;
- revalidate directory and mount generations before publishing the result; and
- return a dedicated cross-device error for rename/link across providers.

A mount, rename, symlink, or concurrent directory mutation cannot cause resolution
to escape the starting directory or namespace root. Existing directory/file
capabilities continue to refer to their original objects after a namespace graph
replacement; names do not retarget live capabilities.

### Filesystem rights and permission checks

Add filesystem-specific capability rights for lookup, enumerate, read data, write
data, create, remove, rename/link, execute/map, metadata read, metadata write, and
mount administration. Generic `READ`, `WRITE`, `RPC`, and `TRANSFER` remain the
outer kernel dispatch gate; the remote-object capability stores an immutable
filesystem-rights ceiling checked before delivery to the service.

During path resolution, the filesystem service checks the kernel-authenticated
caller credential and directory permissions, then mints a result capability with
only the authorized and requested rights. Subsequent I/O is authorized by that
capability. As with an opened POSIX file description, later chmod/chown does not
silently widen or retarget it; explicit administrative revocation is required to
invalidate already-issued capabilities.

Setuid executable semantics, device-node creation, arbitrary mount, and ownership
changes are not inferred from UID 0 alone. Each requires a dedicated authority
capability. Filesystem services must not trust caller-supplied UID/GID fields or a
forwarded PID.

### File and directory protocols

The v1 protocol families are frozen in B0 before implementation:

- `Namespace`: clone/derive view, resolve/open-at, create-at, unlink-at,
  rename-at, link-at, stat-at, and administrator-only mount graph replacement;
- `Directory`: lookup, enumerate with a generation cookie, create child, remove
  child, and metadata operations within its immutable rights ceiling;
- `File`: explicit-offset read/write, sequential read/write through a distinct
  file-description object, stat, resize, sync, and metadata operations;
- `MountProvider`: stable volume/root identity, health, flush, remount-read-only,
  and unmount preparation; and
- `PagerFile`: create a C6 `VmObject` for a stable file identity and authorized
  byte range/protection ceiling.

All payloads are length-delimited. Directory enumeration cookies contain provider
and directory generations and fail stale rather than silently skipping or
repeating attacker-controlled entries. Large data uses quota-charged shared rings
or page grants; control RPC remains bounded and never carries raw EL0 pointers to
another process.

### Per-service filesystem views

Filesystem policy is default deny. Unit manifests may declare:

- `Root=empty`, `Root=system-ro`, or a named prebuilt namespace view;
- read-only directory grants;
- read-write directory grants;
- `StateDirectory=` persistent private state;
- `RuntimeDirectory=` boot-scoped private state;
- `PrivateTmp=yes` for a per-instance temporary directory;
- preopened files with exact rights; and
- explicit device/proc views.

`Root=empty` is the default for system services. `Root=system-ro` exposes only the
immutable system image plus declared additions. Writable paths are separate
directory capabilities mounted into the view; a broad writable root is rejected
for system units. Executable content is read-only and cannot share a writable
provider alias. Runtime and temporary directories carry hard byte/inode quotas and
are removed when the service instance ends unless the unit explicitly declares
persistence.

Init asks `vfsd` to construct the complete view before spawn and receives one
sealed `NamespaceView` capability. The child cannot add mounts, widen grants, or
discover excluded providers. A manifest path is resolved in init's administrative
view at transaction preparation; the child receives only the resulting capability
and local presentation path.

### Root and bootstrap boundary

The kernel cannot depend on a disk filesystem to load the services needed to make
that filesystem available. V1 uses an immutable build-generated boot bundle:

- the kernel directly recognizes only the fixed init image and a bounded,
  versioned boot-bundle descriptor supplied by the image build;
- the bundle contains `initd`, `logd`, `devmgr`, `blockd`, `vfsd`, required
  filesystem services, the compiled base unit manifest, and recovery tools;
- bundle entries have lengths, types, and content digests validated before use;
- init receives a read/execute-only `BootBundle` capability and resolves named
  entries inside that already-authorized bundle; and
- the bundle is not mounted as a writable global filesystem and is not published
  through the dynamic service catalog.

For the build-embedded bundle, the descriptor and expected digests are part of the
kernel image and its existing image-delivery trust. If a later boot loader supplies
the bundle externally, content digests alone are insufficient: the descriptor must
be authenticated by the measured/signed boot chain before EL1 grants execute
authority. An unauthenticated external bundle fails closed into recovery.

During migration, the current generated ramfs may implement this role only if it
is made immutable, loses general create/write semantics, is available solely to
the bootstrap capability set, and is no longer searched by ordinary kernel spawn.
The final mechanism should expose boot images, not pretend that an EL1 ramfs is the
normal root filesystem.

After root filesystem readiness, init may resolve later executable capabilities
through its administrator view. Before C6, EL1 may still eagerly read a supplied
executable capability as part of the existing transactional ELF validation. It
must not perform path lookup. C6 later replaces eager segment population with an
authorized pager-backed `VmObject` while preserving whole-image validation.

### Pager and page-cache handoff to Item C C6

The filesystem service owns cache policy and keys every page by immutable volume
identity, inode/object identity, inode generation, and page index. Pathnames are
never cache identity.

The kernel owns only the `VmObject`, fault cookie, frame grant, mapping validation,
dirty notification, and cancellation mechanisms described by C6. A fault goes
directly to the filesystem service's pager port after EL1 validates the VMA and
object capability; it never calls `vfsd`, `initd`, the boot bundle, or a
transitional kernel VFS.

`initd`, `blockd`, `vfsd`, each filesystem pager, and the pager's critical IPC and
cache metadata use wired, quota-bounded anonymous/bootstrap mappings. A pager must
not require a file-backed fault on itself, its block driver, or a service below it
in the storage dependency graph. Recursive dependency detection fails the fault
with a terminal error and releases all waiters.

The B6 acceptance gate supplies an eager-I/O filesystem service, stable file
identity, pager port, mount/namespace boundary, and real block path. That gate
unblocks C6 protocol implementation. Writable shared mappings, dirty writeback,
truncate invalidation, and executable demand paging remain C6 deliverables.

### Filesystem failure and restart

Block or filesystem service death has explicit effects:

- new namespace resolutions fail with `NEVA_STATUS_PEER_CLOSED` or read-only
  recovery status;
- all blocked I/O and page faults receive one terminal completion;
- dirty pages are never reported durable without the required flush completion;
- ephemeral file descriptions and enumeration cookies become stale;
- stable mount/provider identity is rebound only after journal recovery and
  volume identity/generation validation; and
- dependents declared `BindsTo=` stop or enter their recovery target.

Automatic restart is allowed for a read-only provider and for a writable provider
only after the existing crash-consistency recovery passes. Init does not rebind a
stable mount capability merely because a process with the same unit name reached
`READY`.

## Bootstrap and shutdown sequence

Normal boot is a transaction with these stages:

1. EL1 initializes isolation mechanisms, the scheduler, events/IPC, the minimal
   UART/panic path, the validated boot descriptor, and the platform device
   catalog. It creates one-shot, bounded bootstrap capabilities.
2. EL1 spawns only `initd` from the fixed init image with the boot bundle,
   process factory, service-port factory, device-catalog root, log bootstrap,
   and recovery-action capabilities. It does not spawn `authd` separately.
3. Init validates the compiled base manifest, creates stable endpoint units and
   service domains, starts `logd` and `named`, and moves—not copies—delegation
   roots to their owning managers.
4. `devmgr` starts the selected `blockd`; the driver publishes an attenuated
   `BlockVolume` and reports readiness.
5. Init starts filesystem services and `vfsd`. Vfsd constructs the root namespace
   view, mounts synthetic providers, and reports root readiness only after required
   journal recovery and write barriers complete.
6. Init loads the administrator override manifest through the new filesystem
   boundary, compiles it in `unitc`, validates a complete replacement transaction,
   constructs per-service namespace views, and starts independent services in
   parallel.
7. Init revokes unused bootstrap authorities and marks the boot target ready only
   when all hard dependencies have reported explicit readiness.

Shutdown reverses dependency and ordering edges. Filesystem clients stop before
their writable providers; pagers reject new mappings and drain/cancel faults;
filesystems sync and unmount before block drivers stop; logd is late; the minimal
kernel console remains last. A deadline at any layer escalates through service-
domain kill and records which durability guarantees could not be completed.

## Authority matrix

| Holder | Required authority | Explicitly absent |
| --- | --- | --- |
| `initd` steady state | unit graph, process factory, service-domain/port admin, selected recovery actions | raw block/MMIO/IRQ/DMA, filesystem parsing, application secrets |
| `devmgr` | platform device catalog, resource attenuation | process factory, filesystem root, arbitrary physical memory |
| `blockd@device` | one device's IRQ/MMIO/DMA/reset, log/control | other devices, namespace admin, global filesystem |
| `*fsd@volume` | one block volume, pager/mint authority for its objects, log/control | device MMIO/IRQ, other volumes, mount admin, process factory |
| `vfsd` | provider roots, namespace/mount admin, bounded subject verification | raw block/device access, unit restart authority, file-cache frames |
| `named` | delegated catalog subtree and publication policy | process creation, global capability enumeration, rights amplification |
| ordinary service | manifest-declared endpoints, namespace view, state/runtime dirs, log/control | ambient VFS, mount admin, device catalog, undeclared services |
| pager-critical service | above plus wired anonymous quota | file-backed bootstrap mappings and self-dependent pager objects |

Every bootstrap root is nontransferable except through the one operation that
attenuates or moves it to its declared owner. Init drops the root after successful
handoff. Recovery requires a separate sealed capability, not retention of every
device/filesystem authority in init.

## Implementation milestones

### B0: Freeze protocols, limits, and threat model

Status: complete 2026-08-11. `docs/architecture/item-b-init-contracts.md` freezes the initd v1
manifest, dependency-transaction, generation, readiness, watchdog, restart,
backoff, and rate-limit semantics. The shared freestanding implementation,
host-side compiler, native tests, and sanitizer fuzz target live under
`services/initd`. `docs/architecture/item-b-service-abi.md` additionally freezes
the B1 capability-native spawn, Process/ServiceDomain/ProcessFactory, named
startup-page, stable ServicePort/RemoteObject/ServiceBinding, and BootBundle
object interface allocations. `docs/architecture/item-b-device-block-abi.md`
freezes typed DeviceCatalog/Device/IRQ/MMIO/DMA resources and the bounded remote
BlockVolume/BlockQueue transport. `docs/architecture/item-b-boot-bundle-abi.md`
freezes the canonical immutable bundle, artifact identity, embedded/external
trust split, Ed25519 transcript, and rollback boundary.
`docs/architecture/item-b-filesystem-pager-abi.md` freezes the remaining
filesystem, namespace, mount-provider, stable-identity, authenticated-subject,
restart, ownership, lock-order, and pager-entry boundary. Its production decoder
is shared with host/fuzz tests, and the 1/4/8-vCPU QEMU-relative IPC/storage
baseline is recorded there.

Closing evidence: the strict build and all 24 host tests pass; seven sanitizer
fuzz domains pass 5,000 inputs each; full QEMU regression passes 58/61/65 checks
at 1/4/8 vCPUs plus a second 65-check 8-vCPU run; and two isolated builds match
across 95 shipped artifacts. This closes the design/format gate only. No B1
runtime service object or EL0 filesystem path exists yet.

1. Create a normative Item B contract document with append-only ABI allocations
   for process, service-domain, service-port, remote-object, device, block,
   namespace, directory, file, mount-provider, boot-bundle, and credential
   capability families.
2. Freeze spawn transaction, startup page, unit manifest, control/readiness,
   service-port, filesystem, and driver-resource wire formats and their bounds.
3. Write the confused-deputy and dependency threat model: malicious unit files,
   compromised init child, forged readiness, stale generations, queue exhaustion,
   path/symlink escape, malicious disk metadata, driver DMA, pager recursion, and
   restart during in-flight work.
4. Record resource/accounting ownership and lock order. No EL1 lock may cross IPC,
   service execution, block I/O, or a pager wait.
5. Establish current IPC and complete storage workload baselines as required by
   `kernel-model.md`; separate QEMU-relative results from hardware claims.

Gate: contracts have no unresolved method numbers, object types, bounds,
generation rules, ownership, or terminal failure outcomes. Host parsers/fuzzers
consume the same headers that production uses.

### B1: Capability-native spawn and supervision mechanisms

Status: complete 2026-08-11.

`core/service_runtime.c` implements typed Process, ServiceDomain,
ProcessFactory, ServicePort, RemoteObject, and ServiceBinding objects. Spawn
validates an executable capability and canonical specification, reserves
scheduler/domain resources, constructs an unpublished image, maps the read-only
named startup page, commits copy/move plus intrinsic capabilities atomically, and
only then publishes the child. Init is the sole bootstrap factory holder;
ordinary capability-native children receive no implicit handles, while legacy
spawn remains isolated as an explicit compatibility path.

Domain process, live-handle, reserved, committed-private, resident, shared, and
pinned charges remain exact after spawn and release after address-space and
capability teardown. Per-duplicate exit events preserve terminal observation.
Stable ports enforce queue, caller, payload, and inflight ceilings; activation,
blocking deadlines, caller/server cancellation, borrowed-handle lifetime,
generation-safe crash/rebind, stale replies, and async wait publication share
IRQ-safe state transitions.

The transitional `apps/init.c` is a real capability-native consumer: it spawns
configured services from executable capabilities and runs bounded activation,
crash, rebind, deadline, queue exhaustion, stale-reply, concurrent exit-wait,
handle-quota, and exact domain-teardown scenarios. This closes B1 mechanisms;
the BootBundle and initd boot cutover remain B2.

Closing evidence: strict build and all 25 host tests pass; eight sanitizer fuzz
domains pass 5,000 inputs each; the atomic capability-allocation matrix and
19/22/26-check VM failure-injection runs at 1/4/8 vCPUs pass; canonical full QEMU
regression passes 63/66/70 checks at 1/4/8 vCPUs, with a second clean 70-check
8-vCPU run; and two isolated builds match across 96 artifacts.

Gate: failure injection at every allocation/publication point preserves exact
handles, rights, flags, references, process/domain membership, quotas, queue
charges, and address-space state. Kill/restart races pass at 1, 4, and 8 vCPUs.

### B2: Boot bundle and real initd

Status: closed 2026-08-11. The build-generated production bundle contains the
fixed `initd` image, compiled base manifest, every referenced bootstrap
executable, and a sealed recovery executable. `core/boot_bundle.c` accepts only
the exact generated kernel-image range as embedded provenance, validates the
complete bundle and manifest service profile before publication, and implements
the typed `BootBundle` open/list/verify methods with immutable per-open artifact
objects. Ordinary VFS lookup cannot select init or any bootstrap executable.

EL1 now spawns only the fixed `initd` image. Its read-only startup page names the
root factory, BootBundle, owning domain/process, console, system clock, transitional
bootstrap VFS grant, and one-shot credential authority. The capability backend
opens executables only through BootBundle, prepares one bounded control port with
kernel-authenticated caller identity before starting services, creates a bounded
domain per service, and uses the B1 atomic spawn transaction for all named
copy/move bindings. The credential root
is moved once into `authd`; account-store verification runs in the separate
`provision.service`. B6 now enforces the compiled filesystem rules as sealed
per-unit views. Any retained bootstrap capability is an explicit unit binding;
none is an automatic spawn default.

The production supervisor implements service, endpoint, mount, and target units;
hard readiness ordering; generation-authenticated readiness/watchdog calls;
start/stop deadlines; restart backoff and rate limits; `OnFailure` recovery;
critical rescue/reboot/halt selection; successful one-shot completion; and
reverse-order shutdown with forced deadline escalation. Structured unit start,
ready, exit, terminal-action, bundle identity, and boot-transaction records are
emitted without using a yield or sleep as readiness evidence. Kernel-observed
initd death launches only the sealed recovery image after exact teardown.

The dedicated recovery kernels prove that corrupt bundle content publishes no
view or executable authority and that initd death enters the immutable rescue
path. Embedded production mode is selected for B2. External bundles remain
disabled without a platform Ed25519 trusted-key store; the frozen wrong-key,
signature, and rollback rules continue to fail closed in the shared host-tested
validator rather than being treated as an enabled boot source.

Closing evidence: the strict cross-build and all 25 host tests pass; all eight
sanitizer fuzz domains pass; the VM allocation-failure matrix passes 18/21/25
checks at 1/4/8 vCPUs; the dedicated corruption and init-death kernels reach
`B2_CORRUPTION_RECOVERY: PASS` and the sealed rescue marker; canonical full QEMU
regression passes 62/65/69 checks at 1/4/8 vCPUs plus a second clean 69-check
8-vCPU run; and two isolated builds match across 98 artifacts.

Gate: dependency and ordering graphs, cycles, conflicts, partial allocation,
forged/stale readiness, crash loops, watchdog timeouts, init death, rescue entry,
and shutdown deadlines have deterministic host and QEMU coverage. No readiness
test depends on a yield or sleep.

### B3: EL0 service discovery and activation — closed

1. Start `named` under init and move dynamic registry policy out of
   `core/nameserver.c`.
2. Give each unit a precomputed catalog view and endpoint dependencies; reserve
   unrestricted lookup for an explicit administrator capability.
3. Preserve stable activation ports across permitted restarts and reject old-
   generation replies/publications.
4. Migrate all current EL0 services away from kernel nameserver registration and
   lookup, then keep a bounded compatibility proxy for unmigrated applications.
5. Remove the kernel registry from the normal service path after behavior and
   failure tests pass.

Gate: no system unit needs textual lookup to start, an unprivileged client cannot
enumerate or acquire undeclared services, rights never amplify across publication,
and queued callers survive or fail exactly as each restart policy specifies.

Closure on 2026-08-11: supervised `named` owns the bounded public, system, and
administrator catalog views frozen in
`docs/architecture/item-b-named-abi.md`. The kernel syscall boundary accepts only
the exact fixed `named` bootstrap publication and lookup. Initd precreates stable
activation ports for `authd`, `compositord`, and `tcpipd`, injects devices and VFS
capabilities directly from each compiled unit, and authenticates shared readiness
traffic by caller PID plus instance generation. All normal EL0 consumers use the
bounded catalog or direct startup handles; dynamic kernel registration is absent
from the service path. Runtime acceptance denies kernel-inventory bypass and
public enumeration, proves attenuation, resolves all activation services, then
queues a resolver while the compositor is down and receives it after a newer
generation binds. At that closure, B4 was the next open Item B milestone.

Closing evidence: the strict cross-build and all 25 host tests pass; all eight
sanitizer fuzz domains pass; the allocation-failure matrix passes 21/24/28
checks at 1/4/8 vCPUs; bundle corruption and initd-death recovery reach their
sealed markers; canonical full QEMU regression passes 66/69/73 checks at
1/4/8 vCPUs plus a second consecutive clean 73-check 8-vCPU run; and two
isolated builds match across 99 artifacts.

### B4: IRQ/MMIO/DMA delegation and EL0 block driver

Status: closed 2026-08-14.

`core/device_resource.c` now constructs the typed catalog and Device/IRQ/MMIO/DMA
objects. Supervised `blockd` owns the real QEMU transports, requires delegated
event IRQ completion, uses kernel-allocated no-IOMMU DMA memory, and exports
bounded BlockVolume/BlockQueue objects. Normal boot no longer probes VirtIO block
queues in EL1. The real FAT32/ext4/NevFS provider reads and a destructive private
read/write/FUA/flush consumer traverse this path; invalid IDs and ranges complete
`INVALID` without device I/O.

The contract in `docs/architecture/item-b-device-block-abi.md` and the shared
`ports/device_abi.h` / `ports/block_service.h` headers freeze object/interface
allocations, exact records, resource ceilings, IRQ generations, MMIO mapping,
no-IOMMU bounce-buffer behavior, DMA ownership, block-ring memory ordering,
flush/barrier semantics, reset/restart handling, rollback, and failure gates.

Contract evidence on 2026-08-11: the strict cross-build and all 22 host tests
pass, including exact ABI layout assertions; all five sanitizer fuzz domains
pass; QEMU regression passes 57/60/64 checks at 1/4/8 vCPUs; and two isolated
builds match across 92 shipped artifacts. These runs establish contract stability
and regression safety, not resource-object or EL0 block-driver behavior.

The 2026-08-13 restart slice kills and rebinds blockd, resets scratch media,
proves old IRQ/MMIO/DMA capabilities stale, observes one terminal in-flight
`PEER_RESTARTED`, and reopens the device with a newer volume generation. The
focused gate passes 30/33/37 checks at 1/4/8 vCPUs plus a second clean 37-check
8-vCPU run; all eight fuzz domains and the three corruption cases pass; and two
isolated builds match across 104 artifacts.

Closure on 2026-08-14 adds generation-checked Device removal and catalog
withdrawal, reset after a demonstrably admitted operation, exact caller-death
queue/mapping/charge reclamation, resource-publication and MMIO/DMA allocation
failure injection, and destructive FUA/flush/read/restore/recovery-flush evidence.
Driver death synchronously resets the transport before DMA reclamation. The work
also closes two SMP lifecycle hazards found by repetition: a large boot manifest
validation frame now lives on the heap, and remote death cannot be overwritten by
a concurrent service wait transition. The strict build and all 25 host tests
pass; all eight sanitizer fuzz domains pass; two isolated builds match across 104
artifacts; the allocation-failure suite passes 35/38/42 checks at 1/4/8 vCPUs;
and three consecutive focused SMP-8 runs pass 42/42 checks. B4 is closed.

1. Implement the typed hardware-resource objects and a read-only device catalog
   from validated DTB/platform discovery.
2. Move VirtIO block queue policy and device handling into `blockd`, retaining
   only IRQ routing, mapping enforcement, and safe DMA/bounce-buffer mechanisms in
   EL1.
3. Expose a versioned `BlockVolume` protocol with bounds, flush/barrier semantics,
   device identity/generation, cancellation, and peer-death behavior.
4. Add `devmgr` matching and restart/reset policy without granting drivers
   unrelated device capabilities.
5. Compare full filesystem workloads and fault injection against the EL1 driver
   baseline before removing the old path.

Gate: invalid descriptors, DMA addresses, queue indices, interrupts, reset during
I/O, driver death, caller death, and device removal fail closed. Real read/write/
flush transactions pass through the EL0 driver on 1/4/8-vCPU QEMU runs.

### B5: EL0 filesystem providers and vfsd

Status: closed 2026-08-14. FAT32, ext4, and NevFS services validate real media
through blockd and publish typed stable identities. Vfsd publishes a typed
five-mount namespace, normalizes and walks bounded components, and owns synthetic
`dev/null` and `proc/self` files. Provider-backed shared-memory I/O remains direct.
Read-only mounts expose sparse method ceilings. NevFS serializes bounded writable
create/write/resize/rename/link/unlink transactions through a checksummed,
flush-ordered write-ahead record. The gate kills the provider with a committed
record pending, requires replay, and reads the surviving hard link after both
provider and vfsd restarts. An executable NevFS capability exposes a typed
`PagerFile`; VM-object creation remains explicitly deferred to C6.

1. Define one filesystem-service process per mounted volume and port the existing
   bounded format validation, permissions, mutation serialization, journaling, and
   recovery behavior without weakening it.
2. Implement remote directory/file/mount-provider objects and stable object
   identity/generation.
3. Implement `vfsd` namespace graphs, open-at traversal, mount crossing, synthetic
   dev/proc providers, and atomic namespace-view construction.
4. Route data directly between clients and filesystem services using bounded IPC,
   shared rings, or page grants; keep init/named/vfsd off the normal data path.
5. Preserve an eager executable-capability load path until C6 is available.

Gate: real NevFS/FAT32/ext4 consumer flows, corruption images, mutation failure
injection, rename/link rules, flush ordering, service death, and restart recovery
pass through EL0 services. The kernel performs no normal-runtime filesystem parse
or path resolution.

### B6: Enforce per-service filesystem boundaries

Status: in progress 2026-08-14. The first bounded substep changes `SYS_EXEC`
from a pathname ABI to a typed execute-authorized `File` capability. EL1 pins
and eagerly reads only that selected object; legacy name resolution is now an
EL0 compatibility helper. The capability-native allocation test receives its
executable as an explicit startup binding and proves successful commit plus
transactional rollback under page-table and metadata failures. This substep does
not close B6: empty/default namespace views, removal of implicit bootstrap
handles, remote `RemoteFile`/`PagerFile` eager handoff, and the hostile-view
matrix below remain open. Its closing evidence is the strict build, 25 host
tests, eight fuzz domains, reproducibility across 104 artifacts, canonical
42/45/49 QEMU checks at 1/4/8 vCPUs, and capability-native 45/48/52 allocation
checks with three consecutive clean SMP-8 runs.

The second bounded substep implements stateless immutable `Root=empty` views.
Initd mints a unique stable namespace identity for each of the ten migrated
empty-root service units and supplies it only as a named, nontransferable
`fs.root` binding. Each remote permits query and resolve but reports zero mounts,
grants, rights, and root identities; valid paths return `NOT_FOUND`, malformed
escape paths fail validation, and mutation/mount-administration methods are not
in the capability method ceiling. Vfsd reconstructs the bounded empty identity
range without retained state, and the original capability preserves the same
deny behavior after a supervised vfsd restart. The strict build, 25 host tests,
eight fuzz domains, canonical 44/47/51 QEMU checks at 1/4/8 vCPUs plus a second
clean SMP-8 run, 47/50/54 allocation-failure checks, corruption/recovery gates,
and reproducibility across 104 artifacts pass. Named is still a documented
bootstrap-catalog exception; `system-ro`, rule-derived views, implicit console/
system/catalog removal, authd's account-only view, and remote filesystem exec are
not established by this substep.

The third bounded substep implements stateless per-unit `Root=system-ro` views.
Initd assigns identities from a disjoint bounded range and supplies the sealed,
nontransferable capability as `fs.root` to authd, provisiond, shell, and the
filesystem consumer. Vfsd reconstructs each view from its identity, presents
the NevFS system provider directly at `/`, and permits only lookup, enumeration,
read-data, metadata-read, and execute-map rights. The hostile consumer reads
`/test.txt`, resolves executable `/bin/true`, cannot see the full namespace's
NevFS/FAT32/dev/proc presentation names, rejects `..`, cannot request write or
invoke mutation/mount methods, and preserves both access and denial through a
vfsd restart. The strict build and all 25 host tests pass; all eight fuzz domains
pass; canonical QEMU regression passes 45/48/52 checks at 1/4/8 vCPUs plus a
second clean SMP-8 run; allocation-failure kernels pass 48/51/55 checks;
corruption and recovery gates pass; and two isolated builds match across 104
artifacts. The current read-only view still shares the transitional writable
NevFS provider, while manifest-rule derivation, implicit bootstrap-handle
removal, authd's account-only cutover, and remote filesystem exec remain open.

The fourth bounded substep implements the first exact manifest-rule-derived
view and cuts authd's production account reads over to it. `auth.service` now
uses `Root=empty` with its sole `ReadOnly=/etc` rule, depends on vfsd readiness,
receives only a nontransferable `fs.root`, and no longer receives
`bootstrap.vfs`. Initd accepts only the exact compiled rule shape and assigns a
stable identity from a disjoint account-view range. Vfsd reconstructs only the
`/etc` presentation, attenuates it to lookup, enumeration, read-data, and
metadata-read, and authd consumes `passwd` and `shadow` through remote-file
shared-memory I/O. Runtime checks deny sibling system, dev, and proc paths,
traversal escape, write, execute, directory mutation, and mount administration;
the view and an actual failed login request continue through a vfsd restart.
This substep does not implement arbitrary rule composition, `PrivateTmp`,
state/runtime/write grants, a separately immutable account provider, removal of
ambient bootstrap catalog/system/console access, or remote filesystem exec. Its
evidence is the strict build, 25 host tests, all eight sanitizer fuzz domains,
canonical 48/51/55 QEMU checks at 1/4/8 vCPUs plus a second clean SMP-8 run,
51/54/58 allocation-failure checks, recovery and hostile-media gates, and
reproducibility across 104 artifacts.

The closing substep replaces the profile-specific production views with one
bounded per-unit identity range. Vfsd reads the same verified `manifest.base`
artifact as initd and composes `Root=empty`, `Root=system-ro`, read-only,
no-exec read-only, writable, state, runtime, and `PrivateTmp` grants with
longest-presentation-prefix matching. Writable and temporary grants never imply
execute-map authority. Each private temporary store is keyed by unit identity;
the hostile consumer writes its own `/tmp` object while authd cannot resolve it.
The consumer also creates, reads, and removes a file through its declared state
directory and cannot execute it or write through a sibling unit's path.

Initd no longer injects console, system, or catalog capabilities into supervised
processes. Every retained bootstrap capability is named explicitly in the unit
manifest, factory-spawned processes and their fork descendants cannot use ambient
nameserver lookup, and libneva resolves migrated console/system capabilities by
startup name rather than fixed slot. Provisiond and shell consume `fs.root`;
the shell's canonical reads traverse the remote namespace. The NevFS provider
opens a stable PagerFile for `/bin/true`, reads the selected file in EL0, and
uses its administrative service-port authority to seal an immutable eager
executable snapshot. The consumer forks and commits that capability through
`SYS_EXEC`; EL1 never resolves a path or calls a VFS. `CREATE_VM_OBJECT` remains
explicitly deferred to C6.

Because migrated libraries no longer probe fixed slots, the kernel reconstructs
the immutable `DONTFORK` startup-capability page across fork and capability exec,
refreshing process, generation, and nonce fields before publication. The sealed
rescue launch receives a console-only page. This keeps named discovery available
through lifecycle transitions without restoring ambient nameserver authority.

B6 is closed. Its runtime gate includes the hostile path/right matrix, manifest
grant and private-temp isolation, ambient-catalog denial, account/provision
views, provider/vfsd restart stability, and the remote PagerFile-to-exec bridge.
The full strict verification evidence is recorded in `AUDIT.md`. B7 is closed.

1. Change spawn defaults to an empty filesystem view and migrate every system
   unit to explicit read-only, read-write, state, runtime, temporary, device, and
   preopened-file grants.
2. Remove implicit VFS/system/console handles and fixed bootstrap slots from
   migrated processes.
3. Make exec consume an executable capability; remove global path search from the
   kernel spawn/exec path.
4. Enforce rooted open-at resolution, symlink and mount boundaries, filesystem-
   specific rights, authenticated subject checks, and immutable namespace views.
5. Provide the stable file identity and pager port required by Item C C6.

Gate: hostile services cannot observe, traverse, mutate, execute, map, or mount
outside their declared views; path and symlink escape matrices pass; authd sees
only its account database and private authority; and a real file object reaches
the C6 temporary pager harness without any EL1 VFS call. Passing this gate unblocks
C6 while Item B continues.

### B7: Migrate input, GPU, and network device services

1. Move normal-runtime input and GPU drivers behind delegated device resources;
   retain only the accepted early UART/panic exception in EL1.
2. Move VirtIO network device handling into an EL0 driver feeding `tcpipd` through
   bounded shared packet rings and notifications.
3. Apply the same unit, activation, restart, filesystem-view, DMA, and peer-death
   contracts used by storage.
4. Measure complete compositor/input and network workloads before removing each
   EL1 implementation.

Gate: device reset/removal, service crash/restart, ring corruption, DMA bounds,
and consumer behavior pass on SMP QEMU and, where supported, physical ARM64
hardware.

B7 closed on 2026-08-14. The typed catalog now publishes block, network, display,
and input transports without initializing their normal-runtime drivers in EL1.
Supervised `netd` owns VirtIO net and serves `tcpipd` through a stable activation
remote plus a bounded 16-entry shared packet ring. Compositord directly owns the
VirtIO GPU, keyboard, and mouse resources, including IRQ bindings, bounded DMA,
queue negotiation, scanout flush, and input recycling. Service-domain death masks
IRQs, resets each device, invalidates mappings/generations, and forces complete
queue reconstruction by the replacement process.

The dedicated gate corrupts the packet-ring header, measures a DHCP send and a
complete compositor frame/flush, injects a real keyboard event, and restarts
netd, tcpipd, and compositord. It passes at 1/4/8 vCPUs. The canonical regression
passes 53/56/60 checks with two consecutive clean SMP-8 runs, and the allocation-
failure kernel passes 56/59/63 checks with two consecutive clean SMP-8 runs. The
strict build, 25 host tests, eight sanitizer fuzz domains, recovery/media gates,
and reproducibility across 105 artifacts pass. No supported physical ARM64
VirtIO GPU/input/network profile exists in this repository, so the conditional
hardware half of the gate is not applicable. The normative boundary and closing
counter samples are in `docs/architecture/item-b-device-services.md`.

### B8: Remaining process and session policy

1. Move remaining authentication coordination, session creation, process-policy,
   and user-service catalogs into supervised EL0 units.
2. Reconcile service domains with Item C C7 process groups/sessions without
   conflating the two membership models.
3. Delegate user managers bounded process-factory, catalog, namespace-view, and
   resource authority for their own sessions only.
4. Remove ambient PID-based administration from new management protocols.

Gate: user managers cannot affect other users or system units, service-domain and
job-control teardown are race-free, and login/authentication secrets remain within
their declared capabilities and filesystem views.

B8 closed on 2026-08-14. Initd now supervises an EL0 `sessiond`, moves it one
bootstrap-only autologin proof, and delegates a derived ProcessFactory that binds
on first successful use to one non-root PID and UID. The factory rejects critical
domains, foreign-factory domains, forked or replacement callers, and arbitrary
service interfaces; its production ceiling permits one session domain, one
UID-specific catalog port, eight processes, 128 handles, and explicit VM limits.
Domains and ports retain their factory and release exact counters through their
common destructors.

Sessiond applies a caller-bound credential minted by authd, creates the bounded
user catalog, and starts the shell with only console, read-only System, its
manifest-derived namespace, and the catalog client. The child sees its own UID
entry but cannot query foreign or system entries or obtain auth, proof, factory,
executable-source, or manager Process authority. Its view resolves `/etc/passwd`
but not `/etc/shadow`; password data remains confined to authd's account-only
view. Exit and teardown use typed Process and ServiceDomain events/capabilities,
never PID administration. The frozen distinction between resource domains and
future C7 job-control membership is in
`docs/architecture/item-b-session-policy.md`.

The strict build and all 25 host tests pass; all eight sanitizer fuzz domains,
three hostile-media cases, bundle and initd recovery, the B7 device regression,
and reproducibility across 106 artifacts pass. Canonical QEMU regression passes
59/62/66 checks at 1/4/8 vCPUs plus a second consecutive clean 66-check SMP-8
run. Allocation-failure kernels pass 62/65/69 checks plus a second consecutive
clean 69-check SMP-8 run. B9 is next.

### B9: Remove transitional EL1 services and close Item B

Status: closed 2026-08-14.

1. Delete or build-disable the kernel nameserver, mount VFS, devfs/procfs policy,
   FAT32/ext4/NevFS implementations, and normal-runtime VirtIO device drivers after
   their EL0 replacements meet parity gates.
2. Remove compatibility global VFS/name lookup and path-based kernel spawn from
   production configurations.
3. Update the kernel-model ledger with the final owner and remaining accepted EL1
   exceptions.
4. Run the full acceptance matrix and record evidence in `AUDIT.md`.

Gate: shipped production builds contain no policy-bearing service implementation
in EL1 beyond documented, measured, narrowly scoped exceptions. Source location,
compile flags, and a disabled code path do not count as migration.

The production kernel source set no longer links the general nameserver, ramfs,
mount VFS, devfs/procfs, FAT32/ext4/NevFS, block adapter/policy, filesystem
format/journal, legacy driver registry, VirtIO block, VirtIO console, or kernel
file-proxy implementations. Boot registers only the early console and System
mechanism; init and rescue come from the verified BootBundle. Init receives eight
explicit bootstrap capabilities and no VFS. Syscalls 3 and 37 return
`NOT_SUPPORTED`, while syscalls 11 and 12 address only one owner-bound exact
`named` catalog slot implemented with the service runtime rather than a general
registry. EL0 `named` no longer publishes `vfs` or `kmsg` compatibility entries.

`kernel-service-boundary` inspects every defined symbol in the shipped ELF and
fails if any retired service entry point returns. The runtime probe independently
proves both pathname-spawn denial and exact-name-only catalog bootstrap. Closing
evidence is the warning-clean cross-build; 26/26 host tests; all eight sanitizer
fuzz domains; canonical QEMU regression at 60/63/67 checks for 1/4/8 vCPUs plus
a second clean 67-check SMP-8 run; allocation-failure kernels at 63/66/70 checks
plus a second clean 70-check SMP-8 run; all three hostile-media cases; bundle
corruption and init-death recovery; the B7 GPU/input/network consumer gate; and
two reproducible builds matching across 106 artifacts.

## Verification program

### Host and model tests

- Unit manifest parsing, overlay precedence, graph closure, ordering cycles,
  conflicts, transaction rollback, restart windows, backoff, watchdog, and stale
  generation state-machine tests.
- Spawn-spec, boot-bundle, remote-object, block, filesystem, directory-entry, and
  pager-protocol parser tests using shared production definitions.
- Capability non-amplification, copy/move atomicity, domain membership, complete
  domain kill, activation queue accounting, rebind generation, old reply, and
  last-reference destruction tests.
- Namespace/path property tests covering `..`, symlinks, mount crossings,
  rename/link races, stale enumeration cookies, immutable views, Unicode/length
  boundaries, and malicious provider replies.
- Filesystem-format and journal recovery tests retained from P1.4 and run against
  the EL0 service implementation, not only linked host functions.
- Sanitizer fuzzing for every untrusted binary/text/protocol parser and stateful
  model checking for service-port and pager cancellation interleavings.

### QEMU and consumer tests

- Fresh-media production boots at 1, 4, and 8 vCPUs, including a second
  consecutive clean 8-vCPU run for lifecycle/restart races.
- Parallel boot proving independent units overlap and declared ordering waits for
  readiness rather than spawn or yield.
- Kill each bootstrap service before spawn, during initialization, while ready,
  with queued calls, during I/O, during journal commit, during pager fault, and
  during shutdown; verify the declared recovery and exact waiter completion.
- Real block discovery, filesystem mount, account/authentication, executable load,
  shell/tool, compositor/input, and network flows through migrated EL0 services.
- Per-service filesystem probes that attempt forbidden lookup, enumeration,
  create, rename, symlink escape, execution, mapping, device access, mount, and
  dynamic service discovery.
- Deterministic allocation, queue, page-grant, DMA, IPC, and block failure
  injection with exact pre/post accounting baselines.
- Reproducible comparison of every shipped kernel, boot-bundle, unit-manifest,
  service, application, and filesystem artifact.

### Performance evidence

Measure short control RPC, activation wakeup, stable-port rebind, block throughput,
filesystem metadata/data operations, executable startup, and page-fault latency.
Report median and tail latency, throughput, CPU count, payload size, contention,
same/cross-core placement, and QEMU versus hardware. Compare complete consumer
workloads before and after each migration. Performance findings may optimize IPC
or batching, but do not silently move filesystem or service policy back into EL1.

## Item B closure criteria

Item B may be checked complete only when all of the following are true:

1. The kernel spawns only the bounded init image and grants a documented one-shot
   bootstrap capability set.
2. Init uses a validated declarative graph, explicit readiness, stable activation
   ports, service domains, restart/watchdog/rate limits, and deterministic recovery
   and shutdown.
3. System services receive only declared capabilities and filesystem views; no
   implicit global VFS, nameserver, device, system, console, or parent authority
   remains.
4. Nameserver, block, filesystem, mount/dev/proc policy, input/GPU, network device,
   authentication coordination, and remaining process policy execute in isolated
   EL0 services as recorded by the kernel-model ledger.
5. Normal path lookup, filesystem parsing, mount policy, block queue policy,
   page-cache policy, and service discovery policy do not execute in EL1.
6. Every migrated service has bounded queues/resources, peer-death and restart
   semantics, confused-deputy tests, and real consumer-path evidence.
7. An authorized stable `PagerFile` can reach the kernel executable boundary
   without kernel VFS or path lookup. Item C C6 owns the later fault-cookie,
   recursion, cancellation, pager-death, VM-object, and EL0 page-cache protocol.
8. The host/fuzz/failure-injection, fresh-media 1/4/8-vCPU QEMU, repeated 8-vCPU,
   reproducibility, and required physical-hardware gates pass and are recorded in
   `AUDIT.md`.

## Suggested commit sequence

Keep each milestone reviewable and preserve a working compatibility path until its
replacement passes behavior and failure gates:

1. `docs(services): freeze Item B boundary contracts`
2. `feat(process): add capability-native spawn and service domains`
3. `feat(ipc): add rebindable service ports and remote objects`
4. `feat(boot): add immutable service boot bundle`
5. `feat(init): add transactional unit supervision`
6. `feat(services): move capability discovery to EL0`
7. `feat(device): add bounded IRQ MMIO and DMA delegation`
8. `feat(block): move virtio block service to EL0`
9. `feat(vfs): add EL0 filesystem providers and namespace service`
10. `feat(sandbox): enforce service filesystem views`
11. `feat(device): move input GPU and network drivers to EL0`
12. `feat(policy): move remaining process policy to EL0`
13. `refactor(kernel): remove transitional EL1 services`
14. `docs(audit): close Item B service isolation`

## Non-goals

- Reimplementing systemd's full command surface, D-Bus API, cgroup hierarchy,
  generators, timers, automounts, or Linux compatibility behavior.
- Treating UID 0, a PID, a path, or a service name as a substitute for a
  capability.
- Giving init a permanent copy of every root authority for convenience.
- Moving source files to `apps/` while retaining kernel pointers, global tables,
  or shared EL1 execution.
- Introducing file-backed demand paging before the B6 boundary and C6 pager
  contracts are ready.
- Weakening P0/P1 user-copy, capability, ownership, crash-consistency, SMP,
  logging, authentication, or reproducibility guarantees during migration.
