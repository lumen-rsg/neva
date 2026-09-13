# D4 device interrupt distributor race

During the expanded session/PTY work, an SMP-4 boot failed all three filesystem
provider probes. Blockd's first read on each affected device timed out with
observed IRQ sequence zero while the virtio interrupt status was one. The scratch
device self-test had succeeded. The retained Silt logs are `build/d4-pty-dash.*`;
the earlier `build/d4-orphan-native8.*` failure predates the IRQ diagnostics.

Independent block/network providers call gic_enable_spi concurrently. SPIs 59–63
share GICD_IGROUPR and GICD_ICFGR words. Unprotected read-modify-write operations
could erase another provider's configuration. IRQ COMPLETE also re-ran full
configuration and cleared pending edges. Moving software ownership without its
hardware mask operation under the IRQ lock separately allowed a stale disable
to race a replacement bind.

The adapter now serializes distributor configuration with an IRQ-safe lock.
Rearming uses a dedicated write-one-enable operation that neither reconfigures
nor clears pending edges. Device IRQ ownership and hardware enable/disable are
published under the same per-IRQ lock; event notification and final reference
release remain outside it. Lock order is Device → IRQ → distributor; no reverse
path was introduced.

The native AArch64 test runs the actual adapter against mapped distributor
registers with five synchronized pthreads for 4,000 rounds. The old adapter lost
shared-word updates in **1,006 rounds** and returned failure. The corrected
adapter lost zero updates, and its unmask operation preserved the pending-clear
and shared configuration registers. The test is skipped on non-AArch64 hosts.
Negative evidence is `/tmp/neva-d4-gic-negative.log`; the source is
`tests/host/gic_distributor_test.c`.

This establishes the source race and an A/B regression. Its signature fits the
observed missing first interrupt, but the failed guest did not capture exact
GIC register contents. It does not retroactively prove that every historical
provider failure had this cause. Thirty-two pre-fix focused SMP-8 passes were
reproduction attempts and are not final acceptance. Final clean fresh-media
matrix results are recorded with exact artifact hashes in the D4 closure record.
Failure-only block/IRQ diagnostics remain available for future attribution.

## Final regression acceptance

The combined D4 unchanged-artifact sequence passes Neva's 37 native tests, kernel
1/4/8/8-CPU suites (94/97/101/101 checks), and six full Silt rootfs boots
on 1/4/8/8/8/8 CPUs (455 checks each). Six further admission-refusal boots
pass 142 checks each on the same CPU sequence. The corrected native adapter
records zero lost updates in 4,000 rounds.
[d4-session-pty-closure.md](d4-session-pty-closure.md) and
[d4-closure-evidence.json](d4-closure-evidence.json) retain the exact results and
artifact identities. Raw A/B source and output are copied into the retained v4
evidence directory, alongside the detailed native test log. These are QEMU and
host regression results; the historical guest-register attribution boundary
above remains unchanged.
