# D4: active-job foreground recovery

## Scope and authority

This slice preserves the live UART foreground ProcessGroup across **separate**
ttyd and sessiond crashes. It does not add a kernel terminal-policy object or a
privileged service-restart operation for ordinary applications.

- Sessiond retains the successfully selected foreground capability separately
  from the initial nsh session-leader group. UART clients use session catalog
  method 25 for handoff; they cannot invoke ttyd's direct handoff method.
- Ttyd death completes the old binding's peer Event. Sessiond uses its retained
  foreground capability to restore the replacement UART, then obtains a fresh
  peer Event. An exited/stale owner is not replaced with an unrelated group;
  the loop can serve the waiting shell's next valid handoff instead.
- Sessiond death leaves ttyd and its selected group intact. The replacement
  reads generation-stamped foreground metadata, matches a live member from its
  complete JobControl enumeration, and recovers authority through its retained
  JobControl administration capability. Numeric group/PID values alone cannot
  mint authority. The initial leader is recovered separately for session exit
  tracking, not used to overwrite the live foreground job.
- Normal clients receive no new JobControl administration. Missing signal
  rights, stale generations, malformed handoffs, and direct UART bypass are
  rejected. Existing private PTY control is unchanged.

Recovery does not allocate a new child ServiceDomain for an already-live
session. The enumeration is bounded by the existing 40-member contract and
closes all snapshot handles after successful reconstruction.

## Deliberate limits

The surviving peer carries ownership; simultaneous loss of both services is
not a durable checkpoint protocol. If sessiond cannot identify a live owner,
it fails closed rather than guessing. This is not general terminal-state
persistence: ttyd restarts reset termios, editing state, queues, and private
PTYs. Input received while the replacement UART has no owner is discarded;
reads/writes wait until ownership is restored. Applications must not assume
exactly-once I/O or lossless input across a service crash.

This test slice targets a blocked foreground read and a busy foreground job,
not every in-flight service call or a crash during the handoff transaction.
Hard-kill pipe endpoint reclamation remains the next independent D4 item.

## Runtime gate

From the sibling Silt checkout:

```sh
python3 tools/test_rootfs.py \
  --neva-source ../neva-microkernel \
  --neva-build ../neva-microkernel/build-meson \
  --rootfs build/silt-rootfs.img --smp 8 --restart-tests \
  --uart-log build/d4-active-job.uart.log
```

The opt-in gate requires local GDB. QEMU exposes a loopback-only debug endpoint.
`tools/qemu_service_fault.py` locates an exact bound service interface, waits
until that service is blocked in a finite Event wait with no CPU retaining its
exception stack, and changes only its saved **EL0** return PC to zero. Its
ordinary wake causes an instruction fault; kernel teardown and initd's normal
restart policy do all cleanup/replacement. The helper never calls kernel
functions, edits locks, or manually simulates a service restart.

The additional checks create two stopped background jobs and a foreground
reader, producing five live session members (more than the old snapshot
capacity). They crash ttyd then sessiond, complete the same foreground read,
check that both background jobs stayed stopped, and resume those jobs. A busy
foreground job then survives sessiond followed by ttyd replacement; Ctrl-C
must terminate that job and return to the same live dash shell. Session
teardown must still pass.

## Evidence, 2026-09-12

The full SMP matrix is recorded in Silt's ignored
`build/d4-service-restart-matrix.log`, with complete UART logs alongside it.

- Silt **1/4/8/8/8/8 vCPUs**: **87/87** checks in each run, four consecutive
  SMP-8 passes, and 24 injected service crashes in total.
- Neva **1/4/8 vCPUs**: **94/97/101** checks pass respectively; log retained in
  `build-meson/d4-active-job-kernel-matrix.log`.
- Neva's 33 host tests and Silt's three host checks pass; Python syntax and
  both worktrees' `git diff --check` pass.

During bring-up, restricting direct UART control exposed an obsolete nsh
self-test expectation: it expected a stale-generation result from a method
that the new client remote correctly denies before dispatch. The test now
checks direct-call denial and sends missing-rights/stale-generation probes
through the session-manager handoff interface; no negative case was removed.

This completes the bounded active-job ownership item, not all D4 acceptance.
The earlier filesystem-provider parse failures remain unattributed, and the
deliberate limits above remain separate work.

Test artifact SHA-256:

```text
neva.elf        1b37d5c762e05ad9905d4d7435fcd22aa99921cfda5cac439bb0e7e5c4d275cc
silt-rootfs.img 6f3202708cf4003f788b73ae8f7c91f5b3cbcd434983cef1e5a8bcffa2f71edc
```
