# Neva Kernel Model

Status: accepted 2026-08-09

## Decision

Neva targets a capability-oriented microkernel. The target EL1 trust boundary is
limited to mechanisms that establish isolation and safely multiplex hardware:

- boot, exception entry, and architecture-specific context management;
- address spaces, physical memory ownership, and mapping enforcement;
- scheduling, thread lifecycle, and minimal time primitives;
- IPC, notifications, shared-memory grants, and capability transfer;
- capability validation, revocation, and authority enforcement;
- IRQ routing and narrowly scoped DMA/MMIO delegation;
- fault containment, panic capture, and the minimal early-boot console.

Drivers, filesystems, service discovery, networking, graphics, authentication
policy, and process-management policy belong in isolated EL0 services. A service
does not become an EL1 mechanism merely because it is performance-sensitive.

## Current classification

Until those services have moved out of EL1, Neva must be described as a
**modular, capability-oriented kernel transitioning toward a microkernel**. Its
`NevaObject` interfaces and capability checks provide useful internal modularity,
but code sharing the EL1 address space is in the same fault domain.

This distinction is intentional:

- **Current implementation:** modular capability-oriented kernel.
- **Architectural target:** capability-oriented microkernel.
- **Migration strategy:** preserve service contracts while moving one bounded
  service at a time across the EL1/EL0 boundary.

“Microkernel” describes the enforced protection boundary, not the directory
layout or the use of vtables. Moving code between folders without moving it to an
isolated address space does not satisfy the target model.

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

## Transitional boundary ledger

| Functionality | Present location | Target owner | Required kernel mechanism |
| --- | --- | --- | --- |
| Fixed `named` bootstrap | EL1 exact-name mapping; policy and inventory are absent | supervised EL0 `named` | stable ports and capability transfer |
| VirtIO block | EL1 | EL0 block service | IRQ, MMIO, and bounded DMA capabilities |
| FAT32, ext4, NevFS | EL1 | EL0 filesystem services | block endpoint and shared-memory/page grants |
| Mount VFS, devfs, procfs | EL1 | EL0 VFS/policy services | service and process-information capabilities |
| VirtIO input and GPU | EL0 `compositord`; legacy EL1 sources build-disabled | EL0 `compositord` | IRQ, MMIO, DMA, and framebuffer-memory capabilities |
| VirtIO network device | EL0 `netd`; legacy EL1 source build-disabled | EL0 `netd` feeding `tcpipd` | IRQ, MMIO, DMA, and packet rings |
| Authentication policy | EL0 `authd`; EL1 enforcement | EL0 `authd` | PID-bound, one-shot credentials |
| User session policy | supervised EL0 `sessiond` | EL0 per-session manager | derived user factory, typed process/domain events |
| Network stack | `tcpipd` at EL0 | EL0 `tcpipd` | endpoint IPC and shared packet buffers |
| Compositor | EL0 | EL0 | input, framebuffer, and shared-surface capabilities |

The nameserver, block/filesystem boundary, device migrations, and user-session
policy are complete through Item B B8. B9 removes the transitional EL1
implementations and compatibility surfaces.
Each move requires restart and peer-death handling, bounded bootstrap authority,
and behavior-level regression coverage before the former implementation is
deleted.

## Performance policy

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
