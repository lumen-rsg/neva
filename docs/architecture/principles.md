# Neva Design Principles & Modularization Plan

> Canonical statement of Neva's engineering thesis, hexagonal boundary rules,
> and codebase modularization plan. See also [kernel-model.md](kernel-model.md)
> for the enforced EL1/EL0 microkernel trust boundary.

---

## Core Thesis

Neva is built around four deliberate goals:

1. **Extremely small and portable**: Keep the kernel core minimal so Neva can target
   both 64-bit systems (QEMU virt, RK3588) and future high-performance microcontrollers
   (STM32 / ESP32-class targets) by swapping architecture and platform adapters while
   keeping optional MMU/VM profiles clean.
2. **Academic microkernel**: Rigorously follow classical microkernel principles rather
   than drifting into monolithic shortcuts, demonstrating that capability-based IPC is
   manageable, observable, and measurable rather than a fatal bottleneck.
3. **Linux software source compatibility**: Support real upstream Linux/POSIX software
   (dash, coreutils, LibreSSL, OpenSSH, dynamic linking, Wayland) via Silt userspace
   without pushing system policy into EL1.
4. **Hexagonal ("Ports and Adapters") kernel**: Prove that clean Ports-and-Adapters
   separation applies directly to kernel engineering:
   - `ports/`: pure interface contracts, ABI definitions, zero implementation, zero state.
   - `core/`: **pure platformless, assembly-free kernel logic** — zero inline assembly
     (`__asm__`/`asm`) and zero architecture- or board-specific code.
   - `adapters/`: architecture backends (`adapters/arch/<arch>/`) and platform/hardware
     backends (`adapters/platform/<board>/`, device drivers) implementing `ports/` contracts.

---

## Modularization Rules

- **Single-responsibility files**: target ~200–450 lines per `.c` file; a file should
  contain only what its name states.
- **Focused, debuggable functions**: keep functions short with shallow nesting; a function
  should do only what its name and signature propose.
- **Bounded-context directories**:
  - `core/boot/` — platformless kernel initialization and panic coordination
  - `core/trap/` — syscall dispatch and per-domain syscall handlers
  - `core/sched/` — scheduler, threads, wait/sleep, signals, IPC rendezvous
  - `core/service/` — service domains, ports, bindings, remote objects, invocations
  - `core/proc/` — process objects, process factories, job control, process groups
  - `core/cap/` — handle tables, `NevaObject` lifecycle, credentials, events, byte streams
  - `core/vm/` — PMM, virtual memory maps, faults, VMO/pager, writeback, frame grants, SHM, ELF
  - `core/device/` — device catalog, device objects, IRQ/MMIO/DMA capability wrappers
  - `core/crypto/` — CSPRNG
  - `adapters/arch/<arch>/` — all CPU, MMU leaf, cache, barrier, spinlock-arch, and timer/trapglue
  - `apps/<service>/` — per-service modules (`fsd/`, `tcpipd/`, `ttyd/`, `vfsd/`, `sessiond/`, `blockd/`, `compositord/`, `libneva/`)

---

## Refactor Sequence

Every refactor slice is strictly **behavior-preserving** and verified against the full
host and QEMU regression suites before committing:

1. **Silt `libc/fd/` split**: break `silt-os/libc/descriptors.c` into cohesive `fd_*` modules.
2. **Neva `core/service/` + `core/proc/`**: split `core/service_runtime.c`.
3. **Neva `core/trap/`**: split `core/trap.c` into small per-domain syscall handlers.
4. **Neva `core/sched/` + `core/device/`**: split `core/scheduler.c` and `core/device_resource.c`.
5. **Neva `core/` assembly & platform extraction**: move all inline assembly and
   ARM64/board-specific code out of `core/` behind clean `ports/` contracts into
   `adapters/arch/arm64/` and `adapters/platform/`, leaving `core/` 100% platformless C.
6. **EL0 service modularization**: split `apps/fsd.c`, `apps/tcpipd.c`, `apps/ttyd.c`,
   `apps/libneva.{h,c}`, and remaining >1k-line EL0 daemons into per-service folders.
