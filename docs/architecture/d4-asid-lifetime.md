# D4: address-space ASID lifetime

## Problem and correction, 2026-09-13

The earlier allocator reused eight-bit tags after one global TLB invalidation.
A remote CPU could keep its old TTBR0 installed and refill under its old tag
after that invalidation; later allocation could give the same tag to a different
address space. The global software generation also caused invalidation to skip
an old-generation space that could still be installed remotely. This was the
separate source finding in [the SMP investigation](d4-smp-investigation.md), not
fault-time attribution of the historical pager or pipe failures.

The replacement in `core/asid.c` gives each user address space one tag for its
entire lifetime. Tags 1 through 255 are unique across all allocated spaces,
including unpublished fork/exec candidates; tag zero belongs only to the kernel.
Allocation searches a bounded owner table and returns LIMIT_REACHED when full.
`mmu_create_address_space` then frees its provisional PGD and VM state and returns
NULL through its existing allocation-failure interface. The 48-thread kernel
limit makes a bounded tag pool appropriate, but the pool does not assume that
every allocated address space already owns a thread slot.

There is no software generation rollover and no increase in ASID width. A
long-lived process retains its tag across arbitrarily many other process
lifetimes. The owner table and eight active-CPU records use static kernel state;
they do not allocate memory in the context-switch path.

## Protocol and owners

One IRQ-safe ASID lock serializes allocation, ownership checks, TTBR0 writes,
per-CPU active-space publication, invalidation and tag retirement. Architecture
callbacks only execute TTBR/TLBI instructions and barriers; they never enter
the VM, scheduler, capability subsystem or allocator while this lock is held.

1. **Creation:** the unpublished address space acquires a PGD and a unique tag.
   PGD or tag exhaustion unwinds the provisional state. Failed image loads and
   fork preparation use the ordinary address-space destruction path.
2. **Activation:** `mmu_activate_address_space` supplies the local CPU ID and
   validates exact owner identity. Under the ASID lock it completes TTBR0/ISB
   installation, publishes that CPU's active space, then unlocks. Scheduler
   switching and `process_handle_exec_commit` use this same path. An invalid
   activation is a kernel invariant failure, not a fallback to a reused tag.
3. **Invalidation:** page and whole-space invalidation identify the retained
   owner directly. There is no generation-based skip for a long-lived space.
   Page changes use `VAE1IS`; whole-space changes use `ASIDE1IS`, with
   `DSB ISHST`, TLBI, `DSB ISH`, and `ISB` ordering.
4. **Retirement:** callers first exclude future scheduler/exec activation and
   close/drain VM lifetime pins. Retirement returns BUSY while any CPU still
   has the space installed, preserving its tag and tables. Once detached,
   `ASIDE1IS` completes under the ASID lock before the owner slot is freed and
   the address-space tag cleared. Page tables and data frames can then be freed.

The architectural basis for ASID-qualified invalidation is the
[Arm Architecture Reference Manual, use of ASIDs and VMIDs](https://developer.arm.com/documentation/ddi0487/mc/-Part-D-The-AArch64-System-Level-Architecture/-Chapter-D8-The-AArch64-Virtual-Memory-System-Architecture/-D8-16-Translation-Lookaside-Buffers/-D8-16-3-Use-of-ASIDs-and-VMIDs-to-reduce-TLB-maintenance-requirements?lang=en),
with the shareable maintenance/barrier sequence described in Arm's
[Memory management guide](https://developer.arm.com/-/media/Arm%20Developer%20Community/PDF/Learn%20the%20Architecture/LearnTheArchitecture-MemoryManagement-101811_0100_00_en.pdf).

The scheduler already excludes current and retired stack owners before reaping.
Exec masks local IRQs across address-space-pointer publication and activation,
then destroys the old space. VM lifetime locks are released before the ASID lock
is acquired; VM mapping paths can take VM then ASID locks, and there is no reverse
edge. Destruction callers still own the responsibility to exclude future
activation; the active-CPU check is an additional guard, not general shared-mm
thread support. CPU hotplug is outside the current fixed-topology contract.

## Regression coverage

The native `asid-lifetime` test links the production ownership module and
spinlock implementation against a TLB model that retains translations across
TTBR writes. It checks all 255 tags, exhaustion without stealing an active tag,
two CPUs retaining one owner, release rejection until both detach, 768 tag reuse
cycles beside a remotely active owner, remote refill, page/whole-space
invalidation of that owner, forged/retired identities and invalid CPU IDs. Eight
host threads additionally execute 1024 allocation/activation/retirement cycles
each. This validates the software protocol, not execution of ARM instructions.

A negative control that removes retirement shootdown fails the regression. With
the earlier direct invalidation-call assertion bypassed in a temporary test copy,
the model itself detects a cached translation for the wrong PGD. The unchanged
production test and module pass. Temporary sources, binaries and failure logs
are retained under ignored `build-meson/d4-asid-negative/`.

Silt's `check-pager-smp asid` mode uses normal capability-backed fork/wait/Event operations.
It keeps five processes checking distinct private values at the same virtual
address while the parent creates 272 transient children, each also checking its
private value. The owners span a complete scan of the eight-bit tag namespace.
It needs no ambient System handle. The D4 rootfs runner executes the fixture and
checks both its PASS marker and exit status. The legacy Neva ASID app is excluded
from the default post-cutover suite and is not counted as new runtime evidence.

The first fixture revision requested six watchers, leaving no slot for its
transient child under the session's eight-process quota (nsh + fixture + six
watchers). It returned code 18 at fork, and the harness timed out waiting for
PASS after the shell had returned. The UART log and snapshot in
`build-meson/d4-asid-v1/rootfs-1-smp1.*` retain that failed attempt. The corrected
five-watcher fixture fits the existing quota; no process limit or timeout was
raised. This was a fixture capacity error, not an observed ASID alias.

The five-watcher standalone image passed its ASID checks, then caused the later
`check-signals` launch to fail. `fsd` retains at most 16 distinct VMO bindings;
adding a seventeenth executable crossed that existing bound. A control using
the pre-ASID-change baseline kernel launched 16 distinct images, rejected the
seventeenth (`check-cleanup` in the reordered probe), and still launched an
already-bound image. Logs are
`build-meson/d4-asid-v2/binding-limit-baseline-2.{log,uart.log}`. The initial probe
used an absent `pwd` executable and is excluded from this conclusion.

The final fixture is a mode of the existing `check-pager-smp` image, retaining
the complete ASID workload without adding a persistent filesystem binding. No
filesystem capacity or eviction policy was changed. The original full-suite
failure is retained in `d4-asid-v2/rootfs-1-smp1.*`; it is not counted as a pass.
The 16-binding filesystem limit remains a separate resource boundary.

## Verification results

Cross-build and all **35/35 Neva native tests** pass, including `asid-lifetime`.
All **4/4 Silt host/reference checks** pass. The unchanged candidate kernel
passed both QEMU matrices before the final fixture revision:

| Suite | 1 CPU | 4 CPUs | 8 CPUs |
|---|---:|---:|---:|
| Normal kernel | 94/94 | 97/97 | 101/101 |
| VM allocation failure | 89/89 | 92/92 | 96/96 |

The final rootfs matrix passed **271/271 on 1/4/8/8/8/8 CPUs**, including four
consecutive eight-CPU runs. Each run completed 32 terminal cycles and four
injected service crashes: **192 cycles and 24 crashes** in total.

| Run | Passed | Failed | Seconds |
|---|---:|---:|---:|
| rootfs-1-smp1 | 271 | 0 | 62.23 |
| rootfs-2-smp4 | 271 | 0 | 83.35 |
| rootfs-3-smp8 | 271 | 0 | 210.72 |
| rootfs-4-smp8 | 271 | 0 | 210.49 |
| rootfs-5-smp8 | 271 | 0 | 187.14 |
| rootfs-6-smp8 | 271 | 0 | 177.02 |

Frozen inputs, hashes, exact executed commands, return codes, durations, UART
logs and matching per-run debugger symbols are retained in
`build-meson/d4-asid-v3/` (`sha256.json`, `results.json`, `verified-results.md`,
`rootfs-*.log`, `rootfs-*.uart.log`, and `rootfs-*.gdb*.elf`). Every frozen input
and debugger image was rehashed after the matrix. Current build outputs match
the tested kernel and rootfs byte-for-byte. Normal and allocation-failure logs
are in `build-meson/d4-asid-v1/{kernel,vm}-{1,4,8}.log`; that directory also retains
the failed first fixture attempt described above. Host logs are copied to
`d4-asid-v3/neva-host.log` and `d4-asid-v3/silt-host.log`.

| Artifact | SHA-256 |
|---|---|
| Neva kernel | `558041de8305ccb37d2890d845a4d2e529400458661430c39610ade319a6dd6e` |
| VM allocation-failure kernel | `69b1c849ddd4c371fceef3b652d7ea6b6f7bd4d48b8434577b04f5c1d422e8e1` |
| Silt rootfs | `7c272db0aaae4d9107428e332892e0ddd9034bbebcf4da7af367fc5722a4551a` |

This candidate follows approved baseline commits Neva `5d3434f` and Silt
`43fe873`. The implementation addresses the audited ASID ownership defect.
Runtime qualification remains QEMU-only; physical ARM validation and broader
D4 job/trap conformance remain separate obligations. This does not attribute
every historical intermittent failure to ASID reuse. D4 remains open; the next
item is broader upstream-compatible job/trap conformance.
