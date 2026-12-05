# Neva Design Principles & Modularization Plan

> Canonical statement of Neva's engineering thesis, hexagonal boundary rules,
> and codebase modularization plan. See also [kernel-model.md](kernel-model.md)
> for the enforced microkernel trust boundary (privileged kernel core vs. isolated
> unprivileged domains; EL1/EL0 on AArch64).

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
   without pushing system policy into the privileged kernel core.
4. **Hexagonal ("Ports and Adapters") kernel**: Prove that clean Ports-and-Adapters
   separation applies directly to kernel engineering:
   - `ports/`: pure interface contracts, ABI definitions, zero implementation, zero state.
   - `core/`: **pure platformless, assembly-free kernel logic** — zero inline assembly
     (`__asm__`/`asm`) and zero architecture- or board-specific code.
   - `adapters/`: architecture backends (`adapters/arch/<arch>/`), platform/board
     backends (`adapters/platform/<board>/`), and isolated unprivileged device driver
     adapters (`adapters/drivers/<class>/<hw>/`, `adapters/drivers/devd/`) implementing
     `ports/` contracts.

---

## Hexagonal + Microkernel Device Model

Neva separates **privileged isolation mechanisms** (`core/`), **hardware-specific
driven adapters** (`adapters/drivers/`), and **hardware-agnostic OS personality**
(`silt-os`):

- **Drivers are Neva-owned driven adapters**: Hardware drivers live under
  `adapters/drivers/<class>/<hw>/` and build as small, isolated unprivileged
  driver binaries (one hardware family per binary, e.g., `drv-virtio-net`,
  `drv-virtio-blk`, `drv-ram-blk`) implementing a logical class port
  (`ports/logical_device.h`, `ports/net_service_abi.h`,
  `ports/block_service_abi.h`).
- **`devd` hardware supervision**: Neva's isolated platform supervisor `devd`
  (`adapters/drivers/devd/`) is the sole consumer of the kernel's raw hardware
  catalog (`bootstrap.devices`). It matches hardware IDs, spawns each driver in its
  own isolated domain with only its scoped hardware/image capability, and publishes
  only logical `NevaDevice` capabilities via the `DeviceManager` (`devmgr`) port
  (`bootstrap.devmgr`).
- **Hardware-agnostic Silt OS**: Silt services (`initd`, `tcpipd`, `fsd`, `vfsd`,
  etc.) consume only logical `NevaDevice` capabilities and never interact with raw
  buses, MMIO, IRQs, DMA, or hardware-specific drivers.

---

## Non-Negotiable Automated Hard Rules

1. **Hard Rule #1 (`hexagonal-core-boundary`)**: Neva `core/` must remain 100%
   platformless, assembly-free C.
2. **Hard Rule #2 (`silt-no-app-asm`)**: Zero inline or standalone assembly in Silt
   `apps/`, `services/`, and `tests/apps/`.
3. **Hard Rule #3 (`silt-no-hw-in-silt`)**: Zero hardware drivers or raw
   hardware-delegation ABI (`device_abi.h`, `bootstrap.devices`, MMIO/IRQ/DMA RPCs)
   in Silt `apps/`, `services/`, and `tests/apps/`.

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
  - `adapters/drivers/` — isolated unprivileged driven hardware adapters (`common/`, `devd/`, `net/`, `block/`)
  - `apps/<service>/` — per-service modules (`fsd/`, `tcpipd/`, `ttyd/`, `vfsd/`, `sessiond/`, `compositord/`, `libneva/`)

---

## Refactor Sequence

Every refactor slice is verified against the full host and QEMU regression suites
before committing:

1. **Silt `libc/fd/` split** *(done)*: break `silt-os/libc/descriptors.c` into cohesive `fd_*` modules.
2. **Neva `core/service/` + `core/proc/`** *(done)*: split `core/service_runtime.c`.
3. **Neva `core/trap/`** *(done)*: split `core/trap.c` into small per-domain syscall handlers.
4. **Neva `core/sched/` + `core/device/`** *(done)*: split `core/scheduler.c` and `core/device_resource.c`.
5. **Neva `core/` assembly & platform extraction** *(done)*: move all inline assembly and
   architecture/board-specific code out of `core/` behind clean `ports/` contracts into
   `adapters/arch/<arch>/` and `adapters/platform/`, leaving `core/` 100% platformless C.
6. **Unprivileged service modularization** *(done)*: split monolithic services into
   bounded-context modules and enforce Hard Rule #2 (`silt-no-app-asm`).
7. **Hexagonal Device Refactor (Slices D1–D5)** *(done)*: move hardware drivers out of
   Silt into Neva `adapters/drivers/` supervised by `devd`, expose only logical
   `NevaDevice` capabilities via `bootstrap.devmgr`, and enforce Hard Rule #3 (`silt-no-hw-in-silt`).
