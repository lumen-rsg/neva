# D4: terminal observer lost wakeup

## Diagnosis, 2026-09-12

The retained failure from the cleanup milestone stopped after a foreground
termios setter completed. Dash displayed a prompt and the next
`check-terminal show-erase` command was echoed, but no completion marker appeared.
Increasing the timeout or treating echo as execution would conceal the failure.

Repeating the same stop/background/foreground/attribute-query sequence reproduced
the failure on cycle **81/128**, with one QEMU CPU. The read-only snapshot retained
dash PID 237 blocked on an Event at `0x47c1aa70`, infinite deadline, x8=47,
x2=EVENT_WAIT_SIGNAL_EPOCH. It was not waiting for a child or an IPC reply; the
kernel and supervised services were still running. The recovery shell waited for
dash, and no newly launched `show-erase` child existed. Evidence: Silt
`build/d4-termios-stress1.log`, `.uart.log`, and `.gdb`.

Source inspection identified a competing consumer: sessiond's
`restore_tty_after_restart` polled a duplicate of ttyd's shared counting state
Event using an ordinary nonblocking wait. It only needed to observe sticky
service-restart completion, but every successful poll consumed a readiness token.
Between a reader's WOULD_BLOCK reply and its subsequent Event wait, the manager
could take the input notification. The reader would then wait for another change
despite already-queued input. The termios workflow exposed an input wakeup race,
not evidence that the setter committed the wrong erase character.

This is a source-proven notification theft opportunity, consistent with the
captured blocked Event wait. The first failing snapshot did not capture ttyd's
input queue, so it does **not** establish that queued input was stranded in that
particular execution. Two later negative-control runs, each with 128 cycles,
passed 742 checks on one CPU with the consuming sessiond poll restored. They
demonstrate intermittency, not a controlled failing-before/passing-after proof.
The new queue snapshot was validated on a live healthy guest, not a second hang.

## Correction and contract

`EVENT_WAIT_PEEK` is append-only flag bit 2 (value 4), valid only together with
`EVENT_WAIT_NONBLOCK`. Under the existing scheduler lock it returns readiness or
sticky completion without decrementing the counter or entering the wait queue.
READ authority is still required; this adds no authority and reserves no token.
Unknown bits or a blocking peek return INVALID_ARGUMENT. A combined signal-epoch
check still precedes readiness and can return INTERRUPTED without consumption.
Ordinary Event waits and their FIFO/token semantics remain unchanged.

sessiond now uses NONBLOCK|PEEK for its terminal lifecycle observation. It still
sees PEER_RESTARTED/PEER_CLOSED/CANCELLED and performs the same generation-bound
foreground restoration. The kernel change is a general Event observation
mechanism; terminal policy remains in EL0. No dash-specific retry or delay is
added, and no user-facing POSIX API is invented.

## Regression and diagnostic surface

- Native Event tests perform 160 observations of a single token, then require
  the consumer to receive it; empty, closed, and sticky restart completion are
  checked. The ABI test freezes flag values and the expanded mask.
- `check-terminal peek` exercises the syscall on read-only and write-only
  capabilities, repeated observation, consumption, empty state, invalid flags,
  blocking-peek rejection and a closed stale handle.
- `tools/test_rootfs.py --terminal-cycles N` repeats the original workflow with
  unchanged per-command deadlines and unique completion markers. Default N=1;
  the bounded diagnostic/stress range is 1 through 128.
- `--gdb-log` captures a read-only bounded thread/Event/ServicePort snapshot on
  timeout before teardown. It also captures ttyd queue metadata, not user payload
  contents. The no-DWARF scalar layout is compile-time checked in ttyd.
- Diagnostic runs retain exact kernel and ttyd symbol files. `--kernel` permits
  an explicit comparison artifact without replacing the current build. A debugger
  snapshot never changes guest locks, frames, PC, or queue contents.

An alternative kernel must embed the same ttyd image as the supplied Neva build;
copying symbols does not establish that correspondence automatically. Both
comparison artifacts here satisfy it: ttyd SHA-256 is
`8edb54aaa4f448ad09148ff6a20c06cd4eee5c621b68e7a85ec18d41c257878b`.

The host Event test models a serialized interleaving; it does not simulate a
whole shell or service graph. Runtime evidence is QEMU, not physical hardware.
The diagnostic helper was also checked against a separate healthy guest and
with mocked successful, partial-timeout and unavailable-debugger outcomes.

## Verification

Neva's 34 native tests and Silt's four host/reference gates pass. The normal
kernel matrix passed 94/97/101 checks on 1/4/8 CPUs; the allocation-failure variant
passed 89/92/96. Logs are Neva `build-meson/d4-termios-final-{host,kernel,vm}.log`
and Silt `build/d4-termios-host.log`.

The final rootfs matrix passed **267/267 checks on 1/4/8/8/8 CPUs**, including
32 terminal cycles per successful run and 20 injected service crashes. The
sixth run (the fourth consecutive SMP-8 attempt) **failed** before the terminal
cycle loop: `check-pipes` emitted `D4_PIPES: FAIL code=10`. Therefore the required
six-run matrix is **not clean**, and no repeated-SMP acceptance closure is claimed.
Evidence: Silt `build/d4-termios-final-matrix.log` and
`build/d4-termios-final-{1..6}.uart.log`, with a read-only snapshot in
`build/d4-termios-final-6.gdb`.

Code 10 identifies the first buffered-writer/SIGKILL case, but collapses its
internal subfailures. Immediately before it, an EL0 instruction abort reported
ESR `0x82000007`, FAR/ELR `0x1502c`. In the unchanged `check-pipes.elf`
(SHA-256 `36c3b69666838bf8081ad195b7c7b1b0c15e9f658ab1fd557356afc6431f8059`),
that address is the `fork` epilogue, mapped to `libc/process.c:237`. This differs
from the fixture's deliberate `br xzr` fault, which is not the selected case.
The shell returned to its prompt; the harness timed out waiting for the required
PASS marker, not because this execution exhibited the earlier terminal hang.
The post-failure snapshot found empty UART queues. The Event observation change
does not repair the instruction abort. Follow-up investigation in
`d4-smp-investigation.md` deterministically reproduces valid cold executable-page
faults becoming SIGBUS under SMP pager contention. That mechanism is strongly
consistent with this abort, but its fault-time pager state was not captured, so
exact attribution remains open.

SHA-256 identities:

| Artifact | SHA-256 |
|---|---|
| Neva normal ELF | `958fb269b392747c6f352513db8a86dccc050bd8f9786acbe79fb9c2d4dd46c8` |
| Neva allocation-failure ELF | `02c854e5cd140f85c8c4055496d77613014ad2e95fdf9aff37833525ce5ff1f1` |
| Silt rootfs | `a7c44ac9852136fd45eee13b9955a6f15462aa81d67f3aa4291bcb9837fd5892` |
| Consuming-manager negative-control ELF | `14b2833dfcf699894b57470991da063c2c9b2637b44a48cab7b8465fe55da83d` |

The negative control retains PEEK support and the same rootfs, but removes PEEK
from sessiond's poll. Logs: Silt `build/d4-termios-negative{1,2}.log` and their
UART logs. The original pre-fix reproduction is separately retained above.
Neither a passing negative control nor the fixed-build stress matrix proves
the absence of all interactive hangs.

Reproduce a fixed-build stress run from the Silt checkout:

```sh
python3 -u tools/test_rootfs.py --neva-source ../neva-microkernel \
  --neva-build ../neva-microkernel/build-meson --rootfs build/silt-rootfs.img \
  --smp 8 --terminal-cycles 32 --restart-tests \
  --gdb-log build/d4-termios-recheck.gdb --uart-log build/d4-termios-recheck.uart.log
```

## Remaining D4 scope

Next: diagnose the retained SMP-8 fork-epilogue instruction abort and obtain a
clean consecutive matrix before extending job/trap conformance. This is the
manager-versus-reader notification slice. It does not make a counting
Event a broadcast readiness protocol for arbitrary competing PTY clients.
Broader upstream-compatible job/trap cases, orphaned-group EIO rules, full
controlling-terminal/PTY sessions, descriptor flags/nonblocking I/O and uncovered
libc interruption paths remain open. The historical reset-stage/provider and
cold-handler diagnostic failures are not explained by this change. D4 and full
POSIX acceptance remain open; changes are uncommitted.
