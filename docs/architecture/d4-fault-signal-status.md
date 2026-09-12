# D4: synchronous fault termination status

Implemented 2026-09-12. This closes the bounded fault-reporting part of D4
job/trap conformance, not full D4 or POSIX acceptance.

## Defect and implementation

The old direct EL0 trap path killed an unhandled fault with exit code 1 and no
termination signal. Silt decoded that incorrect kernel result as WIFEXITED;
dash could not distinguish a crash from an ordinary command failure. Deferred
pager failures already used synchronous pending signals and the shared return
path.

Direct unresolved faults now mark pending and synchronous state under the
scheduler signal-state lock and use that same return path. It prioritizes the
fault over unrelated signals, applies handler masks, and records the terminating
signal before retiring the thread. Default, ignored, blocked, and nested faults
terminate instead of retrying indefinitely. An unblocked caught fault outside
an active handler enters the installed handler. EL1 panic and armed user-access
fixup paths remain separate.

The old path could also select an unrelated lower-numbered pending signal and
advance that signal's saved PC past the fault. A native regression verifies
synchronous SIGSEGV wins over pending SIGINT, leaving SIGINT pending.

`adapters/arm64_fault.h` classifies the supported A64 syndromes; existing VM and
pager recovery is still attempted before declaring an access fatal:

| Fault | Signal |
| --- | --- |
| Unresolved address, translation, access or permission failure | SIGSEGV |
| Undefined instruction (EC 0), trapped system instruction (EC 0x18) | SIGILL |
| PC/SP alignment; unaligned exclusive access | SIGBUS |
| Synchronous external abort or parity/ECC syndrome | SIGBUS |
| Existing VM allocation or pager failure | SIGBUS |

Other exception classes retain the old fail-closed SIGSEGV classification;
debug/FP traps and newer architecture extensions are not qualified here.
Signal numbers and wait layout are unchanged; SIGILL value 4 is now named in
both Neva headers. Typed waits carry termination_signal, while legacy sys_wait
returns the existing numeric 128 + signal exit code. Fault-boundary tests now
expect 139 instead of 1. Ordinary exit(139) still has no termination signal.
Silt's existing decoder needs no change; strsignal now supplies readable
SIGSEGV/SIGILL/SIGBUS diagnostics. Pipe-fault teardown now requires SIGSEGV.

## Compatibility boundary

The [POSIX wait contract](https://pubs.opengroup.org/onlinepubs/9699919799/functions/wait.html)
distinguishes normal and signal termination. Signal meanings follow the
[signal header contract](https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/signal.h.html).
The [signal rules](https://pubs.opengroup.org/onlinepubs/9699919799/functions/V2_chap02.html)
do not define portable recovery by ignoring or normally returning from a
hardware-generated SIGSEGV/SIGILL/SIGBUS handler.

Neva retains its legacy extension of advancing a caught fault's saved PC by
one A64 instruction on ordinary handler return. Existing explicit memory
probes depend on it. This is not instruction emulation or portable C recovery;
it cannot repair an invalid PC/SP. New Silt fault handlers terminate or escape
via longjmp. The escape test proves signal-frame/mask restoration and subsequent
delivery, not cleanup of resources held by interrupted libc operations.

Syndrome encodings were checked against the
[Arm ESR description](https://documentation-service.arm.com/static/5e906b3d8259fe2368e2aa8a)
and [Linux AArch64 ESR definitions](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/esr.h).
Runtime qualification is QEMU Cortex-A72, not the A57 processor described in
the first reference, and not physical hardware.

## Regression coverage

check-faults executes seven real probes: null read/write/fetch, read-only code
write, NX stack execution, undefined opcode, and unaligned exclusive load.
Each runs with six policies: default, ignored, blocked caught handler, caught
handler exit, fault inside a SIGUSR1 handler, and caught handler longjmp.
These 42 cases alternate specific-child and wait-any selectors and reject a
second reap. Four more children normally exit with 1, 139, 132 and 135 to reject
numeric-status confusion.

Eight interactive dash checks cover foreground diagnostics/status for three
signals, normal exit 139 without a crash diagnostic, background wait, both
pipeline fault positions, and EXIT-trap status. These are curated Silt checks,
not the upstream dash conformance suite. Existing pipe-death, job-control,
foreground ownership and service-crash tests still run.

Native signal-return tests cover syndrome classification, synchronous priority,
blocked/ignored/nested fatal handling, and fatal-return safe-point ordering.
PC/SP alignment and external/parity mappings have native classification checks
only; runtime SIGBUS uses a real unaligned exclusive load. Existing VM-failure
gates exercise caught allocation failures and the legacy return extension.

## Evidence

The new fixture first ran with the previous kernel SHA-256
8ff83cd4195dd2e6a8663ac07bdf412e4b562188315f70997809a3294d8f98a7.
Its first null-read case failed with kind=0 policy=0 status=256 (normal exit 1).
That diagnostic run was interrupted after reproducing the failure, not accepted
as a matrix. Logs: Silt build/d4-fault-before.log and
build/d4-fault-before.uart.log (ignored local artifacts).

Final acceptance on the frozen artifacts below:

- Silt 1/4/8/8/8/8 vCPUs: **106/106 on every run**, four consecutive SMP-8
  passes and 24 injected ttyd/sessiond crashes.
- Neva normal 1/4/8 vCPUs: **94/97/101**, all passing.
- Neva separate VM-failure kernel at 1/4/8 vCPUs: **89/92/96**, all passing.
- Neva **34/34 host tests** and Silt **3/3 host/reference checks**.
- Armed user-access fault recovery and structured EL1 panic gates: PASS.
- Both builds, Python runner syntax and git diff --check: PASS.

SHA-256 identities:

| Artifact | SHA-256 |
| --- | --- |
| Neva build-meson/neva.elf | 95d8c88883958061b1d472d61a2cfde1ab22120de9b6c291a31b8f1f368f8e23 |
| Silt build/silt-rootfs.img | b0f0f12bf25ff2cb624d705eb22e1957c78de471a2fb28f2a6971b7b2f3c6957 |
| Neva build-meson/neva-vm-failure.elf | 6e9f93ecc82f31ec2c39e5eb6558d713df861dbdd7c2afefae4b6fd2ae083116 |

Ignored local logs: Silt `build/d4-fault-matrix.log` and
`build/d4-fault-{1..6}.uart.log`; Neva
`build-meson/d4-fault-kernel-matrix.log`, `d4-fault-vm-matrix.log` and
`d4-fault-boundaries.log` in that same directory. Both build directories retain
`d4-fault-host.log`. Separate initial clean 1-vCPU runs are recorded in Silt
`build/d4-fault-bringup{,.uart}.log` and Neva
`build-meson/d4-fault-kernel-bringup.log`.

Reproduce from the respective repository roots after building both trees:

```sh
# Silt: use 1, 4, 8, 8, 8, 8 for the repeated acceptance sequence.
python3 tools/test_rootfs.py --neva-source ../neva-microkernel \
    --neva-build ../neva-microkernel/build-meson \
    --rootfs build/silt-rootfs.img --smp 1 --restart-tests

# Neva: repeat the normal suite with --smp=4 and --smp=8.
python3 tools/test_runner.py build-meson --skip-build --smp=1
meson compile -C build-meson vm-failure-test vm-failure-test-smp4 vm-failure-test-smp8
meson compile -C build-meson fault-access-test panic-test
```

## Remaining D4 scope

Next: interrupted-operation resource cleanup, especially handler longjmp
abandoning temporary handles and readiness Events. Broader upstream job/trap
cases, orphaned-group EIO policy, full controlling-terminal/PTY sessions, and
historical unattributed provider failures remain open. This work adds no core
dumps, siginfo payloads, alternate signal stack, nested delivery, or general
FP/debug-fault personality. Both worktrees are uncommitted.
