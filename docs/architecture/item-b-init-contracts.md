# Item B Init Foundation Contracts

Status: init v1 accepted, capability-native B2 production cutover complete
2026-08-11, and manifest-derived B6 namespace enforcement complete 2026-08-14

Audit source: `AUDIT.md`, architectural roadmap Item B

Implementation: `services/initd`

Plan: `docs/plans/item-b-services-filesystem-boundary.md`

## Scope

This document freezes the bounded manifest, dependency transaction, and service
state semantics shared by the host unit compiler and the freestanding EL0 init
manager. The B1 kernel protocols used by the production backend are frozen in
`docs/architecture/item-b-service-abi.md`.

The following are normative v1 contracts:

- `NevaUnitManifestV1` byte layout, bounds, integrity check, and canonical form;
- unit, dependency, restart, root-view, capability-binding, and filesystem-rule
  values represented by that manifest;
- start-transaction closure, conflict, readiness-ordering, and cycle behavior;
- generation validation for readiness, watchdog, and exit events; and
- restart delay, exponential backoff, watchdog, timeout, and rate-limit behavior.

The production backend is `services/initd/app/capability_backend.c`. Transitional
`apps/init.c`, `/etc/init.cfg`, and the PID/path backend are not in the boot path.
Spawn, process/domain, stable-port, named-startup, BootBundle, credential move,
and recovery-action behavior is capability-native. Vfsd consumes the same
verified manifest and enforces the filesystem records as sealed per-unit views.

No unfrozen mechanism may change the observable v1 manifest or transaction
semantics without a versioned contract amendment.

## Source and runtime boundary

Human-readable `.unit` files are build/administration input. The host-side
`services/initd/tools/unitc.py` compiler is the only early-boot text parser. Initd
consumes a compiled manifest and rejects it before publishing any job if validation
fails.

The same C decoder in `services/initd/src/manifest.c` is compiled into the EL0
image, native tests, and the sanitizer fuzz target. There is no alternate trusted
decoder or packed-struct fast path.

The freestanding core does not allocate memory or invoke Neva syscalls. Platform
operations are supplied through `InitBackendVTable`. Policy code must not bypass
that boundary.

## Manifest envelope

All integers are unsigned little-endian values. Records are byte-decoded and do
not depend on C structure packing or alignment.

### Header

The header is exactly 72 bytes:

| Offset | Width | Field | v1 requirement |
| ---: | ---: | --- | --- |
| 0 | 4 | magic | `0x314D494E`, bytes `NIM1` |
| 4 | 2 | version | `1` |
| 6 | 2 | header size | `72` |
| 8 | 4 | total size | exact input length |
| 12 | 4 | CRC-32 | IEEE CRC-32 over the complete manifest with this field treated as zero |
| 16 | 2 | unit count | 1 through 64 |
| 18 | 2 | edge count | 0 through 512 |
| 20 | 2 | capability count | 0 through 512 |
| 22 | 2 | filesystem-rule count | 0 through 1024 |
| 24 | 2 | unit record size | `64` |
| 26 | 2 | edge record size | `8` |
| 28 | 2 | capability record size | `24` |
| 30 | 2 | filesystem-rule size | `32` |
| 32 | 4 | string-table size | 1 through 32768 |
| 36 | 4 | unit offset | exactly 72 |
| 40 | 4 | edge offset | exact end of units |
| 44 | 4 | capability offset | exact end of edges |
| 48 | 4 | filesystem-rule offset | exact end of capabilities |
| 52 | 4 | string offset | exact end of filesystem rules |
| 56 | 4 | flags | zero |
| 60 | 12 | reserved | zero |

Every section is canonical and contiguous in the order above. Gaps, overlaps,
aliases, trailing bytes, alternative record sizes, nonzero reserved fields, and
integer overflow are invalid even if individual references would remain in bounds.

The CRC detects corruption and parser differential errors; it is not an
authentication mechanism. Boot-bundle authenticity remains a separate B1/B2
contract.

### String table

Offset zero contains an empty NUL-terminated string. Every reference is relative
to the start of the string table, names a byte length excluding the terminator, and
must have a NUL byte at exactly `offset + length`. Embedded NUL, out-of-bounds
terminators, control characters, non-ASCII v1 text, and overlong fields are
invalid.

Unit and local capability names are 1 through 63 bytes and contain only ASCII
letters, digits, `.`, `_`, `-`, `@`, or `:`. Executable/provider/path fields are
bounded printable ASCII. The maximum executable/path field is 255 bytes and argv
data is at most 256 bytes.

Names and paths are labels inside already-authorized catalogs or namespace views;
they never create authority.

## Unit record

Each unit record is exactly 64 bytes:

| Offset | Width | Field |
| ---: | ---: | --- |
| 0 | 6 | name string reference |
| 6 | 1 | unit kind |
| 7 | 1 | service type |
| 8 | 6 | executable string reference |
| 14 | 2 | unit flags |
| 16 | 6 | argv string reference |
| 22 | 1 | restart policy |
| 23 | 1 | critical action |
| 24 | 4 | start timeout in milliseconds |
| 28 | 4 | stop timeout in milliseconds |
| 32 | 4 | watchdog interval in milliseconds |
| 36 | 4 | initial restart delay in milliseconds |
| 40 | 4 | restart backoff cap in milliseconds |
| 44 | 4 | start-limit interval in milliseconds |
| 48 | 4 | stable-ready interval in milliseconds |
| 52 | 2 | start-limit burst |
| 54 | 1 | root-view mode |
| 55 | 1 | private-tmp boolean |
| 56 | 6 | named root-view string reference |
| 62 | 2 | reserved, zero |

Unit kinds are `service=1`, `endpoint=2`, `mount=3`, and `target=4`. Service types
are `simple=1` and `notify=2`; non-service units encode zero. Restart policies are
`no=0`, `on-failure=1`, and `always=2`; non-service units encode `no`.

Only bit zero of unit flags is defined and means critical. A critical unit must
select exactly one terminal action: `rescue=1`, `reboot=2`, or `halt=3`. A
noncritical unit encodes action zero.

Service start/stop timeouts and start-limit bursts are nonzero. Durations are at
most 86,400,000 milliseconds. A nonzero backoff cap is not below the initial
restart delay. Watchdog zero disables watchdog enforcement.

Root-view modes are `empty=0`, `system-ro=1`, and `named=2`. A named root has a
nonempty unit-name string reference; other modes encode the empty reference.
`PrivateTmp` is zero or one. The manifest requests these views; the future
capability-native backend must construct and authorize them before spawn.

## Dependency edges

Each eight-byte edge contains `source:u16`, `target:u16`, `type:u8`, and three zero
reserved bytes. Both indices must name distinct units. Duplicate `(source, target,
type)` edges are invalid. Each source has at most 16 edges of one type.

Types are:

| Value | Source meaning |
| ---: | --- |
| 1 | `Requires=` |
| 2 | `Wants=` |
| 3 | `After=` |
| 4 | `Before=` |
| 5 | `Conflicts=` |
| 6 | `BindsTo=` |
| 7 | `PartOf=` |
| 8 | `OnFailure=` |

A start transaction begins with the requested root unit and repeatedly adds the
targets of `Requires` and `Wants` edges whose source is included. Other edge types
do not pull units into the transaction.

If both endpoints of an included `Conflicts` edge are present, planning fails
without publishing jobs.

V1 readiness precedence is:

- `source Requires target`: target must be ready before source starts;
- `source After target`: if both are included, target reaches ready or a terminal
  failed state before source starts;
- `source Before target`: if both are included, source reaches ready or a terminal
  failed state before target starts.

A failed `Requires` target fails its dependent. A failed ordering-only predecessor
does not by itself fail the successor. This explicit readiness rule is stricter
than merely ordering process creation.

The planner performs a bounded, nonrecursive closure and deterministic topological
sort. Among currently eligible units, the lowest manifest index is selected. It
records a readiness level for parallel backend scheduling. Any hard-readiness or
ordering cycle returns `INIT_STATUS_CYCLE`; no declaration order or scheduler
yield breaks a cycle implicitly.

## Capability bindings

Each 24-byte binding contains:

- unit index at offset 0;
- kind at offset 2: `require=1`, `provide=2`, or `credential=3`;
- flags at offset 3: `optional` bit 0 and `move` bit 1;
- local-name string reference at offset 4;
- zero reserved halfword at offset 10;
- provider string reference at offset 12;
- zero reserved halfword at offset 18; and
- nonzero requested rights at offset 20.

Each unit has at most eight bindings and local names are unique within that unit.
The manifest can only request or attenuate capabilities. The B1 backend must
resolve each nonoptional binding from pre-existing delegated authority and install
the complete set atomically. Text cannot mint a capability or amplify rights.

## Filesystem rules

Each 32-byte rule contains unit index, kind, flags, source and target string
references, a byte quota, and requested rights. Reserved halfwords are zero. The
target is an absolute presentation path inside the unit's namespace view, not the
machine-global root. Each unit has at most 16 rules.

Nonempty source paths and every target path are canonical absolute paths: `/` is
the only path ending in a slash, and empty, `.` and `..` components are invalid.
The binary parser enforces this rule as well as `unitc`, so build-tool bypass does
not weaken the boundary. Requested rights are nonzero known v1 rights.

Kinds are read-only, no-exec read-only, read-write, state directory, runtime
directory, preopened file, device, and proc view. Resolution flags are `NOFOLLOW`, `BENEATH`, and
`NO_XDEV`. `unitc` rejects overlapping writable grants. Writable, state,
runtime, and temporary grants do not imply execute-map authority. The namespace
backend resolves sources through its provider authority and passes only the
sealed result view to the child.

Every service receives a nontransferable namespace identity from
`NEVA_NAMESPACE_UNIT_VIEW_BASE`. Vfsd validates `manifest.base` independently,
derives the unit by bounded object identity, applies longest-target-prefix rule
selection, and maps only the declared source suffix. `Root=empty` has no fallback;
`Root=system-ro` has a read/metadata/execute fallback; a matching rule or
unit-private `/tmp` overrides that fallback. Unknown, malformed, traversal, and
out-of-ceiling requests fail closed.

## Supervisor state contract

Unit runtime state is:

```text
inactive -> queued -> starting -> ready -> stopping
                ^         |         |          |
                |         v         v          v
                +---- backoff <--- failed <----+
```

Every start attempt increments a nonzero 32-bit instance generation before calling
the backend. Readiness, watchdog, and exit events name both unit and generation.
An event for an older generation returns `INIT_STATUS_STALE` and changes no state.

Targets become ready when their hard dependencies and ordering predecessors meet
the rules above. Simple services become ready after successful backend start.
Notify services remain starting until an authenticated readiness event arrives.
The production control port returns kernel-authenticated caller PID metadata;
initd requires it to match the current process for the supplied unit and then
validates the instance generation. A sibling cannot report readiness on another
unit's behalf.

Start timeout or watchdog expiry requests forced stop and retains the initiating
failure reason through the eventual exit event. Stop timeout repeats the forced
stop request and remains non-successful; the backend must eventually provide a
terminal domain-exit event.

`Restart=always` restarts after every terminal result. `on-failure` excludes a
clean result. `no` never restarts automatically. The first delay is
`RestartDelayMs`; subsequent failed activations double the delay up to
`RestartBackoffMaxMs`. Reaching `StableReadyMs` resets the delay.

Start attempts are counted in an absolute monotonic window. When the declared
burst is exhausted before the interval expires, no backend start occurs and the
unit becomes failed with `INIT_RESULT_RATE_LIMIT`. Time moving backward resets the
window rather than granting ambiguous ordering.

A start transaction is successful when its root becomes ready and failed when its
root reaches terminal failed state. Wanted units may continue their own supervised
lifecycle after the root transaction completes.

## Versioning rule

Manifest v1 is append-only only through a new manifest version: changing field
meaning, record size, numeric values, CRC coverage, limits, canonical layout,
transaction closure, readiness precedence, or generation/restart semantics
requires a versioned contract amendment and dual-version migration tests.

Adding a new source key that compiles entirely into existing semantics does not
change the wire version, but `unitc` must continue to reject unknown required keys.
Reserved bits and bytes remain zero until allocated by an amended contract.
