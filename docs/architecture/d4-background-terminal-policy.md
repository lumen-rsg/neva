# D4: background terminal mutation and SIGTTOU

Implemented 2026-09-12 for Silt's UART controlling-terminal profile. This closes
the bounded background-mutation item, not full POSIX or overall D4 acceptance.

## Contract and ownership

The reference is the Open Group's
[General Terminal Interface, terminal access control](https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/V1_chap11.html).
Background writes are subject to SIGTTOU when TOSTOP is enabled. Terminal
parameter changes, including tcsetattr and tcsetpgrp, use that restriction
regardless of TOSTOP. A caller ignoring or blocking SIGTTOU may proceed without
generating the signal for any member of its group.

Silt now implements the following bounded behavior:

| Background operation | Default SIGTTOU | Ignored or blocked | Caught |
| --- | --- | --- | --- |
| write, TOSTOP clear | allowed | allowed | allowed |
| write, TOSTOP set | stop before output | allowed, no signal generated | EINTR, no output |
| tcsetattr(TCSANOW) | stop before mutation | allowed, no signal generated | EINTR, unchanged |
| UART tcsetpgrp | stop before handoff | allowed, no signal generated | EINTR, unchanged |

After default stop/continue, libc retries the operation. Continuing in the
background causes another stop; moving the job foreground permits completion.
A changed caught-signal epoch ends the operation with EINTR rather than
silently restarting it. `nsh`, like dash, ignores SIGTTOU as a job-control shell
so it can reclaim the terminal while its previous foreground job owns it.

`ttyd` checks WRITE when TOSTOP applies, and always checks SET_ATTRIBUTES before
changing state. The request carries the caller's own ProcessGroup capability;
membership uses the kernel-authenticated service caller PID, not caller-supplied
assertions about signal disposition. A missing or foreign-group capability
cannot authorize a background setter. GET_ATTRIBUTES remains observational.
Hung-up terminals fail without generating background-access signals. A
restarting UART with no restored owner also rejects attribute mutation.

UART foreground handoffs still pass through sessiond's catalog. After validating
the target group and session, sessiond checks the calling process against the
retained foreground group. For a background caller it obtains the caller's own
group through its private JobControl authority and applies the same conditional
signal rule before handing off. Clients still cannot invoke direct UART
SET_FOREGROUND; the manager's privileged direct operation remains available
for bootstrap and restart recovery.

## Minimal kernel mechanism

ProcessGroup RPC 7, `SIGNAL_IF_MEMBER_UNMASKED`, appends to the frozen V1 ABI.
Arguments are member PID and signal number, with arg2 zero. It requires
SIGNAL|RPC rights, validates the PID's membership and pins generation-qualified
members through the existing path. SIGKILL is deliberately invalid for this
conditional operation; the existing unconditional methods are unchanged.

The scheduler tests the member's blocked mask and ignored disposition under the
same scheduler lock used to generate the group signal. If suppressed, the RPC
returns WOULD_BLOCK **without changing any pending signals or stopping any
peer**. Otherwise it generates the signal and returns OK. The services interpret
these outcomes as permission or interruption according to terminal policy.
There is no terminal parsing, TOSTOP state, or foreground selection in EL1.

Background reads use the same suppression mechanism: ignored/blocked SIGTTIN
still denies input, but no longer stops other members when the initiating
thread cannot receive it. The foreground owner check remains service-owned.

## Additional defect exposed by the tests

A successful terminal write of a string literal emitted the byte but returned
EIO. Service payloads are bidirectional; libc passed the read-only source as
the reply destination, causing reply copyback to fault after the output side
effect. `silt_tty_write` now stages each bounded chunk in writable memory before
calling ttyd. The tests check the exact write return value, not just visible
UART text. This avoids retry-driven duplicate output after that false failure.

## Tests and remaining scope

`check-terminal` creates real suspended child jobs through sessiond and runs
24 cases: three operations, four dispositions, both TOSTOP settings (excluding
the redundant caught/write/no-TOSTOP case), plus negative authority probes.
The parent verifies stop status and unchanged state before placing a child
foreground and continuing it. Ignored/blocked cases include a same-group peer
with default SIGTTOU, held on an Event until after the operation. An Event
handshake, not a sleep, establishes its disposition; the peer must exit normally
without stopping. Unblocking the caller must not deliver a deferred SIGTTOU.
Caught cases require EINTR and exactly one handler invocation.

The UART runner additionally drives dash through background `tcsetattr` with
TOSTOP clear, verifies the old erase character, runs `bg` and observes another
stop, then runs `fg` and verifies the mutation. The test restores the erase
character before the remaining interactive/restart checks.

The native signal-return test covers default/ignored/caught/blocked generation
predicates, and the ABI test freezes RPC 7. Runtime coverage exercises the actual
scheduler-locked generation path and capability/member checks.

Still outside this slice: orphaned-group detection/EIO rules, full controlling
terminal acquisition and POSIX PTY session semantics, unsupported termios
actions/flags, broader job/trap conformance, and interruption/longjmp resource
cleanup. Private PTY control remotes retain their administrative foreground
handoff semantics; do not generalize the UART tcsetpgrp qualification to them.
The earlier unattributed background-job timeout and historical provider failures
remain recorded in the preceding D4 evidence. No hardware qualification or full
D4 closure is claimed. Both worktrees remain uncommitted.

## Verification evidence

The final Silt **1/4/8/8/8/8-vCPU** sequence passed **96 checks on every run**,
including 24 injected ttyd/sessiond crashes and four consecutive SMP-8 passes.
Neva's normal **1/4/8-vCPU** regression passed **94/97/101 checks**. Neva's
**34 native tests** and Silt's **three host/reference checks** also passed.
These are local QEMU and host results, not physical-hardware evidence.

Frozen artifacts used for the final matrices (SHA-256):

| Artifact | SHA-256 |
| --- | --- |
| `neva-microkernel/build-meson/neva.elf` | `8ff83cd4195dd2e6a8663ac07bdf412e4b562188315f70997809a3294d8f98a7` |
| `silt-os/build/silt-rootfs.img` | `200cf8dd2017af6e4f89df397f0a1a72b41a030c742e1f2df8a87e0e5da53c75` |

Local ignored logs: Silt `build/d4-terminal-matrix.log` and
`build/d4-terminal-{1..6}.uart.log`; Neva
`build-meson/d4-terminal-kernel-matrix.log`; host results in each build
directory's `d4-terminal-host-final.log`. The earlier diagnostic logs
`build-meson/d4-terminal-focused{,-v2}.log` capture the read-only write-buffer
failure described above; they are not acceptance runs.

Reproduce the runtime gates from the respective repository roots:

```sh
# Silt (repeat --smp 8 four times after the 1/4 runs)
python3 tools/test_rootfs.py --neva-source ../neva-microkernel \
    --neva-build ../neva-microkernel/build-meson \
    --rootfs build/silt-rootfs.img --smp 1 --restart-tests

# Neva (repeat with --smp=4 and --smp=8)
python3 tools/test_runner.py build-meson --skip-build --smp=1
```
