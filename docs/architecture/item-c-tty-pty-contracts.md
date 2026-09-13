# Item C TTY and PTY Contracts

Current D4 implementation: [sessions and POSIX PTYs](d4-session-pty-closure.md).
The session-refusal and heartbeat-only descriptions below are historical contracts
for the earlier profile; the linked record defines the extended personality.

Status: frozen v1 and implemented, C8 closed 2026-08-15

Applies to: milestone C8 in
`docs/plans/item-c-vm-process-primitives.md`

Dependencies: the Item C event and C7 process/job-control contracts, plus the
Item B restart-stable service runtime

The appended foreground-leader query and control-character query selector are
specified in `docs/architecture/silt-signal-extensions.md`.

## Decision and boundary

This document freezes the C8 terminal ABI. Numeric values, record layouts,
queue limits, capability requirements, and observable terminal transitions are
append-only. A change requires a new version, a migration note, matching ABI
assertions, and behavior coverage.

EL1 owns typed Remote identity, capability transfer, Event wait/wakeup, peer
retirement, UART interrupt delivery, and atomic ProcessGroup signalling. The
supervised EL0 `ttyd` owns PTY allocation, line discipline, echo, control
characters, terminal queue policy, foreground selection, and hangup policy.
The kernel never parses terminal input or selects a foreground group.

The existing `IpcConsole` PID proxy and pathname/custom-console spawn syscalls
are not part of the C8 production path. A terminal server, emulator, shell, or
job is selected only by an explicit typed capability.

## Canonical ABI

`ports/neva_abi.h` allocates object types. `ports/tty.h` is the single public
source for interface identifiers, methods, records, flags, control characters,
and bounds. Kernel and userspace include those headers directly.

| Value | Object type | Meaning |
| ---: | --- | --- |
| 40 | `TTY_CONTROLLER` | Authority to open the UART terminal or allocate a PTY pair. |
| 41 | `PTY_MASTER` | Terminal-emulator side of one pair. |
| 42 | `PTY_SLAVE` | Session/job side carrying standard terminal I/O. |

The controller, master, and slave are typed restart-stable ServicePort remotes.
Their `interface_id` must respectively equal `NEVA_TTY_CONTROLLER_INTERFACE_ID`,
`NEVA_PTY_MASTER_INTERFACE_ID`, and `NEVA_PTY_SLAVE_INTERFACE_ID`. Object IDs
are nonzero service-local identity; they are never accepted as authority.

Controller methods are `QUERY=1`, `OPEN_UART=2`, and `CREATE_PTY=3`. The latter
two return one transferred typed handle. `CREATE_PTY` returns the master; the
master's `OPEN_SLAVE=2` returns an attenuated slave for the same pair.

Master methods are `QUERY=1`, `OPEN_SLAVE=2`, `WRITE_INPUT=3`,
`READ_OUTPUT=4`, `SET_WINDOW=5`, `HANGUP=6`, `HEARTBEAT=7`, and
`DUP_STATE_EVENT=8`. Slave methods are `QUERY=1`, `READ=2`, `WRITE=3`,
`DUP_STATE_EVENT=4`, `GET_ATTRIBUTES=5`, `SET_ATTRIBUTES=6`,
`GET_WINDOW=7`, `SET_FOREGROUND=8`, and `HANGUP=9`.

Methods 1 through 32 use the ServicePort method mask. Unknown methods return
`NOT_SUPPORTED`; a method excluded from a Remote's immutable mask returns
`ACCESS_DENIED` before delivery to ttyd.

## I/O and event semantics

`WRITE_INPUT` and slave `WRITE` copy at most `NEVA_TTY_IO_MAX` bytes through
the service payload window. The payload is borrowed only for the invocation.
The provider must not retain its address after reply.

Slave `READ` and master `READ_OUTPUT` return one encoded byte. A byte is
returned as `byte + 1`; zero is canonical EOF. `WOULD_BLOCK` means no byte or
EOF is currently available. Clients duplicate the shared terminal state Event,
wait, and retry. Spurious wakeups are permitted and must be handled by retrying
the capability operation. This replaces console polling and timed sleeps.

`SERVICE_BINDING.REGISTER_PEER_EVENT=3` registers the terminal state Event as
the binding's peer-completion Event. Ttyd signals it after an input commit,
output drain, attribute/window transition, foreground transition, or hangup.
Binding retirement completes it with `PEER_RESTARTED` or
`PEER_CLOSED`, waking every waiter. Clients then discard the stale Event and
retry the restart-stable terminal Remote; no waiter may remain stranded on an
EL0-owned Event after service death.

The UART console exposes read-only `DUP_READ_EVENT=11` and administrative
`REGISTER_READ_EVENT=12`. Ttyd creates its binding receive Event and registers
that exact writable Event; PL011 RX/timeout interrupts and service calls can
therefore wake its single-threaded loop without granting arbitrary console
clients signalling authority or requiring periodic `GETC` polling. Ttyd drains
all currently available UART bytes after each wakeup.

## Line discipline

New terminals start with `CANONICAL | ECHO | SIGNALS`, erase `0x7f`, kill
`^U`, EOF `^D`, interrupt `^C`, suspend `^Z`, and an 80 by 24 window.

In canonical mode ttyd keeps a bounded edit buffer. Erase removes one byte;
kill removes the current line; newline commits the line including newline; EOF
commits a nonempty partial line or produces one zero-length EOF indication.
Echo reflects accepted editing operations to the output side. Raw mode commits
each input byte immediately and does not reinterpret erase, kill, EOF, or line
boundaries. The `SIGNALS` flag independently controls interrupt and suspend
characters.

When signals are enabled, `^C` atomically signals `SIGINT` and `^Z` atomically
signals `SIGTSTP` through the exact retained foreground ProcessGroup
capability. The delegated handle carries `RPC | SIGNAL` only. Ttyd never looks
up a group by PID, process-group ID, session ID, UID, or root identity.

C8 appends `ProcessGroup.VALIDATE_SIGNAL_AUTHORITY=4`,
`ProcessGroup.CONTAINS_PROCESS=5`, and
`ProcessGroup.SIGNAL_IF_MEMBER=6`. All require `SIGNAL`, not `INSPECT`.
Validation compares the exact expected group generation and opaque session;
membership compares the service invocation's caller PID only while possession
of that exact group capability supplies authority. Neither method mints,
enumerates, or upgrades a group capability. `SIGNAL_IF_MEMBER` atomically
verifies that kernel-authenticated PID is a live member before signalling its
complete group.

`JobControl.DUP_MEMBER_GROUP=9` requires `ADMIN` and accepts a PID plus the
opaque session identity only as selectors under that JobControl capability. It
returns an attenuated `RPC | SIGNAL | INSPECT | TRANSFER` group handle only for
a live matching membership. Sessiond uses it to implement UID-catalog
`DUP_OWN_GROUP`; untrusted clients never receive JobControl administration.

## Controlling session and background access

`SET_FOREGROUND` transfers one `NevaTtyForegroundV1` and the exact ProcessGroup
capability named by its handle field. Ttyd validates type, signal rights,
generation, and nonzero session identity before replacing the old foreground
authority. The session manager and shell retain policy ownership; ttyd retains
only the attenuated group handle and opaque session metadata.

For the UART, controller `OPEN_UART` accepts `NEVA_TTY_OPEN_CLIENT` in arg0
to mint a slave without direct `SET_FOREGROUND` method authority. Sessiond
retains the control remote and gives the client remote to nsh and descendants.
Libneva routes their foreground changes through session catalog method 25,
`SET_FOREGROUND(generation, session, transferred_group)`. Sessiond validates
the caller's live membership and the target's signal authority, generation,
session and JobControl identity, then retains the group on successful handoff.
Private PTY masters retain their existing direct-control behavior.

Slave method 12, `GET_FOREGROUND_INFO`, copies the retained owner's
`NevaProcessGroupInfoV1`; it returns metadata, not new signal authority. A
replacement sessiond matches that exact group/generation against JobControl
enumeration and recovers it through its existing administration capability.
Enumeration covers the full bounded 40-member snapshot instead of four entries.
Neither recovery path selects the initial nsh group merely because it is the
session leader. A restarted UART blocks reads/writes until ownership is restored
and discards input received while no owner exists.

See [D4 active-job recovery](d4-active-job-recovery.md) for the crash-injection
tests and the deliberately narrower ownership-continuity contract.

Reads from a process outside the foreground group return `ACCESS_DENIED`.
ProcessGroup RPC 7 conditionally generates the group signal only when the
authenticated member neither blocks nor ignores it. Suppressed SIGTTIN still
denies input, without stopping peers. With `TOSTOP`, a background write sends
SIGTTOU and returns `INTERRUPTED`, or proceeds without generating a signal if
the caller blocks/ignores SIGTTOU. SET_ATTRIBUTES applies that rule regardless
of TOSTOP; sessiond applies it to client UART foreground handoffs. The UID-scoped session
manager resolves `DUP_OWN_GROUP` through its JobControl authority and the
kernel-authenticated caller PID; ttyd never gains ambient PID signal authority.
The session manager provides a scoped terminal Remote or changes foreground
authority at job transition boundaries.

See [D4 background terminal policy](d4-background-terminal-policy.md) for
the supported UART profile, authority checks, and stop/continue/EINTR tests.

## Bounds, backpressure, and teardown

There are at most eight PTY pairs. Each terminal has a 256-byte input queue and
a 512-byte output queue. No operation allocates in proportion to untrusted
input. A write that cannot fit atomically returns `WOULD_BLOCK` without partial
mutation. Draining output or consuming input signals the shared state Event.

Master heartbeat leases are 500 ms. The GUI emulator refreshes its lease while
it owns a live master. Lease expiry, explicit master/slave hangup, service
retirement, or controlling-session teardown transitions the pair once to hung
up, drops foreground authority, wakes peers, and makes subsequent I/O return
`PEER_CLOSED`. Service runtime cancellation owns in-flight caller death; ttyd
does not retain caller PIDs or borrowed payloads.

The UART terminal has no expiring master lease. It hangs up only on explicit
session/service teardown and retains the early console solely as the bootstrap
provider and failure fallback.

## Shell and GUI integration

Sessiond supplies the initial shell a typed slave handle, retains the shell's
own group authority, and delegates only a signal-capable duplicate to ttyd.
The immutable startup page preserves the terminal handle across fork and exec,
so libsilt standard input/output/error continue through the same slave. Early
console fallback is allowed only when a process has no valid `tty` startup
entry or the TTY service is unavailable during bootstrap recovery.

The shell uses capability-returning fork. A child stops before exec while the
EL0 manager transactionally moves it from the shell group into a new group in
the same session. The shell retains the returned Process and ProcessGroup
capabilities in a bounded job record, then resumes the child. `jobs`, `fg`,
`bg`, foreground waits, and trailing `&` operate on those capabilities. Pipelines
and general file-descriptor duplication remain outside Item C.

The GUI terminal owns a PTY master, writes keyboard bytes through
`WRITE_INPUT`, drains `READ_OUTPUT` after Event wakeups, refreshes its lease,
and renders drained bytes before committing its compositor surface. It never
creates an `IpcConsole` or stores an ambient shell/server PID.

## Implemented validation and closure matrix

Automated evidence covers canonical edit/kill/EOF,
raw input, echo, window size, queue backpressure, explicit hangup, master lease
expiry, service death/rebind, and rights/type/generation rejection. QEMU must
exercise foreground and background jobs, `^C`, `^Z`, `jobs`, `fg`, `bg`,
background-read denial, and restoration of the shell foreground group.

The UART path must demonstrate PL011 Event wakeup without an 8 ms polling loop.
The GUI-device gate must create a compositor surface, drain PTY output into the
pixel grid, commit it, and report success only after the rendered buffer changes.
Endpoint registration or log-only output is not GUI terminal evidence.

The standard QEMU runner drives the UART with real control bytes and validates
`jobs`, `fg`, `bg`, `SIGTTIN`, `^C`, `^Z`, and foreground restoration. Its boot
transaction kills and restarts ttyd, observes the binding peer completion, and
requires sessiond to restore exact foreground authority before proceeding. The
B7 device gate separately requires `C8_GUI_TERMINAL: rendered PTY PASS` after
the PTY output changes the compositor buffer and the surface is committed.

The release evidence recorded in `AUDIT.md` includes the warning-clean build,
host and sanitizer suites, reproducibility, QEMU 1/4/8-vCPU matrices with two
clean SMP-8 runs, the B7 GUI/device consumer, and the affected VM rollback
matrix. C9 subsequently completed integration and audit closure; its release
evidence is recorded in `AUDIT.md`.
