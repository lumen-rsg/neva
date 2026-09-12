# D4 SMP investigation

## Scope and evidence boundary, 2026-09-13

This is a diagnostic investigation, not an implementation or SMP acceptance
closure. No kernel, service, libc, app or rootfs behavior was changed. Existing
worktree changes were preserved. The starting failure and exact artifact hashes
are recorded in `d4-terminal-observer-wakeup.md`.

The failed fourth consecutive eight-CPU run reported an instruction abort at
`0x1502c`, the `check-pipes` fork epilogue, followed by fixture code 10. That
code identifies the first buffered-writer/SIGKILL case but loses its subfailure
and child wait status. The later GDB snapshot is not a snapshot of the faulting
child: it was taken after that child had been reaped. It cannot establish the
fault-time PTE, pager status, or hardware ASID.

## Finding 1: transient pager contention reaches fatal fault handling

This is now a source- and runtime-proven integration gap. It reproduces the same
class of valid executable-page fault as the retained failure, but it is not yet
fault-time attribution of that exact `check-pipes` execution.

1. `core/pager_request.c:201` reserves a request by object/generation/page key.
   A creator publishes PREPARING before allocating its grant, outside the pager
   and object locks. Another CPU finding that request returns BUSY at line 252.
   TERMINATING or a retained TERMINAL request also takes that branch; only
   ACTIVE joins the existing request.
2. `core/vm_fault.c:381` passes any non-OK `pager_request_begin` status out of
   `vm_fault_admit_pager` unchanged. A valid executable VMO page can therefore
   return BUSY purely because another CPU is preparing or supplying it.
3. `core/trap.c:2314` retries WOULD_BLOCK, not BUSY. The latter sets SIGBUS and
   falls through to `vm_fault_resolve`. That resolver cannot satisfy a missing
   read-only executable VMO page through its anonymous/private allocation path.
   The result is a synchronous signal for an otherwise valid instruction fetch.

There is an adjacent completion-versus-attachment window: after obtaining an
ACTIVE snapshot, another CPU can complete supply before `waiter_enqueue` takes
the pager lock. `core/pager_request.c:778` then returns STALE because the request
is no longer ACTIVE, and admission again returns that status to the trap. This
must be distinguished from genuinely stale/revoked mappings; globally treating
all STALE or BUSY statuses as retry would conceal real errors.

The existing deterministic native regression at
`tests/host/frame_grant_test.c:663` pauses the creator in frame allocation and
requires a competing begin to return BUSY without a second allocation. That test
passed again during this investigation. It verifies the lower-layer contract,
not the VM/trap caller's handling of that transient outcome. Thus a passing
component test and a failing SMP application are compatible observations.

A diagnostic-only `d4-cold` image forks six children, holds them behind Events,
then releases them onto the same untouched RX page. It does not alter the kernel
or normal Silt rootfs. Results against the exact normal Neva ELF:

- One CPU: 8/8 fixture runs passed.
- Eight CPUs without GDB: the first run failed; three children died with SIGBUS.
  Two faults were at the intended cold page `0x11000`; the later `0x1398c` fault
  was in process-exit cleanup after one child had already been killed.
- Eight CPUs with a trap breakpoint: the first run failed; at the valid
  `0x11000` execute fault, GDB captured `pager_status=NEVA_STATUS_BUSY`.
- Eight CPUs with a breakpoint at `pager_request.c:252`: GDB captured a matching
  page request in PREPARING state with no grant, while another CPU's stack was
  in `frame_grant_create` for that request. This is the exact lower-layer
  contention that the trap path incorrectly promotes to SIGBUS.

The no-debugger failure rules out the breakpoint itself as a necessary trigger.
The fault-time generation was 1 (`next_asid=44`), so ASID rollover did not cause
this focused reproduction. Evidence is retained under ignored build artifacts:
`build-meson/d4-smp-cold{1,8}.*`,
`build-meson/d4-smp-cold8-{untraced,request}.*`, and the diagnostic helper/source
in `build-meson/`. These files are not product sources or acceptance fixtures.

Diagnostic artifact SHA-256 identities:

| Artifact | SHA-256 |
|---|---|
| unchanged Neva ELF | `958fb269b392747c6f352513db8a86dccc050bd8f9786acbe79fb9c2d4dd46c8` |
| diagnostic `d4-cold` ELF | `6366474b13b47fe2c2d6b68cd93285cb51291390b84071abb545ea6ab29d2163` |
| diagnostic rootfs | `104257a47a31f3f82f4c5015eb540454d940bbcf790f41595230a1beb12f1ddb` |

## Finding 2: ASID rollover does not account for remote active tags

This is an independent source-level SMP safety concern. It is not established
as the cause of the recorded `check-pipes` abort.

`core/mmu.c:68` allocates eight-bit ASIDs. At exhaustion it broadcasts one full
TLB invalidation, increments the software generation, and immediately starts
reusing tags from 1. There is no per-CPU active/reserved-tag record or rollover
acknowledgment. `mmu_activate_address_space` updates only the calling CPU's
TTBR0; the scheduler lock serializes switches but does not stop other CPUs from
executing or refilling translations under their old tags.

A permitted interleaving is: CPU A keeps using old tag X; CPU B rolls the epoch
and flushes; A refills under X after the flush; X is later assigned to another
address space. The initial flush does not invalidate those later refills.
Additionally, `mmu_tlb_invalidate_page` and whole-address-space invalidation skip
old-generation spaces, although one may still be active remotely. Tag allocation
and installation are also separated by releasing `g_asid_lock`; exec activation
does not take the scheduler lock, so switch serialization alone is insufficient.

The installed emulator reports QEMU 10.2.2. Its upstream ARM TTBR write handler
flushes the local software TLB when the ASID field changes. Therefore many
hardware-ASID lifetime errors may be masked by emulator behavior; passing the
existing 272-fork ASID/migration test does not prove the rollover protocol on
physical ARM hardware. This is an inference from the
[QEMU 10.2.2 source](https://github.com/qemu/qemu/blob/v10.2.2/target/arm/helper.c#L2614-L2624),
not a hardware experiment or an audit of Fedora's downstream patches.

## Diagnostic runs

Runtime probes use the unchanged normal ELF and Silt image, hardware debugger
breakpoints and read-only inspection. No guest function calls, register edits,
forced allocation failures, or guest-state repair were used. Breakpoints perturb
scheduling; these runs are diagnostics, not release qualification.

The ignored helper `build-meson/d4_smp_probe.py` retains per-run UART and GDB logs.
Its corrected form waits for B3_INITD_READY and then obtains a fresh prompt before
launching a fixture. Initial probes 1-3 did not wait for completed boot self-tests;
their 64 pipe passes and boot-overlap timeouts are excluded from acceptance and
fault attribution. In particular, the expected blockd stale-MMIO reset fault is
not a newly diagnosed SMP failure.

After completed boot self-tests and prompt resynchronization, two unchanged-image
controls each ran `check-pipes` 64 times successfully on eight CPUs. One included
the preceding cleanup and synchronous-fault fixtures. These controls show that
the original pipe test is not deterministically broken; they do not negate the
focused cold-page failure or make the retained full matrix clean.

## Recommended remediation order (not implemented)

1. Promote the focused reproducer into a deterministic regression crossing pager
   admission and trap outcome:
   simultaneous cold RX faults, PREPARING contention, completion before waiter
   attachment, successful revalidation/retry, and genuinely revoked mappings.
   Preserve quota and teardown behavior; no retries while holding a pager/VM lock.
2. Repair transient pager outcomes at their owning boundary with explicit state
   revalidation and bounded lifetime ownership. Retain a fault-time status/PTE
   trace until the original fork-epilogue failure is conclusively attributed.
3. Repair ASID lifetime with a documented active/reserved-tag rollover protocol
   (or a simpler proven allocation strategy), including activation, retirement,
   remote invalidation and exec. Increasing the ASID width only postpones reuse.
4. Run normal, VM-failure and rootfs matrices on 1/4/8 CPUs with consecutive
   eight-CPU passes. ASID hardware claims require an appropriate physical or
   hardware-virtualized test, beyond QEMU TCG's software-TLB behavior.

Do not attribute all historical SMP/provider/terminal failures to one mechanism.
The pager bug is confirmed; the retained `check-pipes` abort remains strongly
consistent with it but lacks its own fault-time pager status. The ASID issue is
independent and remains a source-audit finding. D4 remains open. No fixes or
commits were made in this investigation.

## Subsequent remediation and independent retest, 2026-09-13

The subsequent `vm_fault.c` change revalidates the exact mapping after BUSY at
request creation or STALE at waiter attachment and yields for retry while that
mapping remains current. The address-space/backing pins cover revalidation;
VM/pager locks are released before scheduling. Silt's `check-pager-smp` exercises
six children released onto the same cold executable page.

The [independent retest](d4-smp-retest-2026-09-13.md) passed normal kernel gates at
1/4/8 CPUs and 269 rootfs checks at 1/4/8/8/8/8 CPUs, with exact artifact hashes
and logs. This adds repeated runtime evidence for the retry change, but not
deterministic coverage of every admission interleaving or fault-time attribution
of the historical fork-epilogue abort. The investigation above records the
earlier diagnostic state. Next is ASID lifetime safety; D4 remains open.


## ASID lifetime follow-up, 2026-09-13

The [ASID lifetime correction](d4-asid-lifetime.md) replaces generation rollover
with unique tags retained until every CPU detaches and broadcast invalidation
completes. Native ownership/TLB-model regression, normal and allocation-failure
1/4/8-CPU matrices, and the final rootfs 1/4/8/8/8/8 matrix pass. The rootfs runs
include 272 transient child lifetimes beside long-lived private address spaces.
The linked record retains earlier fixture failures, exact artifact identities,
and the QEMU-only evidence boundary. Broader D4 job/trap conformance is next.
