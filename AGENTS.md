# AGENTS.md — Neva Microkernel Development Guide

> This document serves as the canonical reference for the project's architecture,
> coding conventions, and development roadmap. All contributions should follow these
> guidelines.

---

## Table of Contents

1. [Project Overview](#project-overview)
2. [Architecture](#architecture)
3. [Codestyle Map](#codestyle-map)
4. [Build System](#build-system)


---

## Project Overview

**Neva** is a hexagonal-architecture ARM64 kernel targeting a capability-oriented
microkernel model. The current implementation is a modular, capability-oriented
kernel while drivers, filesystems, and other services are migrated from EL1 to
isolated EL0 processes. The accepted boundary is documented in
`docs/architecture/kernel-model.md`, and the four-pillar design thesis and
assembly-free `core/` rule are documented in `docs/architecture/principles.md`.

Neva targets the QEMU virt machine (`0x40000000`, Cortex-A72) and is written in
freestanding C23 with ARM64 assembly for boot and trap handling.

The core design principle: **everything is a `NevaObject` with a vtable**. Userspace
interacts with kernel objects exclusively through opaque capability handles and RPC
dispatch via SVC syscalls.

---

## Architecture

### Directory Layout

```
ports/       Interface definitions (pure contracts — no implementation, no state)
adapters/    Architecture, platform, and isolated unprivileged driver adapters (adapters/drivers/)
core/        Kernel business logic (scheduler, memory, VFS, handle table, syscalls, ELF loader)
boot/        ARM64 assembly: reset vector, exception vector table, context save/restore
apps/        User-space applications (built as ELF binaries, embedded into ramfs)
```

### The Hexagonal Core

```
┌─────────────────────────────────────────────┐
│                  Shell (EL0)                 │
│   Shell ──SVC──► Syscall ──RPC──► Objects   │
└──────────────────────┬──────────────────────┘
                       │ SVC #0
┌──────────────────────▼──────────────────────┐
│                Kernel Core (EL1)             │
│                                              │
│  ┌──────────┐  ┌──────────┐  ┌───────────┐  │
│  │ Scheduler│  │ Handles  │  │ ELF Loader│  │
│  └──────────┘  └──────────┘  └───────────┘  │
│  ┌──────────┐  ┌──────────┐                 │
│  │ IPC Ring │  │Nameserver│                 │
│  └──────────┘  └──────────┘                 │
│                                              │
│  Ports (interfaces):                         │
│    object.h  console.h  vfs.h  block.h       │
│    thread.h  handle.h  mmu.h  pmm.h  elf.h   │
│    nameserver.h  irq.h  driver.h  dtb.h      │
│    gic.h  debug.h  lib.h  memory.h           │
└──────────────────────┬──────────────────────┘
                       │
┌──────────────────────▼──────────────────────┐
│             Adapters (Hardware)              │
│   arm64_pl011_uart.c    (console driver)    │
│   arm64_gicv3.c         (interrupt ctrl)    │
│   arm64_generic_timer.c (scheduler timer)   │
│   arm64_virtio_blk.c    (block device)      │
└─────────────────────────────────────────────┘
```

> **Note:** The kernel launches `devd` (receives the raw `devices` hardware catalog
> and `devmgr` activation port, with no credential authority) alongside the fixed
> `initd` image from the verified BootBundle (`initd` receives the logical `devmgr`
> remote and no raw `devices` catalog). `devd` spawns per-hardware driver adapters
> (`drv-virtio-net`, `drv-virtio-blk`, `drv-ram-blk`, etc.) in isolated domains and
> exposes only logical `NevaDevice` capabilities via `bootstrap.devmgr`. `initd`
> supervises the Silt service graph and `sessiond` launches the shell. All user
> processes run unprivileged (EL0 on AArch64) with per-process
> address spaces and W^X enforcement (`PTE_USER_RX` for code, `PTE_USER_RW` for data).
> Three automated Hard Rules govern the boundary: `hexagonal-core-boundary`
> (assembly-free, platformless `core/`), `silt-no-app-asm` (zero assembly in Silt
> apps/services/app-tests), and `silt-no-hw-in-silt` (zero hardware drivers or raw
> hardware-delegation ABI in Silt).
> Each user process has its own TTBR0 page table, 512-slot handle table, and signal state.
> Path-based kernel spawn is retired; process creation uses ProcessFactory plus
> an explicit executable capability.
> Kernel `.text` and `.rodata` are mapped read-only after boot. Stack canaries enabled
> for both kernel and user code. Process heap growth is bounded by `brk_limit`.
> The full QEMU kernel uses a shared high TTBR1 root. Process TTBR0 roots contain
> only their own mappings; idle uses an empty TTBR0. RAM, Image and MMIO pointers
> have distinct conversion contracts; physical ownership and DMA values stay physical.

### Object Model

Every kernel object follows this pattern:

1. **Inherit** `NevaObject` as the first struct member (C-style inheritance).
2. **VTable** is a `static const` struct of function pointers, shared across all instances.
3. **RPC dispatch**: `obj->vtable->rpc(obj, &msg)` is the universal method call mechanism;
   userspace dispatch first enforces the object's type-specific method rights.
4. **Reference counting**: `object_init()` starts unowned at zero; handle tables and
   durable registries acquire references, and the last release invokes `destroy`.
5. **Initialization**: RPC-visible objects use `object_init_typed()` with the
   correct family; internal untyped objects may use `object_init()`.

### Syscall ABI (ARM64)

| Register | Role |
|----------|------|
| `x8` | Syscall number |
| `x0` | Handle (arg 0) / Return value |
| `x1` | Method (arg 1) |
| `x2` | Arg 2 |
| `x3` | Arg 3 |

| Syscall | x8 | Description |
|---------|-----|-------------|
| RPC | 1 | Call a method on a handle (args: x0=handle, x1=method, x2=arg0, x3=arg1) |
| YIELD | 2 | Cooperative context switch |
| SPAWN | 3 | Retired pathname compatibility syscall; returns `NOT_SUPPORTED` |
| EXIT | 4 | Terminate current thread |
| GETPID | 5 | Return current process ID |
| WAIT | 6 | Wait for child state (blocking, deadline-aware) |
| SBRK | 7 | Expand process heap |
| IPC_CALL | 8 | Send through an endpoint capability (x0=endpoint, x1=method, x2=arg0, x3=arg1, x4=handle) |
| IPC_RECV | 9 | Receive IPC message (returns: x0=from_pid, x1-x3=msg, x4=handle) |
| IPC_REPLY | 10 | Reply to last received message (x0=retval) |
| NS_REGISTER | 11 | Bootstrap init publishes the exact `named` catalog slot |
| NS_LOOKUP | 12 | Acquire the exact `named` bootstrap catalog; all other names fail |
| SLEEP | 13 | Sleep for N milliseconds (x0=ms, blocks current thread) |
| SIGACTION | 14 | Register signal handler (x0=sig, x1=handler, returns old handler) |
| SIGRETURN | 15 | Return from signal handler (restores saved trap frame) |
| KILL | 16 | Send signal to process (x0=pid, x1=sig) |
| FORK | 17 | Fork process (copy-on-write private mappings) |
| EXEC | 18 | Replace from a PagerFile VMO; verified BootBundle File is the bootstrap exception |
| IPC_ASYNC_CALL | 19 | Non-blocking send through an endpoint capability (returns slot_id 0-3) |
| IPC_WAIT | 20 | Wait for async IPC reply (x0=slot or -1) |
| REVOKE | 21 | Revoke capability (x0=handle, x1=target_pid, 0=all) |
| HANDLE_CLOSE | 38 | Release a process-local capability (x0=handle) |
| IPC_ENDPOINT_CREATE | 39 | Create a transferable send endpoint for the calling process |
| CREDENTIAL_MINT | 40 | Mint a PID-bound credential token (requires the private auth authority) |
| CREDENTIAL_APPLY | 41 | Consume a credential token in its bound process |
| WAIT_CAPABILITY | 66 | Wait through a retained Process or ProcessGroup capability |
| EXEC_IMAGE | 67 | Replace from an executable capability with an opaque personality handoff page |
| SIGNAL_ACTION | 68 | Query/update a handler and its delivery mask |
| SIGNAL_MASK | 69 | Query/update the blocked mask and report the delivery epoch |
| SIGNAL_SUSPEND | 70 | Atomically install a temporary mask and wait for a caught signal |
| SIGNAL_UNWIND | 71 | Abandon a handler frame when libc jumps outside its stack frame |
| BYTE_STREAM_CREATE | 72 | Create anonymous reader/writer endpoints (status x0, handles x1/x2) |

### Handle Table

Handles are opaque `uint32_t` capability tokens. The kernel maps them to `NevaObject*`
via per-process tables (512 slots each) with associated capability rights. Kernel threads
use a global table (1024 slots, no rights tracking). Slot 0 is always invalid.
Userspace never sees pointers — only handle numbers.

Each object has a `NevaObjectType` tag. Each per-process handle entry stores its
`NevaObject*`, rights, and generation. Opaque
tokens encode the slot and generation so a closed or revoked token cannot alias a reused slot.
Rights: `HANDLE_RIGHT_READ`, `WRITE`, `RPC`, `TRANSFER`. RPC syscall checks `RPC` plus
the tagged object's method-specific `READ` or `WRITE` requirement before dispatching.
Handles can be attenuated via `process_handle_copy()`.

Handle tables, capability-reference lists, and object reference counts share an
IRQ-safe capability lock. Handle consumers acquire a pinned object reference for
the full operation and release it afterward; last-reference destructors always run
outside the lock.

ProcessFactory spawn publishes only the capabilities named in its validated spawn
specification; there are no implicit console, VFS, System, parent, or fixed-slot
handles. Kernel global handles are 1=early console and 2=System. Kernel launches `devd`
(raw `devices` catalog + `devmgr` activation port) and `initd` (explicit
bootstrap page with logical `devmgr` remote, no raw `devices` or VFS). The kernel retains only one
owner-bound exact `named` bootstrap slot; service inventory and discovery policy
live in supervised EL0 `named`. Filesystem access uses explicit namespace and
remote-file capabilities supplied by the manifest or session manager. Ordinary
execution obtains an executable VMO from PagerFile method 2; EL1 maps immutable
segments on demand and privately initializes writable data. PagerFile method 3
and ServicePort method 5 are reserved retired eager-snapshot slots.

IPC call syscalls accept only typed endpoint capabilities with write rights; raw
PIDs are return metadata, not ambient send authority. IPC rendezvous, reply, wait,
and peer teardown share one IRQ-safe state lock. Server death completes outstanding
sync and async calls with an error, and caller death removes any borrowed receive
window before its backing frame can be reclaimed.

Authentication is centralized in the kernel-spawned `authd`. The service reads a
mode-0600 shadow file, verifies PBKDF2-HMAC-SHA256 records with constant-time digest
comparison, and uses its non-transferable authority to mint one-shot credential
tokens bound to the requesting PID. The authority is never nameserver-published or
inherited by ordinary children. Non-root nameserver registrations are confined to
`user.<uid>.*`; signal and process-inspection policy follows process credentials.

---

## Codestyle Map

### Language & Compiler

- **Standard**: C23 (`-std=c2x`) with ARM64 assembly (GNU AS).
- **Compiler**: `aarch64-none-elf-gcc` (freestanding, no stdlib).
- **Flags**: `-Wall -Wextra -Wpedantic -Werror` — zero warnings allowed.
- **FPU**: Disabled (`-mgeneral-regs-only`). No floating-point in kernel.

### Naming Conventions

| Element | Style | Examples |
|---------|-------|---------|
| Types / Structs | PascalCase | `NevaObject`, `TrapFrame`, `Fat32BootSector` |
| Interface types | `I` prefix + PascalCase | `IConsole`, `IVfs`, `IBlockDevice`, `IFile` |
| VTable types | `*VTable` suffix | `IConsoleVTable`, `INevaObjectVTable` |
| Functions (public) | snake_case | `handle_register`, `scheduler_start`, `ramfs_init` |
| Functions (file-local) | `static` + snake_case | `static void pl011_putc(...)` |
| Macros / Constants | UPPER_SNAKE_CASE | `MAX_HANDLES`, `BLOCK_SIZE`, `UART0_BASE` |
| Global variables | `g_` prefix | `g_console`, `g_block_device` |
| Struct members | snake_case | `kernel_sp`, `ref_count`, `boot_sector` |
| Typedef enums | PascalCase + UPPER_VALUES | `BlockDeviceType { BLOCK_DEV_TYPE_RAM }` |
| Syscall wrappers (userspace) | `sys_` prefix | `sys_rpc`, `sys_yield`, `sys_spawn` |

### File Organization Rules

| Directory | Purpose | Rules |
|-----------|---------|-------|
| `ports/` | Pure interface definitions | **No implementation. No state. No `#include` of `core/` or `adapters/`.** |
| `core/` | Kernel business logic | **Platformless, assembly-free C only** (no inline assembly or board code; target state per `principles.md`). Implements `ports/` interfaces. |
| `adapters/` | Architecture, hardware & driver backends | Implements `ports/` interfaces for architectures (`arch/`), boards (`platform/`), and isolated driven hardware driver adapters + `devd` supervisor (`drivers/`). |
| `boot/` | Assembly bootstrap | `.S` files only. Must not depend on C headers. |
| `apps/` | User-space programs | No access to kernel internals. Use raw `svc` instructions. |

### Object Implementation Pattern

When creating a new kernel object, follow this template:

```c
// 1. Define the extended struct (inherits NevaObject)
typedef struct {
    IMyInterface interface;  // or NevaObject base;
    // private fields here
    int my_state;
} MyConcreteType;

// 2. Implement methods (static)
static uint64_t my_rpc(NevaObject* self, const NevaMessage* msg) {
    MyConcreteType* obj = (MyConcreteType*)self;
    // dispatch msg->method
    return 0;
}

// 3. Define the vtable (static const)
static const IMyInterfaceVTable my_vtable = {
    .base_vtable = {
        .rpc      = my_rpc,
        .get_type = NULL,    // optional
        .destroy  = NULL     // optional
    },
    // interface-specific methods...
};

// 4. Public init function
IMyInterface* my_thing_init(void) {
    static MyConcreteType instance;  // or kmalloc()
    object_init_typed(&instance.interface.base,
                      (const INevaObjectVTable*)&my_vtable,
                      NEVA_OBJECT_UNKNOWN); // Choose the concrete RPC family.
    return &instance.interface;
}
```

### RPC Message Convention

RPC messages use `NevaMessage { method, arg0, arg1, arg2 }`. Method numbers are
per-interface, defined as typed enums in port headers. Userspace mirrors these as
`#define` constants in `libneva.h`.

| Interface | Enum Type | Header | Methods |
|-----------|-----------|--------|---------|
| Console | `ConsoleRpc` | `ports/console.h` | `PUTC`=1, `PRINT`=2, `GETC`=3 |
| VFS | `VfsRpc` | `ports/vfs.h` | `OPEN`=1, `LIST`=2, `CREATE`=3, `UNLINK`=4, `MKDIR`=5, `RMDIR`=6, `RENAME`=7, `LINK`=8 |
| File | `FileRpc` | `ports/vfs.h` | `READ`=1, `WRITE`=2, `CLOSE`=3, `SIZE`=4, `SEEK`=5, `STAT`=6, `CHMOD`=7, `CHOWN`=8 |
| Block | `BlockRpc` | `ports/block.h` | `READ`=1, `WRITE`=2, `GET_SIZE`=3 |
| Net | `NetRpc` | `ports/net.h` | `SEND`=1, `RECV`=2, `GET_MAC`=3, `GET_STATUS`=4 |
| System | `SystemRpc` | `ports/system.h` | Core queries=1-6, counter queries=7-8, Item C diagnostics=9 |

### Error Handling

- Functions return `(uint64_t)-1` for errors.
- Handle functions return `NEVA_INVALID_HANDLE` (0) on failure.
- There is no `errno` yet. Prefer explicit return codes.
- Always `NULL`-check pointers returned from `kmalloc()`.
- Panic on truly unrecoverable errors (direct UART write + hang).

### Memory Rules

- `kmalloc()` returns **zeroed, 16-byte aligned** memory. Do not redundant-zero.
- `kfree()` is available for individual allocations (free-list allocator with coalescing).
- Every EL0 PTE must carry one `PTE_BACKING_*` kind. Address spaces own and
  release only `PTE_BACKING_PRIVATE` frames; SHM objects, IPC senders, and
  devices retain ownership of their mappings.
- Fork clones inheritable VMAs, shares private frames with read-only COW PTEs,
  and omits externally backed SHM, IPC, and device windows; those subsystems
  must reconstruct mappings explicitly. COW faults use frame-owned commit
  credit and a per-frame claim so concurrent writers allocate at most one copy.
- The ELF loader accepts static AArch64 `ET_EXEC` images at zero load bias.
  It validates the complete image before mapping, requires W^X segments and an
  executable entry point, confines load pages below `USER_SHM_BASE`, and rolls
  back its own mappings on any load failure.
- Kernel thread stacks are 16 KiB per thread (64 KiB user stacks with a 4 KiB guard page).
- Kernel heap is 128 KB. Be frugal.

### Comment Style

```c
// Single-line comments use // (not /* */)
// Prefer explaining WHY, not WHAT.

// Section banners for major blocks:
// ============================================================================
// FAT32 File Operations
// ============================================================================

// File headers:
//
// Created by <author> on <date>.
//
```

### Assembly Style

- Use descriptive labels: `.L_primary_cpu`, `.L_bss_loop` (local), `vector_table` (global).
- Macros for repetitive patterns: `ventry`, `save_context`, `restore_context`.
- Comment every instruction that isn't obvious.
- Align vector table to 2048 bytes (ARM64 requirement).
- TrapFrame size must stay at exactly 272 bytes.

### Formatting

- Indent: 4 spaces (no tabs in C; tabs in assembly are fine).
- Braces: K&R style (opening brace on same line for functions in C).
- Line length: aim for 100 chars; hard limit at 120.
- Trailing commas in multi-line initializers.
- One empty line between function definitions.

---

## Build System

### Prerequisites

- Meson 1.3 or newer and Ninja
- `aarch64-none-elf-gcc` (the setup helper also discovers the pinned user-local Arm GNU toolchain)
- QEMU: `qemu-system-aarch64`

### Configure, Build, and Run

```bash
python3 tools/setup_meson.py             # Configure → build-meson/
meson compile -C build-meson             # Build kernel, apps, and filesystem images
meson test -C build-meson --print-errorlogs  # Run native host tests
meson compile -C build-meson run         # Build + run in QEMU (4 CPUs, nographic)
meson compile -C build-meson run-smp1    # Build + run with one CPU
meson compile -C build-meson run-gui     # Build + run with virtio GPU/input
meson compile -C build-meson debug       # Verbose kernel/QEMU debug run
meson compile -C build-meson fault-access-test  # Fault-recovery integration test
meson compile -C build-meson panic-test  # Structured panic-record integration test
meson compile -C build-meson fs-corruption-test  # Corrupt-media fail-closed tests
meson compile -C build-meson qemu-test   # Automated UART/QEMU regression suite
meson compile -C build-meson qemu-test-smp4  # Same regression suite on four CPUs
meson compile -C build-meson qemu-test-smp8  # Same regression suite on eight CPUs
meson compile -C build-meson host-fuzz-test  # Sanitizer-backed parser fuzz smoke test
meson compile -C build-meson vm-failure-test # C1 allocation rollback matrix (1 CPU)
meson compile -C build-meson vm-failure-test-smp4  # Same rollback matrix on four CPUs
meson compile -C build-meson vm-failure-test-smp8  # Same rollback matrix on eight CPUs
meson compile -C build-meson reproducible-build-test  # Compare two isolated builds
```

Set `ARM_GNU_ROOT` or `CROSS_COMPILE` before running the setup helper to select a
different bare-metal toolchain. Meson options can follow `--`, for example:
`python3 tools/setup_meson.py build-debug -- -Dkernel_log_level=0`.

### Adding New Source Files

1. Create the `.c` file in the appropriate directory (`core/`, `adapters/`, etc.).
2. Add the path to `kernel_sources` in the root `meson.build`, or to `app_names` in
   `apps/meson.build` for a userspace application.
3. If it defines a public interface, create a header in `ports/`.
4. Include paths are already configured for `ports/`, `core/`, `adapters/`.

### Linker Script

- Full QEMU kernel physically loaded at `0x40000000`; `_start` is a physical trampoline.
- High `.text` begins at `0xffff800000010000`, with separate RX/R/RW ELF load segments.
- Eight 64 KiB boot stacks each have a 4 KiB guard absent from Image and RAM aliases.
- `boot.S` uses explicit physical BSS/stack symbols before entering the high view.
- See `docs/architecture/arm64-high-kernel.md` for the current QEMU-only full-kernel boundary.

---
