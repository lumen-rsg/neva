# D4 independent SMP retest, 2026-09-13

The existing D4 artifacts passed an independent normal-kernel matrix on 1/4/8
CPUs and a Silt rootfs matrix on **1/4/8/8/8/8 CPUs**. Every rootfs run passed
**269/269 checks**, including four consecutive eight-CPU runs. No intermittent
failure was reproduced in this retest. This is bounded QEMU evidence, not D4
completion or physical ARM SMP qualification.

## Scope and artifact identity

The worktree already contained the pager contention retry change in
`core/vm_fault.c`, alongside the earlier D4 signal, pipe, process-exit and terminal
changes. This retest changed no kernel, service, libc, application or rootfs
behavior and made no commits. Existing worktree changes were preserved.

Neva's build dry run reported no pending work. Silt's dry run reported a pending
`check-pager-smp` fixture rebuild. The tests deliberately froze the **existing
built rootfs**, rather than claiming to validate every current Silt source edit.
Kernel, filesystem inputs, test tools and debugger symbols were copied before
testing; all frozen input hashes were rechecked after completion.

| Frozen artifact | SHA-256 |
|---|---|
| `neva.elf` | `5366722f146459fe1fef39f322a1821df5b7a52f8b705a03bcc9c9648e4a2a00` |
| `silt-rootfs.img` | `a2a45debe55986b46a11b3d4ab46e5b8f240d33009d0309fef22a5574b852a24` |

The host was Linux/aarch64 with QEMU 10.2.2 (`qemu-10.2.2-1.fc44`). Guests used
`virt,gic-version=3`, Cortex-A72 and the existing generated-DTB helper. Each boot
used fresh private filesystem copies. Runs were serial, after the pre-existing
matrix finished, with unchanged test deadlines.

## Independent results

| Gate | CPUs | Result |
|---|---|---|
| Neva native host tests, existing build | Host | 34 passed, 0 failed |
| Silt host/reference checks, existing build | Host | 4 passed, 0 failed |
| Normal kernel regression | 1 / 4 / 8 | 94 / 97 / 101 passed, 0 failed |
| Silt rootfs acceptance | 1 / 4 / 8 / 8 / 8 / 8 | 269 passed, 0 failed on every run |

Every rootfs run included concurrent cold executable-page faults, interrupted
operation cleanup, forced-death pipe lifetime, typed signal/wait status,
interactive job control, 32 background/foreground terminal cycles, four deliberate
ttyd/sessiond crashes, recovery with active jobs, and final session teardown.
Across the six runs this totals **192 terminal cycles and 24 service crashes**.

Command-timeout snapshots were enabled with matching frozen kernel and ttyd
symbols; none was needed. Restart fixtures separately used the existing QEMU GDB
helper to fault idle service EL0 return PCs. These deliberate crashes are expected
fixture behavior, not unexpected SMP failures.

A pre-existing six-run rootfs matrix also finished with 269/269 on every run
while this retest waited. Its logs are retained as supplemental evidence and are
not pooled into the independent results above. Earlier allocation-failure logs
were retained but that matrix was not rerun in this retest.

## Interpretation and remaining scope

The retained fault-time evidence in [the SMP investigation](d4-smp-investigation.md)
shows a matching pager request in PREPARING state while another CPU allocates its
FrameGrant, and `NEVA_STATUS_BUSY` reaching the trap's fatal-fault path. The
pre-existing retry change revalidates the mapping and yields on that contention,
and on completion racing waiter attachment. The clean retest is consistent with
that correction. It does not retrospectively establish the pager status of the
original `check-pipes` fork-epilogue abort or explain every historical failure.

The stale-MMIO `blockd` fault during deliberate active-I/O reset also occurs in
successful boots; it is not independently a failing SMP result. See the
[process-exit diagnosis](d4-process-exit-deadlock.md) for the separately identified
and corrected lock inversion.

The ASID rollover concern documented in the SMP investigation remains present
in `core/mmu.c` and was not repaired here. These QEMU passes do not resolve that
source finding or establish physical-hardware correctness. Broader D4/POSIX
acceptance remains open.

## Retained evidence and reproduction

Ignored evidence is under `build-meson/d4-smp-retest-20260913/`:

- `results.json` contains exact executed commands, exit codes and durations;
  `verified-results.md` contains summaries checked against those exit codes.
- `kernel-*.log`, `rootfs-*.log` and `rootfs-*.uart.log` retain independent output.
- `sha256.json`, `environment.json`, frozen artifacts, per-run debugger symbols,
  tool copies, tracked source diffs and worktree inventories record the inputs.
- `neva-host.log` and `silt-host.log` retain this retest's host results.
- `prior-evidence/` contains clearly separate pre-existing diagnostics and logs.

To repeat one frozen-artifact run from the Neva checkout, use a new log prefix
for each repetition:

```sh
smp_snapshot=build-meson/d4-smp-retest-20260913
python3 -u "$smp_snapshot/silt-tools/test_rootfs.py" \
  --neva-source "$smp_snapshot" --neva-build "$smp_snapshot" \
  --rootfs "$smp_snapshot/silt-rootfs.img" --smp 8 \
  --terminal-cycles 32 --restart-tests \
  --uart-log "$smp_snapshot/recheck-1.uart.log" \
  --gdb-log "$smp_snapshot/recheck-1.gdb.log"
```

The snapshot's `tools` symlink selects the frozen Neva runner and QEMU helpers.
Stop on a failing run and retain its evidence before attempting another run.
