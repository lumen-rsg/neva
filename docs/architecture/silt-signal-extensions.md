# Silt signal and terminal extensions

These append-only extensions support Silt's D4 interactive-shell bring-up.
They do not reopen or redefine the closed kernel audit, and do not establish
full POSIX signal or terminal conformance. Existing syscall numbers, the
272-byte TrapFrame, and existing wait result registers retain their meanings.

## Signal syscalls

| Number | Name | Inputs | Results |
| ---: | --- | --- | --- |
| 68 | SIGNAL_ACTION | x0 signal, x1 handler, x2 action mask, x3 update (0 query, 1 set) | x0 old handler, x1 old mask; x0 -1 on invalid input |
| 69 | SIGNAL_MASK | x0 operation (0 block, 1 unblock, 2 replace, 3 query), x1 mask | x0 old mask, x1 caught-signal delivery epoch; x0 -1 on invalid input |
| 70 | SIGNAL_SUSPEND | x0 temporary mask | INTERRUPTED after a caught handler; BAD_STATE for unsupported nested suspension |
| 71 | SIGNAL_UNWIND | x0 nonlocal-jump target stack pointer | x0 zero; abandons a handler only when the target is at/above its interrupted SP and within the user stack |

Masks use bit N for signal N. Invalid/reserved bits and unmaskable SIGKILL /
SIGSTOP bits are discarded. Action update rejects uncatchable signals and
non-executable/misaligned handler addresses; querying them is allowed. The
legacy SIGACTION syscall 14 retains its handler-only update semantics.

Action, pending, mask, suspension, and delivery-state transitions serialize
with the scheduler lock. Handler entry saves the original mask and applies
the action mask plus its own signal bit. SIGRETURN restores the original mask
and saved integer/FP context. SIGNAL_UNWIND only releases the signal frame and
mask; libc restores the selected nonlocal-jump register context itself.

Fork copies dispositions, masks, and a possible active handler frame, but
clears pending/synchronous signals. Exec resets caught dispositions and active
handler state, preserving ignored dispositions, the blocked mask, and pending
signals. Default SIGCHLD/SIGCONT are ignored; stop signals exposed by a mask
change go through scheduler stop transitions, never the default-fatal path.
SIGCONT resumes a stopped process even if its handler is masked. A stopped
SIGNAL_SUSPEND remains waiting until a caught signal is delivered.

Nested handlers, siginfo, alternate stacks, and restart flags remain outside
this ABI. Silt rejects nonzero sigaction flags rather than silently promising
those semantics. The kernel remains compiled with `-mgeneral-regs-only`.

## Interrupted Event waits

EVENT_WAIT_SIGNAL_EPOCH is the appended Event-wait flag bit 1 (value 2).
When set, SYS_EVENT_WAIT consumes x3 as the expected caught-signal delivery
epoch. Under the scheduler lock, a mismatch returns INTERRUPTED before
consuming the Event or registering a waiter. Without the flag, x3 remains
ignored and existing Event wait behavior is unchanged. SIGNAL_MASK query
obtains the token; handler entry advances it. This closes the gap between an
EL0 service-backed readiness query and its blocking Event wait without putting
filesystem/terminal policy in EL1.

## Wait-result extension

WAIT and WAIT_CAPABILITY append termination signal in x4 for WAIT_KIND_EXITED;
zero means an ordinary exit. x2 retains the legacy exit code (including
128 + signal for signal death), so old consumers continue to work. x4 is zero
for stop/continue reports. Silt uses it to distinguish exit(130) from SIGINT.
SIGCHLD notification is published before a waiting parent can consume the
child's parent relationship.

## ttyd extension

PTY_SLAVE_RPC_GET_FOREGROUND = 11 reports the foreground group's leader PID,
not its kernel group-object ID. No capability can be looked up from that PID.
GET_ATTRIBUTES with arg0=0 retains the flags result; arg0=1 returns five bytes
packed at shifts 0/8/16/24/32: erase, kill, EOF, interrupt, suspend.

Foreground transfer through libneva now includes INSPECT as well as RPC and
SIGNAL, allowing ttyd to answer the leader query. ttyd still accepts the old
signal-only attenuation for existing clients; their foreground identity query
can fail. Neither path delegates membership administration.

See Silt's `docs/architecture/signals-and-terminal.md` for its narrower libc
profile and the still-open D4 restart/hard-kill endpoint-lifecycle work.

## Verification status, 2026-09-05

The cross-build and 32 host suites pass, including appended syscall/TTY/Event
ABI assertions and signal frame/mask/epoch tests. A final Neva SMP-8 regression
run passed 101 checks. Earlier D4 snapshots passed 94/97 checks at 1/4 vCPUs.

Silt's final 1/4/8/8-vCPU sequence passed its 82 checks on the first three runs
but failed the repeated SMP-8 boot gate. During `B4_RESET_ACTIVE_IO`, blockd
faulted with ESR `0x9200004f`, FAR `0x0400fe50`, and ELR `0x13b1c` (`submit` in
that build). Later `B3_INITD_READY` never appeared and the shell did not respond
to resynchronization. Other attempted SMP boots reported filesystem-provider
parse failures. No root cause or fix for these failures is claimed here.

An isolated `git archive ce1ea4e` baseline passed four consecutive 101-check
SMP-8 runs. This is comparison evidence, not proof of absence of a baseline
race. The Silt trace is in its ignored `build/d4-rootfs-matrix.log`; the D4
changes remain uncommitted and acceptance stays open.

### Follow-up, 2026-09-12

A captured SMP-8 stall identified a pre-existing scheduler/Process lock
inversion in reaper Event notification. The fix has a deterministic native
regression and a clean Silt 1/4/8/8/8/8-vCPU matrix (82 checks per run). See
[the diagnosis and evidence](d4-process-exit-deadlock.md). The reset-time blockd
fault also occurs in successful boots and is not the identified deadlock.
D4's active-job restart and hard-kill endpoint-lifecycle work remain open.
