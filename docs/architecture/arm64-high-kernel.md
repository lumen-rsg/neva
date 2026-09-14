# Full QEMU kernel at high addresses

This checkpoint moves the full kernel, scheduler and EL0 service graph onto the
accepted [TTBR1 layout](arm64-address-layout-proposal.md). The user virtual-address
ABI stays unchanged. The physically qualified RK3588 high diagnostic remains a
separate artifact; the full kernel still binds QEMU resources.

## Mapping and ownership

| View | Address | Contract |
| --- | --- | --- |
| Physical entry | `0x40000000` | QEMU ELF trampoline, MMU off at EL1 or EL2 |
| Linked Image | `0xffff800000000000 + Image offset` | High text begins at offset `0x10000` |
| RAM direct map | `0xffff000000000000 + PA` | Mapped RAM access; PMM ownership remains physical |
| Device view | `0xffff900000000000 + PA` | Explicit QEMU UART/GIC/virtio regions |
| Process TTBR0 | Existing low user layout | Private hierarchy and lifetime-owned ASID |
| Idle TTBR0 | Empty root | No inherited low RAM or device aliases |

The linker emits physical RX/RW bootstrap segments and high RX/R/RW segments
with explicit physical load addresses. Eight permanent 64 KiB boot stacks have
4 KiB guards. Physical BSS/stack symbols and the PSCI entry PA are distinct from
linked Image pointers. The DTB loader uses `__end_phys` when placing the blob.

The physical trampoline creates temporary mappings, branches high, switches SP,
and retires the low identity root before entering C. The primary builds the final
shared TTBR1. Each secondary enters via the physical trampoline, joins the high
view, then installs that final root. Final mappings enable WXN; text/constants
are read-only through both Image and direct aliases, data is non-executable,
and stack guards are absent through both aliases. Final kernel mappings are
constructed before CPU_ON and have no process-owned subtrees.

`mmu_copy_kernel_mapping` is removed. Process creation, fork and exec allocate
only private lower roots; teardown cannot reach the shared upper tree. Device
capabilities retain physical MMIO and DMA values while EL1 accesses MMIO through
its device view. Frame/payload ownership is still physical. Service payload
copies and anonymous-pipe reads now convert their physical pages before access.
The latter was required for Dash command substitution to retain its output.

The full-kernel bootstrap currently admits QEMU RAM at `0x40000000`, at most
1 GiB, and fixed QEMU device regions. It is not a general firmware memory mapper.
Legacy unbound EL1 virtio drivers are outside this checkpoint; the production
service graph uses the existing typed EL0 device/MMIO/DMA boundary.

## Verification

The [evidence record](../boards/evidence/2026-09-14-arm64-high-kernel/verification.json)
identifies the binaries, initial media, logs and test commands. Boot gates verify
an empty TTBR0, the shared TTBR1, high SP/VBAR, WXN, low-address faults, stack
guards and read-only Image/direct aliases on every CPU. The EL0 fault test covers
reads, writes and instruction fetches into high kernel regions, alongside the
existing low guards, with exact post-child allocation accounting.

The final host suite passes 38/38 checks. Full QEMU regressions pass 95/101/109
checks on 1/4/8 CPUs, followed by a second consecutive 109-check SMP-8 run.
A separate eight-CPU EL2-entry run also passes 109/109 checks.
VM allocation-failure suites pass 90/96/104 checks on 1/4/8 CPUs. Fault recovery
and structured panic tests pass. The separate high and legacy diagnostic suites
pass 3/3 and 5/5 tests respectively.

The regression suite exercises service boot, storage, pager, IPC, fork, exec,
COW, ASID reuse and CPU migration. Native tests exercise physical addresses that
differ from C pointers, including pipe reads crossing a page boundary and kernel
callers that already supply a KVA. The ELF checker rejects a high physical entry,
a wrong high text VA, writable text and an oversized bootstrap arena.

The retained Silt rootfs is used unchanged: Dash startup, command substitution,
scripts, native exec/refusal, environment, recovery and session re-entry are
checked against the new kernel: 34/34 checks on both one and eight CPUs. The
unchanged coreutils image also passes C0 (77/77) and C2a (126/126) on eight CPUs,
including binary pipes and repeated early reader exit. C1's full command matrix
was not rerun. This is bounded compatibility verification,
not a repeat of Silt's entire historical release matrix.

During validation, three concurrently running eight-CPU VMs failed at initd's
10-second wait for the block/VFS test clients (`B4_RESET_RESTART: FAIL stage=1`).
Their logs are retained. Final SMP acceptance is serialized on fresh private
media; this checkpoint does not claim reliable boot under host oversubscription.
The earlier failed Dash command-substitution run is also retained and is fixed
by the explicit pipe-read PA-to-KVA conversion.

## Reproduce

```sh
python3 tools/setup_meson.py build-meson
meson compile -C build-meson
meson test -C build-meson --print-errorlogs
python3 tools/test_runner.py build-meson --skip-build --smp=1
python3 tools/test_runner.py build-meson --skip-build --smp=4
python3 tools/test_runner.py build-meson --skip-build --smp=8
python3 tools/test_runner.py build-meson --skip-build --smp=8
meson compile -C build-meson vm-failure-test
meson compile -C build-meson vm-failure-test-smp4
meson compile -C build-meson vm-failure-test-smp8
meson compile -C build-meson fault-access-test panic-test
python3 tools/test_runner.py build-meson --skip-build --smp=8 --el2
```

Run runtime gates serially. Diagnostic profiles continue to use their separate
build directories and Image format.

## Next board boundary

The [RK3588 kernel probe](rk3588-kernel-probe.md) now physically qualifies the
production EL1 MMU/PMM/GIC/timer/scheduler and UART path using the reserved
multi-bank map. This document's evidence remains the earlier QEMU checkpoint.
Full board EL0 and service qualification remains open.


Bind the full RK3588 reserved multi-bank map, chosen UART, GIC redistributors,
PSCI and typed device catalog. Supply a board ARM64 Image/footprint and qualify
its cache handoff, scheduler and minimal RAM-backed service session through UART.
Then repeat VM and all-bank allocator checks on the physical eight-core board.
No board transfer or physical full-kernel/Silt acceptance is part of this
QEMU checkpoint.
