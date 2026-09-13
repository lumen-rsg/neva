# D5 kernel and service support

D5 keeps interpreter selection in Silt EL0. Neva's structured exec argument vector
now permits empty NUL-terminated entries, retaining its existing count and byte
limits and atomic image/CLOEXEC commit. Script paths are never interpreted by EL1.

Initd creates a bounded `boot.ready` event and passes read authority through
sessiond to the initial shell. Only initd can signal it, after all deliberate
boot-time device/provider/terminal restart tests complete. The initial shell
consumes the event, closes its handle, then reads `/boot/session` through its
namespace. The policy must be a single bounded line in a root-owned file without
group/world write bits. It starts a foreground child and retains nsh for recovery.
An absent policy retains the standard Neva boot experience. This is a one-shot
initial-session rendezvous; existing sessiond recovery retains that shell.

Installed nsh skips assertions that require the original BootBundle executable
and initial leader identity. Essential namespace/group/terminal initialization
still runs. The sealed initd-death image now offers a console-only nsh mode with
help/about/status/echo, without assuming that any EL0 service survived.

The NevFS formatter accepts declared executable staged paths and explicit hard
links. Silt installs sh and dash as one inode. Fsd preserves directory-entry
names but canonicalizes file capabilities, enumeration identities and pager
bindings by the on-disk inode, avoiding another finite provider ELF binding.
While checking exact image length, D5 also removed an older mismatched slice assignment that shrank the root directory block and image by four bytes.
The formatter asserts exact declared media size; Silt's image test checks that
size, executable bytes, links, modes and deterministic reconstruction.

## VM prerequisite

The [COW copyout correction](d5-cow-copyout.md) fixes transient shared-frame
claim contention uncovered during D5 boot verification.

Silt's `docs/architecture/d5-release-profile.md` and associated acceptance record
freeze the release contract and exact-artifact gates. The existing D4 session/PTY
scope remains required; QEMU results do not qualify physical hardware.

## Acceptance

D5 closed on 2026-09-13 after 33 passing gates and 35 fresh QEMU boots on frozen
sources/artifacts. Neva host tests passed 38/38; canonical kernel and VM rollback
passed on 1/4/8 CPUs, with an extra canonical SMP-8 run. Interactive initd-death
rescue passed on 1/4/8/8. Silt retained all expanded D4 gates, including four
consecutive 455-check SMP-8 rootfs runs and all 156 injected admission refusals.

The sibling [D5 acceptance record](../../../silt-os/docs/architecture/d5-release-acceptance.md)
and [durable evidence JSON](../../../silt-os/docs/architecture/d5-release-evidence.json)
record the complete counts, exact artifact/source hashes, commands and limits.
