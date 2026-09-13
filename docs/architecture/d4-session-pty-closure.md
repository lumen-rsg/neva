# D4 sessions, controlling terminals and POSIX PTYs

Status: D4 accepted on 2026-09-13, including the selected session and PTY scope.
The matching Silt record is `../silt-os/docs/architecture/d4-closure.md`.
This supersedes the earlier session-refusal and GUI-lease-only limitations in
`item-c-process-job-control-contracts.md` and `item-c-tty-pty-contracts.md`.

## Authority and lifetime

Process GETSID/GETPGID, SETSID/SETPGID and DUP_GROUP implement the personality's
session/group transitions. Membership publication holds JobControl then Process
locks, prepares allocations before publication, and revalidates admission.
Session leaders, cross-session moves, nonchildren and children that committed
exec are refused. A failed exec does not revoke parent regrouping authority.
Fork inherits actual membership. A new session receives an opaque kernel identity;
its public SID and initial PGID are the creating PID. PID queries through self
use the existing credential inspection policy; sibling-group discovery is confined
to self's session. No raw PID becomes a capability for mutation.

Group identities remain immutable after retirement so retained wait selectors
can still collect old child reports. Retirement forbids signals and membership
mutation. Orphan detection uses the live parent graph within the same session,
updates the scheduler's cached orphan bit and delivers HUP/CONT after releasing
JobControl/Process locks. One reserved report slot permits mandatory orphan
continuation when all eight ordinary report slots are occupied. Regular stop/
continue admission remains bounded at eight. SIGSTOP remains unconditional;
default TSTP/TTIN/TTOU are discarded for orphaned groups, and orphaned terminal
access returns IO unless the applicable ignored/blocked-signal exception applies.

Ttyd owns controlling-terminal associations indexed by opaque session plus
JobControl identity. It verifies invocation caller PID against a transferred
ProcessGroup and retains the exact session leader Process capability. Acquisition
prepares all references, delivers the slave capability and only then publishes
association state before the next request. An eligible leader can acquire one
unassociated terminal; O_NOCTTY and nonleaders cannot. A retained descriptor is
ordinary I/O after setsid and does not confer the old controlling association.
`/dev/tty` resolves the current association, including after fork and exec.

Sessiond delegates an attenuated client controller. Clients can create POSIX
pairs, open named slaves/their controlling terminal and query slave metadata;
they cannot acquire the trusted UART controller or legacy terminal mutation
methods. Foreground replacement authenticates both caller and target groups and
requires the same session/JobControl identity. Generic incoming transfers are
closed once after dispatch; durable owners retain independent capabilities.

A POSIX master exists while its kernel RemoteObject remains referenced. Dup and
fork share that object; in-flight service calls also keep the logical endpoint
live. The provider-only COUNT_REMOTE method observes those lifetimes under the
ServicePort lock. Last-reference destruction unlinks the remote and wakes the
provider outside the lock. NONBLOCK state is shared by the remote across fork.
The existing GUI heartbeat lease remains a separate legacy interface.

Grant/unlock are distinct transitions. Slave ownership is the granting real UID,
with mode 0620 and group 0; the locked slave cannot be opened. Metadata queries
and stat do not acquire a controlling terminal. Master/slave names use identities
that are never reused within a provider instance. Final master closure drains
already queued slave input, then yields EOF; slave writes fail with IO. It detaches
the controlling association and sends HUP/CONT to a stopped foreground group.
Final slave closure yields IO to an empty master read; reopening is supported
while the master remains alive. Session leader exit detaches the association,
sends foreground HUP and permits later acquisition without destroying the pair.

## Terminal personality boundary

The expanded session and PTY lifecycle is implemented, rather than deferred to
another milestone. D4 still uses an explicit terminal-control subset; it is not
certification of every POSIX libc interface or serial-device option. Canonical
record boundaries include partial-line and empty EOF; noncanonical reads support
all four MIN/TIME cases, partial EINTR, and NONBLOCK precedence. The supported
controls are erase, kill, EOF, interrupt, suspend, quit, MIN and TIME; local flags
are canonical, echo, signals, TOSTOP, NOFLSH, ECHOE, ECHOK and ECHONL. Input flags
cover CR/NL translation, ignored CR and seven-bit stripping. Drain, input/output
flush, TCSANOW/TCSADRAIN/TCSAFLUSH and tcgetsid are exposed by Silt.

Output processing, serial baud/modem/parity controls, software flow control,
packet mode, Linux-specific terminal ioctls and PTY persistence across ttyd death
are not claimed. Unsupported termios flag sets return ENOTSUP. Service replacement
is fail-closed for PTYs; the existing supervised UART recovery gate remains in the
full matrix. Queues remain bounded at 256 input/512 output bytes, eight pairs and
255 editable bytes for the extended personality. The legacy edit bound stays 128.

## Acceptance and negative evidence

`apps/check-sessions.c`, linked into Silt `check-signals`, exercises session transitions, parent restrictions,
exec inheritance, orphan transitions, the full report queue, PTY ownership and
metadata, descriptor exhaustion, CLOEXEC, dup/fork/exec lifetime, stopped hangup,
leader exit, reopening, reacquisition, pool exhaustion and recovery. Its terminal
mode assertions also compile unchanged against Linux libc; the host transport
waits for Linux's deferred input transfer before testing flush. Real Dash runs on
a native Silt PTY and completes input, stop, jobs, fg, interrupt and exit.

The fixture exposed two independent Silt defects: environment pointers into the
DONTFORK exec handoff page (Dash PATH traversal fault at `padvance_magic`, FAR
`0x07d8159d`), and feature-macro-dependent O_CLOEXEC/O_DIRECTORY constants. Owned
inheritable environment storage and ABI-consistent pinned-header constants fix
those defects. Original failed logs remain under Silt `build/d4-pty-dash3.*` and
`build/d4-pty-lifecycle.*`; corrected focused runs are not pooled with failures.

Kernel host tests exercise transactional membership refusals, orphan graph
transitions, immutable retired wait identity and signal dispatch. The independent
GIC race and its negative control are recorded in `d4-gic-distributor.md`.
Final matrix artifacts, commands, hashes and results are retained in
`build-meson/d4-full-closure-20260913-v4/`; the accepted counts and identities are below.

The first full matrix used a standalone seventeenth executable and encountered
fsd's pre-existing sixteen-binding limit at the later check-signals launch. The
corrected fixture is a mode of check-signals, as in the prior ASID fixture design.
The rejected run remains in `build-meson/d4-full-closure-20260913/`; it is excluded
from the corrected matrix. Filesystem capacity and eviction policy were unchanged.

A preliminary corrected matrix passed kernel 1/4/8/8 and Silt 1/4/8, then was
deliberately stopped for two foreground-selection review corrections: reject an
empty retired group and map cross-session refusal to EPERM. Native acceptance
now checks both without changing the current foreground owner. The direct
retained-group negative control uses the previous kernel with the new fixture.

PTY slave open modes are attenuated in the provider method mask as well as the
libc descriptor. Native acceptance bypasses libc with direct READ/WRITE service
calls and requires ACCESS_DENIED through a write-only/read-only capability. The
pre-attenuation kernel is retained as a negative control. The v3 preliminary
sequence passed kernel 1/4/8/8 and Silt 1/4 before deliberate interruption for
this capability correction; only v4 is the final acceptance sequence.

## Accepted matrix, 2026-09-13

All 18 final runs passed on unchanged artifacts. Each full Silt run uses
fresh private media, 32 terminal cycles, 160 prompt interrupts and four induced
ttyd/sessiond crashes. Four consecutive full SMP-8 runs pass. The six independent
admission boots each recover all 26 selected handoff/resume refusals, including
already-resumed pipeline prefixes: 156 refusals and 72 prefix observations total.
The focused session/PTY SMP-8 gate also passes all ten aggregate assertions.

| Run | CPUs | Passed | Seconds |
|---|---:|---:|---:|
| neva-host | host | 37/37 | 0.47 |
| silt-host | host | 9/9 | 0.64 |
| kernel-1-smp1 | 1 | 94/94 | 3.08 |
| kernel-2-smp4 | 4 | 97/97 | 4.12 |
| kernel-3-smp8 | 8 | 101/101 | 9.07 |
| kernel-4-smp8 | 8 | 101/101 | 8.83 |
| rootfs-1-smp1 | 1 | 455/455 | 110.02 |
| rootfs-2-smp4 | 4 | 455/455 | 120.13 |
| rootfs-3-smp8 | 8 | 455/455 | 290.14 |
| rootfs-4-smp8 | 8 | 455/455 | 299.04 |
| rootfs-5-smp8 | 8 | 455/455 | 278.83 |
| rootfs-6-smp8 | 8 | 455/455 | 288.51 |
| admission-1-smp1 | 1 | 142/142 | 15.57 |
| admission-2-smp4 | 4 | 142/142 | 14.10 |
| admission-3-smp8 | 8 | 142/142 | 33.90 |
| admission-4-smp8 | 8 | 142/142 | 36.60 |
| admission-5-smp8 | 8 | 142/142 | 32.00 |
| admission-6-smp8 | 8 | 142/142 | 31.46 |

| Artifact | SHA-256 |
|---|---|
| neva.elf | `da7289a75da5eb1366c8279d97ccb9ae9266298b4161a9abd4fb3ab2aa59785f` |
| ttyd.elf | `9e08dd55cc977b516cb4e8041c0ebe2536cd566fd40e1b3719d0f519929a5053` |
| silt-rootfs.img | `58a7eeac9926e647e37f0ebda4c6d415814e800b6a3ea19f7074aa1da58595a5` |
| dash.elf | `d1a197c7af54b48a8dff775bfc2a4de3190b577767ee7a2eb01db7d984d0a1cf` |
| check-signals.elf | `dc1cf3a72a50b9e8a4b8a06328af63fcb2849c4b778f1ba580ccf772c700f307` |

[d4-closure-evidence.json](d4-closure-evidence.json) preserves the commands,
per-run counts, exit codes, durations, tool versions, artifact identities and
39 changed source hashes. The local v4 directory retains the full UART/GDB logs,
matching per-run kernel/ttyd symbols, source copies, native test output and
negative controls. Artifact hashes are checked before and after every run; the
final verifier also checks current source bytes, per-run symbols, injection
markers and resumed-prefix counts. No artifact or source drift was found.
Earlier failed or deliberately interrupted sequences (v1/v2/v3), and negative
controls, are excluded from this acceptance. This is QEMU runtime acceptance,
with the documented terminal subset; physical hardware is not qualified.

Reproduce from the matching Neva/Silt sources with both normal Meson builds and
host suites, then run Neva `tools/test_runner.py build-meson --skip-build` with
`--smp=1`, `4`, `8`, `8`. Run Silt `tools/test_rootfs.py` with
`--neva-source ../neva-microkernel --neva-build ../neva-microkernel/build-meson
--rootfs build/silt-rootfs.img --restart-tests --terminal-cycles 32
--prompt-interrupts 160` on `--smp 1`, `4`, `8`, `8`, `8`, `8`. Run
`tools/test_pipeline_admission.py` with the same Neva/rootfs paths and CPU
sequence, plus a distinct `--output` directory per run. Exact argv and working
directories are recorded in the JSON; v4 also retains `run-matrix.py` and
`finalize_evidence.py`.
