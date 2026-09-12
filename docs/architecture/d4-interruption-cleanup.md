# D4: interrupted-operation handle cleanup

Implemented 2026-09-12 in Silt libc using existing Neva syscalls. Stress testing
also exposed a Neva signal-registration bug for nonresident executable pages,
fixed below, plus premature IPC wakeup on caught signals. Acceptance covers
bounded temporary-handle cleanup for pipe and
terminal operations, not all libc async-signal safety or D4 conformance.

## Problem and ownership contract

The old pipe and terminal paths acquired temporary readiness Events or process
group handles, then closed them after a wait or service call. A handler longjmp
bypassed the close. Registering the handle after acquisition alone is not
sufficient: delivery can happen on the syscall return before ownership reaches
the cleanup record.

Silt now has a strictly nested stack of local `SiltCleanup` records, each owning
one temporary capability. Begin blocks maskable signals before publishing the
empty record. Acquisition and adoption happen while blocked; adoption also marks
the new handle CLOEXEC. Only then is the previous mask restored. A pending
handler therefore sees either no acquired resource or an owned resource that
longjmp can release. Normal completion blocks signals, unlinks the top record,
closes its handle, and restores the prior mask. Invalid stack/adoption order
fails closed with exit 127.

`setjmp` snapshots the cleanup head. `longjmp` validates that checkpoint is still
reachable and releases only newer records, before discarding their stack frames
and invoking Neva's existing signal-unwind syscall. A jump inside a handler
preserves the interrupted operation's older record. A jump out of the handler
unwinds it too. Ordinary longjmp does not restore a setjmp-time signal mask;
Neva's existing handler unwind restores the interrupted mask when appropriate.
Application-owned descriptors and capabilities are not on this stack.

The stack is process-local because Silt currently has one EL0 thread per process.
Fork copies an independent chain and capability table. Successful exec discards
the chain and closes guarded handles through CLOEXEC; failed exec leaves the
chain intact. This does not qualify interruption of arbitrary fork/exec internals.

Signal masking is limited to ownership changes, including catalog/group or
Event acquisition replies. It is not held over pipe/Event waits or terminal
data and foreground-control operations. TOSTOP/SIGTTOU policy still sees the
caller's original mask. This is cleanup, not transaction rollback: bytes or
terminal changes already committed before a signal are not undone.

## Implemented surface

| Surface | Guarded ownership |
| --- | --- |
| Pipe read/write readiness | one-shot change Event through retry/wait/close |
| Terminal readiness | duplicated ttyd state Event |
| Terminal read/write/tcsetattr | freshly acquired caller group |
| tcsetpgrp | selected group and attenuated foreground-transfer duplicate |
| getpgid/getpgrp/killpg | temporary group used for query or signal |

Silt's foreground helper mirrors libneva's existing attenuated UART/sessiond
and privileged private-PTY routing, with cleanup ownership added. The Silt job
launcher also uses it. Non-Silt raw libneva callers do not acquire automatic
cleanup by using this helper's older counterpart.

Relevant sibling files: `libc/cleanup.c`, `libc/cleanup.h`, `libc/setjmp.S`,
`libc/terminal.c`, `libc/descriptors.c`, and `libc/process.c`.

## ABI and portability boundary

Silt now owns `include/posix/setjmp.h`. The A64 jmp_buf stays 176 bytes: existing
callee-saved registers and SIMD fields keep their offsets, and the final word
at offset 168 stores the cleanup checkpoint. Older Silt setjmp implementations
did not initialize that word. Rebuild/relink all static Silt images together;
do not mix old and new setjmp implementations within one executable. The final
matrix uses a clean Silt rebuild. This is not sigsetjmp/siglongjmp support.

These guarantees apply to the named Silt paths. They do not make arbitrary
application code, malloc/stdio, or every libc construction path reentrant.
The [POSIX signal-safety boundary](https://pubs.opengroup.org/onlinepubs/9799919799/xrat/V4_xsh_chap01.html)
still matters when a handler abandons an unsafe function. The fixture deliberately
uses internal ownership introspection to target the Silt contract; it is not a
portable application example or an upstream conformance test.

## Regression coverage

The expanded executable exposed a demand-paging bug: signal registration checked
for an executable resident PTE, rejecting a valid handler whose RX image page had
not faulted in. Registration now queries current VMA execute permission under the
VM lock and an address-space lifetime pin. This does not eagerly page in code,
grant new execute rights, or change the signal ABI. Native coverage checks RX
bounds, unmapped addresses, NX with an RX maximum, and dying address spaces.
The guest registers and invokes a handler isolated on a previously untouched
complete RX page.

The returning-handler TTY stress then exposed a separate scheduler bug. Caught
signals cancelled IPC waits without cancelling the owning transaction or setting
a reply. The caller could resume with input x0 (a capability) as its return value;
a later reply could overwrite another frame. The strict harness reproduced a
spurious byte 5 with no subsequent command injection. Caught signals now remain
pending during IPC call/receive/async waits until their owner completes them.
Event/child/signal waits still return EINTR. Default-fatal thread-directed
signals retain the wake/termination path, and SIGKILL retains forced teardown.
This deliberately does not claim cancellable IPC or bounded signal latency for
an infinite IPC wait whose peer never replies.

A deterministic guest regression receives an admitted call, signals its blocked
caller, delays the reply, then verifies the exact reply and one handler delivery.
It repeats 16 times; a default-fatal case withholds the reply and verifies
signalled death instead. The service-backed TTY stress exercises caught delivery.

`check-cleanup` performs exact handle-capacity checks by duplicating an existing
inspect capability until the process table is full, then closing only those
probe duplicates. It compares the available count before and after each cycle.

- 160 deterministic nested-guard cycles queue a signal between acquisition and
  adoption, then force a longjmp when delivery is re-enabled.
- Ordinary longjmp preserves the current mask; a zero-handle acquisition under
  full-table exhaustion unwinds without touching the application's handles.
- A fork child unwinds its copied guard while the parent's copy remains valid.
  Failed exec preserves a guarded handle; successful exec closes it while a
  separate non-CLOEXEC application handle remains valid.
- Empty pipe reads, full pipe writes, and foreground TTY reads each run 160
  returning-handler and 160 escaping-handler cycles. A helper retries delivery
  until the handler observes an owned temporary handle; sleeps are pacing, not
  proof of ownership. A local jump inside the returning handler must preserve
  the outer guard and active signal mask. Pipes remain usable afterward.
- Background write, tcsetattr and tcsetpgrp each run 160 caught-SIGTTOU jumps,
  preserving handle capacity and leaving the foreground owner/attributes intact.
- The UART runner drives 160 additional consecutive dash prompt interrupts and
  verifies a subsequent command, followed by the existing job/restart gates.

The tests qualify temporary-capability reclamation, not a global kernel heap
leak audit. Runtime coverage is local QEMU, not physical hardware.

## Verification

Final candidate artifact identities (SHA-256):

| Artifact | SHA-256 |
| --- | --- |
| Neva `build-meson/neva.elf` | `3663e2354b4a0b94e6ac3a51595921e9e4d690ee663d47d07c37415206a2bd3c` |
| Neva `build-meson/neva-vm-failure.elf` | `3dfd451895fd4b23d22c613fe424c62f5ee18e7350bc30143f35fefcdc89f782` |
| Silt `build/silt-rootfs.img` | `1cef34177a045cc82b21884a91c946c0eeb9a94f377345095317a1e4deb226bc` |

- Neva native host gates: **34/34**.
- Silt host/reference gates: **4/4**, including four UART framing unit cases.
- Normal Neva QEMU on 1/4/8 CPUs: **94/97/101**, all passing.
- Allocation-failure variant on 1/4/8 CPUs: **89/92/96**, all passing.
- Final Silt rootfs matrix, **1/4/8/8/8/8 CPUs: 110/110 each**, including four
  consecutive eight-CPU runs and **24 injected service crashes** across the six
  runs. Every UART log contains all six cleanup PASS markers and exit status 0.
  The kernel/rootfs bytes were unchanged across this final matrix.

This closes the bounded temporary-capability cleanup slice. It does not close
D4 or attribute the earlier wider-system diagnostics listed below.

Ignored local final logs: Neva `build-meson/d4-cleanup-release-host.log`,
`d4-cleanup-release-kernel.log`, and `d4-cleanup-release-vm.log`; Silt
`build/d4-cleanup-release-host.log` and `d4-cleanup-release-matrix.log`.
Separate raw UART logs are Silt `build/d4-cleanup-release-1.uart.log` through
`d4-cleanup-release-6.uart.log`, in the CPU order above. Both worktrees pass
`git diff --check`; no commit was made.

Reproduction from the respective repository roots:

```sh
# Neva
meson compile -C build-meson
meson compile -C build-meson neva-vm-failure.elf
meson test -C build-meson --print-errorlogs
python3 tools/test_runner.py build-meson --skip-build --smp=8
python3 tools/test_runner.py build-meson --skip-build --smp=8 \
  --kernel=neva-vm-failure.elf --vm-failure-test --only=vm_failure_injection

# Silt; repeat with --smp 1, 4, and consecutive 8-CPU runs.
meson compile -C build
meson test -C build --print-errorlogs
python3 tools/test_rootfs.py --neva-source ../neva-microkernel \
  --neva-build ../neva-microkernel/build-meson --rootfs build/silt-rootfs.img \
  --smp 8 --restart-tests --uart-log build/cleanup.uart.log
```

Earlier runs are diagnostic evidence, not acceptance: the first matrix passed
109 checks on one CPU but failed cleanup on four; a subsequent eight-CPU probe
exposed the nonresident-handler bug. A 30-second cleanup timeout also allowed
the next `status` command to enter the still-running TTY reader. The harness now
aborts on timeout and uses a larger bounded budget for this stress fixture.

The harness previously accepted expected text in a truncated command echo. The
three-stage pipeline command exceeded nsh's 128-byte input buffer. It is now
shortened, commands must leave room for newline consumption, and complete echo
is mandatory before checking results after it. Four host framing tests cover
echo-only false positives, truncation, early prompts/late service output, and
input bounds. Earlier passing matrices did not prove this pipeline case.

Wider-system diagnostics remain explicitly unresolved. A pre-final kernel
matrix hit `B4_RESET_RESTART: FAIL stage=1` on eight CPUs. A separate pre-final
rootfs diagnostic failed its cold-handler child. Subsequent gates passed, but
these observations are not attributed to or repaired by cleanup. In particular,
the blockd fault at `FAR=0x0400fe50` during active-I/O reset is expected stale-MMIO
rejection, not evidence explaining either failure: successful boots contain it
too. See `d4-process-exit-deadlock.md` for the already established distinction.

An additional one-CPU recheck of the pre-final candidate passed all cleanup markers
and the delayed IPC reply test, then timed out at interactive
`check-terminal show-erase` after the foreground setter completed. The full
command was echoed but its completion marker was absent. This is **not** a clean
full-suite result, and no cause or fix is claimed. Retained Silt logs:
`build/d4-cleanup-final-1.log` and `build/d4-cleanup-final-1.uart.log`.
This run used kernel `fdd64a3def7067539c04e5ae41b1d4e6d131d7bc40c24b470a7e8d92c7ce9014`
and rootfs `768cab6dede1f3eb1396345f1ccce039fa8bfc4ad03a142e18ac217d873baba7`,
before the explicit default-fatal IPC distinction/regression. That distinction
is not claimed as a fix for this interactive failure.

## Remaining D4 scope

Follow-up: `d4-terminal-observer-wakeup.md` records reproduction of the later
interactive timeout and a source-proven competing Event observer fix. It keeps
the missing queue-state evidence explicit rather than claiming that the exact
historical hang is conclusively explained. That follow-up also retains a new
SMP-8 `check-pipes` fork-epilogue instruction abort for diagnosis before broader
upstream-compatible job/trap cases. Orphaned-group EIO rules,
controlling-terminal acquisition and full PTY session semantics remain open,
as do broader descriptor flags/nonblocking I/O and signal interruption of
uncovered libc construction paths. Historical unattributed provider failures
remain recorded in prior evidence. D4 and full POSIX acceptance remain open;
both worktrees are uncommitted.
