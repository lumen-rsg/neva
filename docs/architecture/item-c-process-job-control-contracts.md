# Item C Process and Job-Control Contracts

Current D4 implementation: [sessions and POSIX PTYs](d4-session-pty-closure.md).
The session-refusal and heartbeat-only descriptions below are historical contracts
for the earlier profile; the linked record defines the extended personality.

Status: frozen v1, C7 implemented, 2026-08-15

Applies to: milestone C7 in
`docs/plans/item-c-vm-process-primitives.md`

Dependencies: Item C foundation contract v1, Item B capability-native process
objects, and the Item B8 user-session policy contract

The append-only Silt signal syscalls and wait x4 result extension are specified
in `docs/architecture/silt-signal-extensions.md`.

## Decision and boundary

This document freezes the C7 EL1 mechanism and EL0 process-manager contract.
Numeric values, record layouts, rights requirements, and observable transitions
are append-only. A change requires a new version, a migration note, compile-time
ABI checks, and behavior coverage in the same commit.

EL1 owns stable Process identity, typed JobControl and ProcessGroup objects,
unforgeable membership, atomic group signal delivery, scheduler stop/resume,
bounded child-state reports, and capability-selected wait. EL0 `sessiond` owns
session and process-group policy, POSIX-subset validation, foreground-group
selection, orphan policy, and the user-facing `getpgrp`, `setpgid`, `setsid`, and
`killpg` service surface. C8's EL0 TTY service receives only an attenuated
signal-only ProcessGroup capability.

A PID, session ID, process-group ID, UID, service-domain ID, or startup-unit ID
is observation metadata. None authorizes lookup, signal, wait, membership
mutation, or inspection. The Item B `ServiceDomain` remains a resource and
teardown container; it is never a POSIX session or process group.

## Canonical ABI

`ports/neva_abi.h` owns syscall and object-type values. `ports/service.h` owns
the append-only Process and ProcessFactory method values. `ports/job_control.h`
owns the C7 records, limits, transition values, and signal allocation.
Kernel and userspace include these leaf headers directly; handwritten record
mirrors are forbidden.

### Allocations

| Value | Object type | Meaning |
| ---: | --- | --- |
| 16 | `Process` | Stable generation-qualified process identity created by Item B. |
| 38 | `JobControl` | Recoverable manager authority and bounded membership registry. |
| 39 | `ProcessGroup` | One generation-qualified group and its signal/membership authority. |

| Syscall | Number | Contract |
| --- | ---: | --- |
| `WAIT_CAPABILITY` | 66 | Wait for a child selected by a Process or ProcessGroup capability. |
| `EXEC_IMAGE` | 67 | Commit an executable plus one opaque OS-personality handoff page. |

`WAIT_CAPABILITY(selector, options, absolute_deadline_ns)` returns status in
`x0`, display PID in `x1`, transition status in `x2`, and `WaitKind` in `x3`.
The options and result-kind values are the already-frozen C4 values. A Process
selector must name a direct child of the caller for an exit report. A group
selector considers only the caller's children that are members of that exact
group. Possessing another process's capability does not make it waitable.

The legacy PID-selected syscall 6 remains a compatibility surface for existing
tests and migration code. New libsilt and process-manager code uses syscall 66.
It is not legal to fall back from an invalid capability to a numeric PID.

### Process methods

The Item B methods remain unchanged:

| Method | Value | Required right |
| --- | ---: | --- |
| `QUERY` | 1 | `RPC | INSPECT` |
| `SIGNAL` | 2 | `RPC | SIGNAL` |
| `TERMINATE` | 3 | `RPC | SIGNAL` |
| `DUP_EXIT_EVENT` | 4 | `RPC | INSPECT` |
| `RESUME` | 5 | `RPC | ADMIN` |
| `QUERY_JOB_CONTROL` | 6 | `RPC | INSPECT` |
| `DUP_STATE_EVENT` | 7 | `RPC | INSPECT` |

`QUERY_JOB_CONTROL(record_ptr, record_size, reserved=0)` writes exactly one
`NevaProcessJobInfoV1`. Wrong size or a nonzero reserved argument returns
`INVALID_ARGUMENT` without copying partial output. A bad userspace range returns
`FAULT`. The record contains stable Process ID and generation, current state,
last transition, a nonzero monotonic state sequence, and the current opaque
JobControl/session/group identities and group generation. Numeric identity is
never accepted as authority by another operation.

An unattached process reports zero for every
job-control identity and flag. A normally published process starts at sequence
one and transition `RUNNING`; a suspended publication starts at sequence one
and transition `CREATED`, and consuming its resume advances it to `RUNNING`.
Terminal exit advances it to `EXITED`. The group fields become nonzero only at
the transactional membership-commit boundary.

`DUP_STATE_EVENT` duplicates a read-only counter Event signaled by each committed
state transition. `DUP_EXIT_EVENT` remains a distinct terminal-only event and is
not broadened into a job-control event implicitly.

### JobControl and ProcessGroup methods

`PROCESS_FACTORY_RPC_CREATE_JOB_CONTROL=5` accepts one exact
`NevaJobControlCreateV1`. Only the kernel-recognized bootstrap init Process may
invoke it on the root ProcessFactory. The limits must be nonzero, no larger than
`NEVA_JOB_CONTROL_MAX_GROUPS` and `NEVA_PROCESS_GROUP_MAX_MEMBERS`, and all flags
and reserved fields are zero in v1. The resulting `JobControl` is retained by
initd for recovery and explicitly copied to the supervised manager; it is not
published through named or inherited by ordinary jobs.

JobControl methods are:

| Method | Value | Required right |
| --- | ---: | --- |
| `QUERY` | 1 | `RPC | INSPECT` |
| `CREATE_GROUP` | 2 | `RPC | ADMIN` |
| `JOIN` | 3 | `RPC | ADMIN` |
| `LEAVE` | 4 | `RPC | ADMIN` |
| `ENUMERATE` | 5 | `RPC | INSPECT` |
| `REGISTER_MANAGER_PORT` | 6 | `RPC | ADMIN` |
| `DUP_MANAGER_PORT` | 7 | `RPC | ADMIN` |
| `RECOVER_GROUP` | 8 | `RPC | ADMIN` |

ProcessGroup methods are:

| Method | Value | Required right |
| --- | ---: | --- |
| `QUERY` | 1 | `RPC | INSPECT` |
| `SIGNAL` | 2 | `RPC | SIGNAL` |
| `DUP_STATE_EVENT` | 3 | `RPC | INSPECT` |

`REGISTER_MANAGER_PORT` retains exactly one typed ServicePort on the JobControl
and accepts its fixed user-catalog interface identifier. `DUP_MANAGER_PORT`
duplicates that retained port for a replacement manager; the replacement binds
the next port generation, so Remote capabilities held by live jobs continue to
name the same endpoint. `RECOVER_GROUP` upgrades one exact enumerated group to a
manager handle only after both the query capability and expected generation
match the retained membership registry. None of these methods accepts a numeric
process or group identity as authority.

## Identity, generations, and rights

Every Process, JobControl, and ProcessGroup has a kernel-assigned nonzero ID and
generation. Handle generation prevents closed-token reuse; object generation
prevents a retained metadata record from naming a replacement object. Both must
match where a request carries an expected generation.

Process-group membership records retain the Process and ProcessGroup objects.
They do not retain a scheduler thread pointer without a scheduler lifecycle pin.
The Process object remains queryable after the scheduler entity exits; its
terminal identity cannot alias a later PID. Final group destruction waits for
all membership links, handles, state-event observers, and in-flight signal
snapshots to release their references.

Rights are attenuated by use:

- process-manager administrative handles carry `RPC | ADMIN | INSPECT` and may
  carry `SIGNAL` only when policy requires direct signalling;
- a TTY receives `RPC | SIGNAL` on the foreground ProcessGroup, without
  `ADMIN`, `INSPECT`, or `TRANSFER`;
- ordinary jobs receive no JobControl administration capability and cannot
  create or join groups by presenting an ID;
- query-only clients receive `RPC | INSPECT`; and
- no object method treats UID zero, matching credentials, or a manager PID as a
  substitute for the required handle rights.

The legacy PID `KILL` authorization remains only during migration. It never
authorizes group signalling or membership, and C7 production callers do not use
it. C7 leaves that compatibility syscall explicitly deprecated; removing or
further confining it requires a separate ABI decision and cannot silently change
the capability methods.

## Membership model

A Process has at most one active C7 membership link. A link stores the retained
JobControl and ProcessGroup identities, an opaque nonzero session ID chosen by
the EL0 manager, the group generation, and leader flags required to enforce
atomic constraints. EL1 compares the opaque session identity but does not infer
login/session policy from it.

`CREATE_GROUP` validates and pins the leader Process capability, allocates all
group and membership metadata, then revalidates the Process generation and
unattached state before publishing both the group and the leader link at one
commit point. A caller cannot choose the kernel group ID or generation.

`JOIN` takes one exact `NevaProcessGroupMemberV1` containing Process and group
handles plus both expected generations. It rejects:

- wrong types, missing `ADMIN`, nonzero flags/reserved fields, or stale handles;
- a Process already attached to another JobControl;
- a cross-session move after a session identity has been established;
- movement of a session leader or a group leader that violates the manager's
  declared constraints;
- a terminating Process, group, or JobControl; and
- capacity exhaustion.

All allocation and capability pinning precedes commit. Failure leaves the
Process query, group membership list, counters, references, and state sequence
byte-for-byte unchanged.

`LEAVE` removes one exact link. Exit uses the same internal detach transaction.
The last member retires the group generation, wakes state observers, and makes
new signal snapshots fail `STALE`. A group ID is never reused as authority even
if a later group receives the same display number after wrap.

## Fork, spawn, exec, and exit

Fork inherits the parent's JobControl, opaque session identity, and ProcessGroup
by retaining the same objects during the all-or-nothing fork transaction. The
parent receives a stable Process capability for the child; the child's startup
self-Process capability names the child, while any other explicitly held
Process capabilities preserve their original objects and rights. A failed fork
restores handle, group-member, domain, scheduler, VM, and reference baselines.

Capability-native factory spawn remains manager-controlled. A normal spawn
starts unattached. To request a new or existing group, the manager uses
`START_SUSPENDED`, obtains the returned child Process capability, commits the
membership, and consumes `PROCESS_RPC_RESUME`. No child instruction executes
between publication and group attachment. A spawn without this sequence does
not implicitly inherit the manager's group.

Exec preserves the membership link, JobControl identity, session identity,
group identity, leader flags, and pending parent reports. It does not preserve
signal handlers except where the signal contract explicitly says so. Failed
exec changes none of those values.

Exit is terminal regardless of report-queue pressure. Scheduler resource
release precedes the parent exit report, as frozen by C4. Job membership detaches
after the Process becomes terminal and before a ServiceDomain is reported empty.
The JobControl and ServiceDomain locks are never nested. The Process object
retains its final membership metadata long enough for a terminal query and
manager notification, then clears the live link exactly once.

## Signal and scheduler state machine

C7 appends signal values 18 through 23:

| Value | Signal | Default action |
| ---: | --- | --- |
| 18 | `SIGCHLD` | ignore/notification |
| 19 | `SIGCONT` | continue |
| 20 | `SIGSTOP` | stop |
| 21 | `SIGTSTP` | stop |
| 22 | `SIGTTIN` | stop |
| 23 | `SIGTTOU` | stop |

The signal count becomes 24 when this state machine is enabled. `SIGKILL` and
`SIGSTOP` are uncatchable and unblockable. `SIGCONT` resumes a stopped Process
atomically before any catchable handler is considered. Ignoring or blocking
`SIGCONT` cannot suppress the resume. `SIGTSTP`, `SIGTTIN`, and `SIGTTOU` may be
caught or ignored; their default action stops.

`THREAD_STOPPED` is distinct from `THREAD_BLOCKED`: a blocked thread retains its
wait source, while a stopped Process is not runnable regardless of whether it
was ready or blocked. The scheduler records the pre-stop runnable/block state.
Continue restores that state; it never fabricates completion of an event, IPC,
pager, sleep, or child wait. Kill/exit cancels the underlying wait through its
existing owner-specific path before terminal cleanup.

ProcessGroup signal delivery first validates the signal and capability, then
under the membership lock snapshots and lifecycle-pins every live member of the
exact group generation. It releases the membership lock before entering the
scheduler. Delivery is all-or-nothing for stop/continue transitions: if report
capacity or lifecycle validation prevents one member transition, no member
changes state. Ordinary catchable pending-bit delivery may coalesce as the
existing signal ABI does. `SIGKILL` is terminal and cannot be rejected merely
because a parent failed to drain reports.

## Child reports and capability-selected wait

Each child owns a bounded FIFO of up to `NEVA_PROCESS_REPORT_MAX` stop/continue
reports plus the existing dedicated terminal exit report. A successful state
transition reserves its report before scheduler mutation. If the FIFO is full,
a nonterminal stop/continue request returns `LIMIT_REACHED` without changing
state. This bounded backpressure is a deliberate POSIX omission. Exit remains
admissible and cannot be displaced by nonterminal reports.

Every report contains Process identity and generation, transition kind, signal
or exit status, and a nonzero monotonic sequence. `WAIT_CAPABILITY` consumes the
oldest matching report selected by the caller's options. Stop and continue do
not reap; exit reaps only after C4's resource-release and lifecycle-pin checks.
Skipped kinds remain queued. `WAIT_NOHANG`, absolute deadlines, interruption,
and the one-authoritative-`SchedulerWaitRecord` rule remain unchanged.

One transition is reported at most once to the parent. `SIGCHLD` is queued only
after the report becomes visible. Parent death discards its children's pending
reports and applies the EL0 manager's orphan policy through retained group
capabilities; EL1 does not invent a replacement parent by PID.

## Manager restart and reconstruction

Initd retains the original JobControl administration object and its generation.
If `sessiond` dies, initd starts a replacement and transfers an attenuated copy
of that same object. It never reconstructs authority from names, process IDs,
group IDs, UIDs, or the ServiceDomain member array.

`ENUMERATE` returns a bounded generation-qualified snapshot of live groups and
Process identities. The restarted manager must query each returned Process and
ProcessGroup capability and reject any generation mismatch before rebuilding
its EL0 session tables. Enumeration does not mint signal-only TTY authority;
the manager must explicitly duplicate and attenuate the chosen foreground group
again. Old manager handles are revoked by normal process teardown.

The JobControl also retains the manager's exact ServicePort. A replacement
manager duplicates that port through its JobControl administration capability,
queries the retired generation, and binds the next generation. Existing Remote
capabilities therefore survive manager failure without acquiring any wider
interface, method, or group authority.

Each live or retained retired ProcessGroup holds its JobControl object alive, so
closing every administration handle cannot leave a dangling membership pointer.
If initd also loses the last administration handle, no replacement manager can
recover or rebind that authority: existing signal-only group handles remain
limited to their exact generation until normal group teardown releases the
internally retained JobControl. This fail-closed path prevents reconstruction
from numeric identities or acquisition over unrelated processes.

## Locking and teardown

Capability child-wait matching and stop transitions may take the Process lock
while holding the scheduler lock. The reverse order is forbidden: Process
state and exit-waiter Events must be signaled after releasing the Process lock.
The reaper detaches the exit-waiter list under that lock, then notifies and
releases the retained Events outside it. See the
[D4 deadlock regression](d4-process-exit-deadlock.md) for captured SMP evidence.

The ordinary mutation lock order is:

```text
capability pin (released before mutation)
    -> JobControl membership lock
        -> Process lock
```

The scheduler lock, ServiceDomain lock, event lock, VM lock, and service-port
lock are never acquired while the membership lock is held. Enumeration may take
the capability lock only to increment an already-retained object reference while
the membership snapshot is stable; it performs no handle-table mutation there,
and no capability-lock path acquires the membership lock. All handle publication
and reference release happen after unlocking, and last-reference destructors are
already deferred outside the capability lock. Other cross-subsystem work uses
prepare, lifecycle-pin, revalidate, commit, and deferred release. No object
destructor, Event signal, user copy, scheduler switch, service call, or memory
allocation runs under the membership lock.

Exit and manager-death teardown may discover work in either subsystem, but each
detaches a private list under its own lock and completes the other subsystem
after release. This preserves the Item B8 rule that ServiceDomain membership
and C7 job-control membership are independent.

## POSIX subset and deliberate omissions

Libsilt exposes `getpgrp`, `setpgid`, `setsid`, `killpg`, and group/session
queries through the EL0 manager. The initial subset omits:

- numeric-ID authorization and global `/proc`-style group lookup;
- permission based solely on UID or root identity;
- `ptrace`, `waitid`, `WUNTRACED` aliases beyond the frozen wait flags, and
  arbitrary parent reassignment;
- unlimited queued child transitions;
- kernel orphan-group policy and automatic terminal foreground selection; and
- multi-threaded processes, because the current schedulable Process remains one
  `NevaThread`.

These omissions are visible status results, not silent approximations.

The manager service uses append-only methods 16 through 24 for `getpgrp`,
`getpgid`, `getsid`, `setpgid`, `setsid`, `killpg`, job creation, own-group
duplication, and suspended-child group join. It authorizes an exact
caller Process identity carried by the service invocation and validates the
retained Process/ProcessGroup capabilities before answering or mutating state.
The current subset permits the existing session leader's idempotent `setpgid`,
rejects `setsid` for that leader, and requires exact retained group authority
for `killpg`. Silt creates one group per D3 pipeline: `fork` requests
`NEVA_FORK_START_SUSPENDED`, sessiond moves every child into that group, and
only then does Silt consume each child's one-shot `PROCESS_RPC_RESUME`.

## Validation and closure matrix

C7 is not closed until tests prove:

- forged handles, stale generations, wrong types, numeric-only requests,
  cross-session joins, arbitrary group creation, and unauthorized signals fail
  without mutation;
- fork inheritance, suspended spawn attachment, exec preservation, exit detach,
  leader constraints, group retirement, and all rollback baselines;
- exact FIFO stop/continue/exit reports with option filtering, no-hang,
  deadlines, interruption, parent death, and queue saturation;
- `SIGKILL`/`SIGSTOP` uncatchability, atomic `SIGCONT`, stopped blocked-wait
  restoration, and group-delivery all-or-nothing behavior;
- SMP races among membership, group signal, wait, exec, kill, exit, orphaning,
  and manager death without use-after-free, duplicate report, or stranded stop;
- manager restart enumerates the original JobControl generation and grants no
  additional signal authority; and
- strict build, host ABI/state tests, sanitizer domains, canonical QEMU at 1,
  4, and 8 vCPUs, and consecutive lifecycle-sensitive SMP-8 runs pass.

## Implementation boundary

C7 implements syscall 66, typed JobControl and ProcessGroup objects,
transactional membership, group signalling, stopped scheduling, bounded ordered
child reports, state events, fork inheritance, spawn attachment, exec
preservation, exit detach, manager enumeration/recovery, restart-stable service
ports, and the libsilt process-group/session surface. Numeric identities remain
metadata throughout. C8 is the next boundary: it delegates an attenuated
signal-only foreground-group capability to the EL0 TTY policy service.
