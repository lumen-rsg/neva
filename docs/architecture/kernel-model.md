# Neva Kernel Model

Status: accepted 2026-08-09

## Decision

Neva targets a capability-oriented microkernel. The microkernel isolation boundary
is architecture-neutral (privileged kernel core vs. isolated unprivileged domains;
mapped to EL1/EL0 on AArch64). The privileged kernel trust boundary is
limited to mechanisms that establish isolation and safely multiplex hardware:

- boot, exception entry, and architecture-specific context management;
- address spaces, physical memory ownership, and mapping enforcement;
- scheduling, thread lifecycle, and minimal time primitives;
- IPC (including bounded anonymous byte streams), notifications, shared-memory
  grants, and capability transfer;
- capability validation, revocation, and authority enforcement;
- IRQ routing and narrowly scoped DMA/MMIO delegation;
- fault containment, panic capture, and the minimal early-boot console.

Drivers, filesystems, service discovery, networking, graphics, authentication
policy, and process-management policy belong in isolated EL0 services. A service
does not become an EL1 mechanism merely because it is performance-sensitive.

## Current classification

Item B closed on 2026-08-14 after the production link and runtime paths stopped
including the policy-bearing services listed below. Neva is therefore a
**capability-oriented microkernel** under the accepted boundary in this document.
Its remaining EL1 components are isolation mechanisms or the explicit bounded
exceptions recorded below; source files retained for host compatibility tests are
not linked into a shipped kernel.

This distinction is intentional:

- **Current implementation:** capability-oriented microkernel.
- **Architectural target:** capability-oriented microkernel.
- **Migration strategy:** preserve service contracts while moving one bounded
  service at a time across the EL1/EL0 boundary.

“Microkernel” describes the enforced protection boundary, not the directory
layout or the use of vtables. Moving code between folders without moving it to an
isolated address space does not satisfy the target model.

Architecture-specific context management includes eager Armv8-A FP/Advanced
SIMD switching. Each thread owns Q0-Q31, FPSR, and FPCR state; `fork` snapshots
the live parent state, caught signals restore the interrupted state at
`sigreturn`, and `exec` publishes a zeroed state with the replacement image.
Kernel C remains compiled with `-mgeneral-regs-only`, while EL0 applications may
use the hardware floating-point and vector instruction set.

The full QEMU and RK3588 kernels execute through a shared high TTBR1 root. Each process
owns its low TTBR0 hierarchy, while idle uses an empty lower root. Physical frame
ownership is separate from RAM, linked Image and MMIO pointers. See
[the high-kernel checkpoint](arm64-high-kernel.md) for protections, qualification
and [the RK3588 board binding](../boards/orangepi-5-ultra.md) for physical qualification.

## Boundary rule

New EL1 functionality must pass both tests:

1. It is required to create or enforce a protection boundary that EL0 cannot
   safely implement using delegated capabilities.
2. Its semantics are mechanism rather than system policy.

Failure of either test places the functionality in EL0. Temporary EL1 residency
during migration must be recorded below and must not silently become the public
architecture.

The minimal early-boot UART and platform discovery path may remain in EL1 so the
kernel can boot and report fatal failures. Normal runtime device service should
use delegated IRQ, MMIO, and DMA capabilities once those primitives exist.

## Enforced service-boundary ledger

| Functionality | Present location | Target owner | Required kernel mechanism |
| --- | --- | --- | --- |
| Fixed `named` bootstrap | EL1 one-slot, owner-bound catalog publication; no inventory or name policy | supervised EL0 `named` | stable ports and capability transfer |
| Device supervision & hardware matching | Neva-owned isolated `devd` (`adapters/drivers/devd/`), sole consumer of raw `bootstrap.devices` | Neva `devd` exposing logical `DeviceManager` (`bootstrap.devmgr`) to Silt `initd` | device catalog, domain creation, capability transfer |
| Block devices | Neva-owned isolated block driver adapters (`adapters/drivers/block/{virtio_blk,ram_blk,dw_sd}`) supervised by `devd`; exposed to Silt as logical `devmgr.blk*` | Neva isolated block drivers via `devd` | IRQ, MMIO, bounded DMA, and BootBundle data capabilities |
| RK3588 USB experiment | Checked DMA manager/backend and privileged inspector in optional `kernel-probe`; excluded from production Silt | EL0 USB/HID service | Owner-bound capability publication and ServiceDomain retirement binding to the [transport checkpoint](rk3588-usb-transport.md) |
| FAT32, ext4, NevFS | supervised EL0 `fsd` instances | EL0 filesystem services | logical block endpoint and shared-memory/page grants |
| Mount VFS, devfs, procfs | supervised EL0 `vfsd` | EL0 VFS/policy services | service and process-information capabilities |
| VirtIO input and GPU | EL0 `compositord`; legacy EL1 sources build-disabled | EL0 `compositord` | IRQ, MMIO, DMA, and framebuffer-memory capabilities |
| Network devices | Neva-owned isolated `adapters/drivers/net/virtio_net` supervised by `devd`; exposed to Silt as logical `devmgr.net*` feeding `tcpipd` | Neva isolated network drivers via `devd` | IRQ, MMIO, DMA, and packet rings |
| Authentication policy | EL0 `authd`; EL1 enforcement | EL0 `authd` | PID-bound, one-shot credentials |
| User session policy | supervised EL0 `sessiond` | EL0 per-session manager | derived user factory, typed process/domain events |
| TTY/PTY and terminal policy | supervised EL0 `ttyd`; compositor-backed EL0 terminal emulator | EL0 terminal services | typed remotes, Events, ProcessGroup signal authority, UART IRQ |
| Network stack | `tcpipd` at EL0 | EL0 `tcpipd` | endpoint IPC and shared packet buffers |
| Compositor | EL0 | EL0 | input, framebuffer, and shared-surface capabilities |

The nameserver, block/filesystem boundary, device migrations, user-session
policy, and transitional compatibility removal are complete through Item B B9.
Hardware drivers live in Neva's `adapters/drivers/` as isolated unprivileged
processes (neither in privileged kernel space nor in Silt OS), preserving both
true microkernel fault containment and true hexagonal hardware abstraction.
The production kernel does not link the retired nameserver, ramfs/mount VFS,
devfs/procfs, FAT32/ext4/NevFS, block, journal/format, normal VirtIO block, or
VirtIO console implementations. `SYS_SPAWN` and `SYS_SPAWN_WITH_CONSOLE` fail
with `NOT_SUPPORTED`; init and rescue are selected only from the verified
BootBundle, and all later process creation uses a ProcessFactory plus an explicit
executable capability.

The accepted narrow EL1 exceptions are the early PL011 console; the exact
owner-bound `named` bootstrap slot; typed capability, IPC, VM, IRQ, MMIO, DMA,
and device-reset enforcement; ELF/VMO image validation; and bounded system
observability required to enforce those
boundaries. Filesystem parsing, path and mount policy, service inventory, block
queue policy, device protocols, and session/authentication policy do not execute
in EL1. Item C C6 now has reply-decoupled kernel-to-pager fault delivery,
generation-qualified clean and dirty residency, bounded range writeback and
invalidation, dependency-cycle rejection, and executed-instruction demand
paging. Executable page supply completes ARM64 data-to-instruction cache
maintenance before publishing an RX leaf. The bounded EL0 filesystem page cache
uses stable filesystem/object/generation/page identity, canonical VMO reuse, and
a deterministic clean FIFO policy under a dedicated quota. Dirty or kernel-busy
entries are not discarded, and kernel/EL0 counters make hits, misses,
invalidations, and policy decisions observable. C9 maps ordinary executable
images from PagerFile VMOs; only fixed verified BootBundle files use eager
loading before supervised pager services exist.

Item C C8 adds no line discipline or foreground-job policy to EL1. The kernel
only exposes typed terminal remotes, PL011 receive Events, binding-retirement
completion, and ProcessGroup validation/signalling. `ttyd` owns canonical/raw
processing and bounded PTYs; `sessiond` and the shell own foreground policy.
The expanded supervised graph is bounded at 1024 threads, 16 KiB kernel stacks,
and 512 process-local handle slots. These are compile-time limits, not dynamically
growing tables.

User address spaces retain unique ASIDs for their entire lifetime. The bounded
255-tag pool fails allocation when exhausted; it does not reuse a live owner's
tag. Retirement requires drained VM pins, no installed CPU reference and a
completed broadcast invalidation before reuse. This isolation mechanism is
documented in [D4 ASID lifetime](d4-asid-lifetime.md).

## Performance policy

D4's anonymous byte stream protects a bounded IPC ring and separate directional
capability lifetimes. It has no pathname, descriptor, POSIX signal, or terminal
policy. See `docs/architecture/d4-byte-stream-lifetime.md` for the protection
boundary, readiness protocol, and Silt-owned semantics.

Neva will optimize communication before expanding the EL1 trust boundary.
Expected techniques include:

- a register-only fast path for short call/reply messages;
- direct handoff to an already waiting receiver;
- endpoint-local wait queues instead of global thread-table scans;
- removal of allocation and global locking from the uncontended fast path;
- persistent shared-memory rings, notifications, batching, and page grants for
  bulk block, filesystem, network, and graphics traffic;
- affinity-aware placement to avoid unnecessary cross-core handoffs.

A proposed permanent EL1 exception requires measured end-to-end evidence that a
named workload misses an agreed performance budget after the applicable IPC,
batching, and shared-memory optimizations. The exception must be narrowly scoped,
must document the added trusted code and failure blast radius, and changes the
kernel classification if it introduces service policy into EL1.

## Grounded performance model

Item B B0 establishes `test_item_b_baseline` as the reproducible pre-migration
QEMU workload and fixes the evidence contract in
`docs/architecture/item-b-filesystem-pager-abi.md`. It measures the current short
endpoint round trip and a complete 1 MiB create/write/read/unlink storage flow.
B1 adds controlled same/cross-core and contention placement; B4/B5 rerun the same
storage workload through the EL0 service path. B7 measures the EL0 network,
compositor, and input consumers; its ownership and restart boundary is frozen in
`docs/architecture/item-b-device-services.md`.

Every migration report must:

- measure short call/reply and one-way notification cost in counter ticks;
- measure same-core, cross-core, uncontended, and contended paths;
- measure buffered and shared-memory transfers at representative sizes;
- report median and tail latency plus throughput under multiple clients;
- compare complete storage, network, and compositor workloads before and after
  each service migration;
- separate QEMU-relative results from claims about physical ARM64 hardware;
- record explicit performance budgets and the evidence required for an EL1
  exception.

The initial figures are QEMU-relative and do not support physical ARM64 claims.
The performance model grounds implementation and exception decisions without
deferring the accepted microkernel boundary.

See [principles.md](principles.md) for Neva's broader engineering thesis (minimal
footprint for future MCU targets, academic microkernel discipline, Linux source
compatibility, and strict assembly-free hexagonal `core/`).
