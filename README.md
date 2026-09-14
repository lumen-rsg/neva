# Neva

![Neva — capability-oriented microkernel](docs/assets/readme/neva-hero.png)

<p align="center">
  <a href="#architecture">Architecture</a> &nbsp;&middot;&nbsp;
  <a href="#design">Design</a> &nbsp;&middot;&nbsp;
  <a href="#quick-start">Quick start</a> &nbsp;&middot;&nbsp;
  <a href="#test">Test</a> &nbsp;&middot;&nbsp;
  <a href="#development">Development</a>
</p>

Neva is a capability-oriented microkernel for AArch64, written in freestanding
C23 and ARM64 assembly. It targets QEMU's `virt` machine and keeps policy-bearing
components such as service discovery, filesystems, networking, authentication,
session management, and graphics in isolated EL0 services.

Userspace interacts with the kernel through opaque capability handles, typed
objects, and SVC-based RPC. The EL1 kernel provides the mechanisms needed for
isolation: address spaces, scheduling, IPC, capability enforcement, memory
ownership, interrupt routing, and bounded hardware delegation.

![Neva design pillars](docs/assets/readme/neva-pillars.png)

> [!IMPORTANT]
> EL1 contains isolation mechanisms, not system policy. Filesystems, device
> protocols, networking, authentication, sessions, and graphics execute in
> capability-scoped EL0 services.

## Architecture

```mermaid
flowchart TB
    apps("Applications<br/>shell · utilities · tests")
    services("EL0 system services<br/>initd · named · blockd · fsd · vfsd<br/>netd · tcpipd · authd · sessiond · compositord")
    kernel("EL1 kernel mechanisms<br/>scheduler · VM · capability tables · IPC<br/>process lifecycle · signals · IRQ/MMIO/DMA delegation")
    platform("ARM64 platform<br/>GICv3 · generic timer · PSCI · PL011 · VirtIO MMIO")

    apps -->|"typed handles"| services
    services -->|"SVC · RPC · endpoints · shared memory"| kernel
    kernel -->|"interrupts · delegated resources"| platform

    classDef app fill:#F5C4D8,stroke:#A86643,color:#29263B,stroke-width:2px
    classDef service fill:#B9DFFF,stroke:#477DA6,color:#29263B,stroke-width:2px
    classDef mechanism fill:#C9BCFF,stroke:#7563B6,color:#29263B,stroke-width:2px
    classDef hardware fill:#BDEBD8,stroke:#3C8065,color:#29263B,stroke-width:2px
    class apps app
    class services service
    class kernel mechanism
    class platform hardware
```

The kernel starts a verified `initd` image from an immutable BootBundle. `initd`
then creates capability-scoped service domains, injects only their declared
authority, and supervises the EL0 service graph. Applications reach services and
kernel objects through typed capabilities rather than ambient global access.

The protection boundary is defined in
[`docs/architecture/kernel-model.md`](docs/architecture/kernel-model.md).

## Design

| Principle | Implementation |
| --- | --- |
| Capability security | Process-local, generation-tagged handles with method rights, attenuation, transfer, close, and revocation |
| Typed objects | Every kernel object derives from `NevaObject` and dispatches through a typed vtable |
| Memory isolation | Independent TTBR0 address spaces, W^X mappings, guarded stacks, demand allocation, and copy-on-write fork |
| Transactional lifecycle | Process construction, exec, IPC delivery, and teardown either publish completely or roll back |
| Service isolation | Discovery, storage, networking, authentication, sessions, and graphics run as supervised EL0 services |
| Hardware delegation | EL1 validates bounded IRQ, MMIO, DMA, reset, and framebuffer capabilities for device services |
| Verification | Native contract tests, sanitizer-backed fuzzing, reproducible builds, fault injection, corrupt-media boots, and SMP QEMU runs |

## Repository layout

| Path | Contents |
| --- | --- |
| `ports/` | Pure interfaces and public kernel contracts |
| `core/` | Architecture-independent kernel mechanisms |
| `adapters/` | ARM64 and QEMU hardware adapters |
| `boot/` | Reset, exception-vector, and context-switch assembly |
| `apps/` | Freestanding EL0 applications, services, tests, and libraries |
| `services/initd/` | Capability-native service manager and unit compiler |
| `tests/` | Native tests and sanitizer-backed fuzz harnesses |
| `tools/` | Build setup, image generation, QEMU runners, and verification tools |
| `docs/architecture/` | Architecture decisions and versioned contracts |

## Quick start

### Requirements

| Tool | Purpose |
| --- | --- |
| Python 3 | Build setup, image generation, and test orchestration |
| Meson 1.3+ and Ninja | Cross-build configuration and compilation |
| Arm GNU bare-metal toolchain | `aarch64-none-elf-gcc` and companion tools |
| QEMU | `qemu-system-aarch64` for runtime and integration targets |

Configure the cross build, compile the default artifacts, and start the standard
four-vCPU serial environment:

```sh
python3 tools/setup_meson.py build-meson
meson compile -C build-meson
meson compile -C build-meson run
```

The build produces `build-meson/neva.elf`, EL0 applications, the compiled service
manifest and BootBundle, and the filesystem images used by QEMU.

Use `make menuconfig` (or `python3 tools/menuconfig.py`) to select the platform and
boot profile. QEMU virt remains the default full-kernel target. The
[Orange Pi 5 Ultra / RK3588 target](docs/boards/orangepi-5-ultra.md) builds a
U-Boot-loadable diagnostic Image with eight-core SMP, MMU/GIC support, verified
ASID/TLB transitions, and a production page allocator tested across the board’s
usable 16 GiB RAM. Its explicit [`silt-ram` profile](docs/architecture/rk3588-silt-ram.md)
boots a volatile Silt/Dash session over UART with eight CPUs and EL0 NevFS services.
The [`silt-sd` profile](docs/architecture/rk3588-silt-sd.md) adds automatic SD boot
through SPI U-Boot, an EL0 SDHC PIO driver, and a persistent NevFS state file verified
across reset. `tools/mksilt_sd.py` assembles the FAT/NevFS card image from a Silt rootfs.

### Run targets

| Target | Purpose |
| --- | --- |
| `run` | Four-vCPU serial-only QEMU session |
| `run-smp1` | Single-vCPU serial-only QEMU session |
| `run-gui` | Four-vCPU QEMU session with VirtIO graphics and input |
| `debug` | Verbose kernel logging with QEMU debug options |

Run a target with `meson compile -C build-meson <target>`. Runtime targets are
registered only when `qemu-system-aarch64` is available during configuration.

<details>
<summary><strong>Toolchain and log-level configuration</strong></summary>

The setup helper locates the cross compiler from `CROSS_COMPILE`,
`ARM_GNU_ROOT`, `PATH`, or a user-local Arm GNU toolchain installation.

Meson arguments follow `--`. For example, this creates a separate build with
debug-level kernel logging:

```sh
python3 tools/setup_meson.py build-debug -- -Dkernel_log_level=0
```

Log levels range from `0` for debug output to `3` for errors only.

</details>

## Test

Run all native host tests:

```sh
meson test -C build-meson --print-errorlogs
```

### QEMU regression

| Target | Coverage |
| --- | --- |
| `qemu-test` | Full regression suite with the default CPU count |
| `qemu-test-smp4` | Full four-vCPU regression suite |
| `qemu-test-smp8` | Full eight-vCPU regression suite |
| `vm-failure-test` | Allocation-failure matrix on one vCPU |
| `vm-failure-test-smp4` | Allocation-failure matrix on four vCPUs |
| `vm-failure-test-smp8` | Allocation-failure matrix on eight vCPUs |

### Focused verification

| Target | Coverage |
| --- | --- |
| `host-fuzz-test` | Sanitizer-backed parser and protocol fuzz smoke tests |
| `reproducible-build-test` | Artifact reproducibility comparison |
| `fault-access-test` | Recoverable EL1 userspace-access faults |
| `panic-test` | Structured panic-record path |
| `fs-corruption-test` | Fail-closed corrupt filesystem images |

Run any target with:

```sh
meson compile -C build-meson <target>
```

## Development

Neva is compiled with `-Wall -Wextra -Wpedantic -Werror`. Kernel and userspace
code must remain freestanding and preserve the capability and EL1/EL0 boundaries
described by the architecture contracts. Kernel C remains restricted to general
registers. EL0 applications may use Armv8-A floating-point and Advanced SIMD;
Neva eagerly preserves Q0-Q31, FPSR, and FPCR across scheduling and signals,
inherits that state across `fork`, and starts replacement images with clean state.

See [`AGENTS.md`](AGENTS.md) for the project conventions, object implementation
pattern, memory rules, syscall ABI, and build-system guidance.

### Regenerating README artwork

The README images are deterministic, repository-owned assets rendered with
Python and Pillow. They use the Comfortaa typeface when it is installed and fall
back to DejaVu Sans on other systems.

```sh
python3 tools/generate_readme_assets.py
```

The generator writes the flat-color PNGs to `docs/assets/readme/`. It does not
use gradients or remote assets.

Silt SD images also include native file utilities and an ANSI vi-like editor,
backed by a [bounded persistent writable tree](docs/architecture/silt-writable-tree.md).
The [board evidence](docs/boards/evidence/2026-09-14-rk3588-silt-fileutils/verification.json)
covers directory/file operations, editor saves, and persistence across reset.
