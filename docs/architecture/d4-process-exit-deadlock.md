# D4: Process exit notification deadlock

## Diagnosis, 2026-09-12

Repeated SMP-8 boots of the D4 worktree reproduced a whole-kernel stall. A
90-second timeout retained a QEMU GDB snapshot with this exact lock cycle:

| CPU | Holds | Waiting for | Captured call chain |
| --- | --- | --- | --- |
| 7 | Scheduler lock `0x40117c98` | Process lock `0x40128698` | `scheduler_wait_child_selected` -> `child_selected_locked` -> `service_process_wait_matches` |
| 0 | Process lock `0x40128698` | Scheduler lock `0x40117c98` | `scheduler_reap_deferred` -> `service_process_resources_released` -> `event_signal` -> `scheduler_event_signal` |

The other six CPUs also waited for the scheduler lock. The Process was PID 38,
generation 29; initd (PID 10) was collecting its capability-selected child exit.
The last UART line was `initd: exit unit=tcpip.service`, after the filesystem
restart gates had passed. Another pre-fix boot stalled earlier, after starting
authd; that run did not retain a usable GDB snapshot.

The offending notification under the Process lock also exists in committed
Neva `ce1ea4e`; this is a pre-existing lock-order defect exposed while testing
D4, not evidence that the new signal ABI introduced it. The earlier isolated
baseline passes did not exclude this race.

The `blockd` fault at FAR `0x0400fe50`, ELR `0x13b1c` in the pre-fix binary is
separate: the active-I/O test retires the scratch-device generation while the
old driver sleeps. Its next MMIO queue-notify write is rejected by the stale
generation check. Successful boots contain the same fault and proceed through
`B4_RESET_RESTART` and `B3_INITD_READY`. No DMA use-after-free or media corruption
is established by that fault. Historical filesystem parse failures remain
unattributed; this fix does not claim to explain them.

## Correction and regression

`process_notify_exit` detaches and clears the private waiter list under the
Process lock, then releases that lock before signaling either the state Event
or any private exit Event. The reaper retains the Process, and therefore its
state Event, throughout notification. Detached private Events retain their
existing waiter ownership until notification and release complete.

The native `process-exit-notification` test compiles the actual helper and
capability wait matcher, with unrelated runtime sections discarded at link
time. Its Event stub models the scheduler-side Process lookup and rejects a
held Process lock. It checks empty and maximum-capacity waiter lists, drained
slots, and notification/reference-release counts. Restoring the old ordering
caused the lock assertion to fail (exit 134, core dumps disabled); restoring
the correction passed. This is a deterministic lock-order regression, not a
substitute for the runtime matrix.

## Verification

- Neva cross-build and all 33 native host tests pass.
- Silt's three host checks pass.
- Silt rootfs matrix **1/4/8/8/8/8 vCPUs**: all six runs pass **82/82** checks,
  including boot-time provider restarts, interactive job control and teardown.
- Neva QEMU **1/4/8 vCPUs**: **94/97/101** checks pass respectively, including
  service restarts and session teardown.

Locally retained, ignored evidence:

- Neva `build-meson/d4-reaper-pre-fix.gdb` and `.log`: failing snapshot and UART.
- Neva `build-meson/d4-reaper-kernel-matrix.log`: kernel regression matrix.
- Silt `build/d4-reaper-rootfs-matrix.log`: six complete rootfs runs.

Tested artifact SHA-256:

```text
neva.elf        48efd1ffc16684cfd2547aef1ebfe8ad8d9d970b47012b9518f5896e89e940c8
silt-rootfs.img aa615d4cabd9dad8fcb4c7d527119400e7b57f8e9e17309b40dc780918cdd7a4
```

This closes the identified reaper lock inversion, not D4 as a whole. Active-job
terminal/service restart, uncatchable-death pipe cleanup, and the remaining
signal/job conformance scope still require implementation and acceptance.
