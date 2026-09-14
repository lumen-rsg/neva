# ARM64 high-address bring-up

The accepted [address-layout design](arm64-address-layout-proposal.md) now has a
separate `boot_profile=high` implementation for QEMU virt and Orange Pi 5 Ultra.
The full QEMU kernel has since moved onto the same split; see
[full-kernel qualification](arm64-high-kernel.md). The earlier board diagnostic
retains identity mappings. The separate high profile has no scheduler or EL0 services.

## Implemented boundary

`ports/physical_access.h` separates physical ownership from mapped RAM access.
The default adapter offset is zero for legacy diagnostics; both high bring-up
and the full QEMU kernel select
`0xffff000000000000` before initializing the production PMM. PMM intrusive nodes,
metadata, heap regions, page-table walks/frees, user copies, frame initialization,
ELF and pager frame copies use explicit conversions. `AddressSpace.pgd_physical`
is the root supplied to the architecture activation port; `pgd` remains a C
pointer. Firmware, DMA and MMIO addresses keep their separate meanings.

The diagnostic Image remains position independent and physically loaded by
U-Boot. Its existing EL1/EL2 entry and exception frame are reused. A bounded arena
builds three roots: temporary low Image mappings, the shared high kernel root,
and an empty lower root. RAM banks are mapped sparsely using 2 MiB blocks where
possible and 4 KiB pages at boundaries. The Image is mapped at
`0xffff800000000000`; its text/constants have read-only, non-executable direct
aliases. Guards are absent from both aliases. UART/GIC use a separate Device
mapping at `0xffff900000000000 + PA` in this diagnostic; this fixed resource view
is not a general-purpose `ioremap` allocator.

`boot/high.S` branches high, moves SP and VBAR, installs the empty TTBR0 and
invalidates the old translations without returning into a physical C frame.
Secondary CPU_ON entry addresses stay physical. Each core uses the immutable,
PoC-published bootstrap tables, establishes its high mappings, and only then
accesses shared mapped pointers. Startup storage stays reserved throughout.

The diagnostic proves that low VA `0x02000000` can map an independently allocated
frame while the Image keeps executing high. This is an EL1 access test through a
lower root carrying a user leaf, not proof of EL0 execution or process isolation.

## Verification

[The evidence record](../boards/evidence/2026-09-14-arm64-high-address/verification.json)
contains exact artifact hashes and logs. At this checkpoint:

- Host tests: 38/38, including non-identity PMM, ASID root and user-copy cases.
- Existing full QEMU kernel: 94/97/101 tests on 1/4/8 CPUs, plus a second clean
  101-test SMP-8 run. These still exercise the identity-mapped kernel.
- Existing diagnostic: 5/5 Meson tests, including its boot and TLB mutation suites.
- High diagnostic: 3/3 Meson tests, covering table construction, Image relocations,
  seven positive QEMU boots and one rejected identity-retention mutation.
- High boots cover EL1/EL2 entry, 1/4/8 CPUs, a relocated Image, 4 GiB RAM,
  high stacks/vectors, common TTBR1, permission/guard/hole faults, timers and SGIs.
  Each CPU completes 256 production-PMM rounds with restored accounting.
- The all-free-RAM command exhausts allocation, samples each block's boundaries,
  and restores all pages. It does not perform the earlier diagnostic's full-byte
  DRAM patterns.
- The corrected Orange Pi Image passed one physical boot through U-Boot, with
  all eight CPUs using high stacks/vectors, a common TTBR1 root and empty TTBR0.
  All 121 expected protection faults, the low-VA collision check, timers and SGIs
  passed. Two runs each allocated and restored 4,183,313 pages / 17,134,850,048
  bytes (15.958 GiB) across all four banks, sampling 4,096 block boundaries per
  run. The highest allocated end was PA `0x600000000`; UART remained responsive.
  Board CRC32 `ca2561f4` matched the retained Image. See the
  [physical transcript](../boards/evidence/2026-09-14-arm64-high-address/hardware.log).

The first board candidate stopped before MMU enable because the high profile
required `DtbInfo.uart_base`, a legacy name-based hint that does not resolve this
board's `serial2` alias. The high profile now uses the established board UART
binding. The relocated QEMU test renames its UART node to prove that binding
works without the legacy hint. The serial loader also supplies blocking I/O to
lrzsz during YMODEM and restores pyserial's nonblocking mode afterward.

## Reproduce

```sh
python3 tools/menuconfig.py --non-interactive --platform qemu-virt --profile high
meson test -C build-qemu-high --print-errorlogs
python3 tools/menuconfig.py --non-interactive --platform orangepi-5-ultra --profile high
meson test -C build-rk3588-high --print-errorlogs
```

The menu's `high` choice uses separate build directories. Existing `auto` behavior
is unchanged. Output is `platforms/high/neva-Image` within the selected build.
At the UART prompt, `h` reports status, `m` allocates all free RAM and restores it;
other characters are echoed.

For physical qualification, leave the board at U-Boot and close the terminal.
The loader checks the board CRC32 before `booti`, copies the firmware DTB, then
captures startup, two allocation passes and UART responsiveness. It writes only
volatile board RAM and does not save firmware environment or flash storage:

```sh
build-rk3588/host-tools/bin/python tools/test_high_serial.py \
  build-rk3588-high/qualified/0f40b1f3dc89939a991a89fd4b7479c70380124f6d45035a5a9db8b1b7215dbf/neva-Image \
  --output build-rk3588-high/hardware
```

## Remaining migration

The [full QEMU migration](arm64-high-kernel.md) now exercises scheduler/EL0 paths
from high addresses, with independent TTBR0 ownership and consecutive SMP-8
regression evidence. The historical results above describe the earlier diagnostic
checkpoint and its exact retained board Image.

Next bind RK3588's full reserved memory map and device resources to scheduler/service
boot and repeat the VM and Silt acceptance on physical hardware. The full QEMU
ELF remains a fixed-load QEMU image; it is not a board-loadable ARM64 Image.
