# Orange Pi 5 Ultra / RK3588

## Supported stage

The `orangepi-5-ultra` platform currently builds Neva's **early diagnostic profile**:
a bootable ARM64 Image, EL1 entry, polling UART, bounded DTB parsing,
4 KiB MMU mappings with caches and W^X, controlled protection-fault tests,
GICv3 boot-CPU initialization and a 100 Hz timer interrupt. It uses Neva's cross toolchain,
shared DTB parser and freestanding library. A boot-only port in
`ports/early_console.h` separates diagnostic core logic from UART adapters.
It does not enter the full kernel's `kmain` or start Silt/Dash/Coreutils.

On 2026-09-13 the MMU/GIC Image physically booted through U-Boot 2026.07 on the
board's Cortex-A55 boot CPU. It passed six deliberate protection faults, read
the DTB after enabling MMU/caches, received eight timer interrupts, proved that
disabling the timer stopped delivery, then rearmed and received eight more.
UART continued to work with periodic interrupts enabled and no unexpected IRQs.
A sustained sample measured 1,035 IRQs in 10.350667 counter seconds (99.994 Hz).
Secondary CPUs were enumerated, not started.
See [the MMU/GIC evidence record](evidence/2026-09-13-orangepi-5-ultra-mmu-gic/verification.json)
and [hardware transcript](evidence/2026-09-13-orangepi-5-ultra-mmu-gic/hardware-boot.log).
The [first UART-only boot record](evidence/2026-09-13-orangepi-5-ultra/verification.json)
and its exact binary are retained separately.

## Build and configure

```sh
make menuconfig
# Select orangepi-5-ultra, leave profile=auto, then Enter.
meson compile -C build-rk3588
meson test -C build-rk3588 --print-errorlogs
```

The menu is a small Python curses front end to Meson, not a second configuration
database. `--build-dir` reloads that directory's saved Meson options. Equivalent
scripted configuration:

```sh
python3 tools/menuconfig.py --non-interactive --platform orangepi-5-ultra
# Or directly:
python3 tools/setup_meson.py build-rk3588 -- -Dplatform=orangepi-5-ultra
meson compile -C build-rk3588
```

Outputs:

* `build-rk3588/platforms/diagnostic/neva-Image`: load this with **booti**.
* `build-rk3588/platforms/diagnostic/neva-diagnostic.elf`: debug symbols and
  retained relocation evidence; do not give this ELF to `booti`.

`boot_profile=auto` selects the full kernel on `qemu-virt`, and `diagnostic` on
`orangepi-5-ultra`. Selecting `kernel` on RK3588 fails configuration explicitly.
Diagnostic builds exclude the QEMU service graph, filesystem images and run targets.
The menu's kernel log threshold controls the full kernel; early diagnostics always
print their stage markers.

## MMU and GIC boundary

The page-table arena is a fixed 32-page allocation inside the Image's BSS. No
frames are taken from the firmware's RAM banks. The bootloader reserves the
Image's entire footprint, including tables, both stacks and their guard pages.
Only the following identity mappings exist:

| Region | Attributes |
| --- | --- |
| Image code | EL1 read-only, executable; EL0 inaccessible |
| Read-only data and DTB | EL1 read-only, execute-never |
| Writable data, tables and stacks | EL1 read/write, execute-never |
| UART, GIC distributor and redistributor region | Device-nGnRnE, execute-never |
| Null, stack guard pages, other RAM and devices | Unmapped |

MAIR, TCR and TTBR0 are configured before enabling SCTLR M/C/I/WXN; TTBR1 walks
are disabled. Cacheable walks use inner-shareable normal write-back memory.
The PA-width setting is derived from the CPU, capped at 48 bits. This is a
single-address-space bootstrap implementation, not the process VM subsystem.

The self-test performs real code/rodata write faults, an instruction permission
fault on writable data, and translation faults at null and both stack guards.
Recovery requires an exact probe PC and FAR plus the expected exception class,
read/write direction and fault class. Other synchronous exceptions remain fatal.
IRQ entry saves/restores the normal 272-byte TrapFrame and returns with ERET.

GIC and timer discovery supports enabled root-bus `arm,gic-v3` and
`arm,armv8-timer` nodes, 2/2 address-size cells, and three- or four-cell interrupt
specifiers. The physical timer must reference that GIC and use level-sensitive
PPI 14 (INTID 30), without a PPI partition. Distributor and redistributor bases
must match the selected board profile. Bus translation and multiple redistributor
regions are not supported in this stage.

The GIC adapter disables inherited non-secure SPIs and local interrupt enables,
enables Group 1 affinity routing, finds the boot CPU's redistributor by affinity,
and wakes it using bounded waits. It enables only the physical timer PPI. EL2
entry permits EL1 GIC system-register access. The IRQ handler rearms the timer
before EOI and counts unexpected interrupts; no scheduler runs in the handler.

## Firmware contract

Use U-Boot's `booti`, which supplies the ARM64 boot protocol: non-secure EL1 or
EL2, interrupts masked, MMU off, coherent loaded image, and the DTB address in x0.
`go` is a standalone application call and is not this handoff contract. DDR,
TrustZone/TF-A and system coherency remain firmware responsibilities.

The Image has a 64-byte ARM64 header, zero `text_offset`, and physical-placement
flag bit 3. Load it at a **2 MiB aligned usable RAM address**. The header reserves
the full footprint, including BSS, a 64 KiB primary stack, a 16 KiB exception
stack and unmapped guards. Code and data addresses are PC-relative; the build rejects GOT/dynamic
relocations, and the image test inspects retained relocations for absolute pointers.
`-mstrict-align` is required because ordinary loads while the MMU is off must not
rely on normal-memory unaligned-access behavior.

The RK adapter uses UART2 at `0xFEB50000`, register shift 2, 32-bit accesses,
LSR at `+0x14`, THRE bit 5 and DR bit 0. It inherits U-Boot's baud, clock and
pinmux setup. The board's upstream configuration uses `serial2:1500000n8` with
UART2 M0 pins. The live board independently confirmed these values before boot.
The polling transmit loop is bounded; receive returns immediately when empty.

## RAM-only loading over the existing UART

Open `/dev/ttyUSB0` at **1500000 baud, 8N1, no flow control**. Keep only one reader
on the port. Stop at the U-Boot prompt and inspect the current board first:

```text
version
bdinfo
printenv kernel_addr_r fdt_addr_r fdtcontroladdr baudrate
fdt addr ${fdtcontroladdr}
fdt print / model
fdt print / compatible
fdt print /chosen
```

The tested board had free low RAM from `0x00200000`, kernel load address
`0x02000000`, and FDT workspace `0x12000000`. Its U-Boot data and reservations
were near the top of the first bank. Verify that both workspaces and the complete
Image footprint avoid reservations on your current firmware; these addresses are
board-session evidence, not universal RK3588 constants.

Start receiving the Image:

```text
loady 0x02000000
```

Send `neva-Image` with your terminal's **YMODEM binary send** operation (lrzsz
`sb --ymodem --binary` was used for the recorded boot). Wait for U-Boot's total
size and prompt. On the host, compute the checksum and byte count:

```sh
python3 - <<'PY'
from pathlib import Path
import hashlib, zlib
data = Path('build-rk3588/platforms/diagnostic/neva-Image').read_bytes()
print('bytes:', len(data), 'hex:', hex(len(data)))
print('CRC32:', f'{zlib.crc32(data):08x}')
print('SHA256:', hashlib.sha256(data).hexdigest())
PY
```

For the qualified 20,496-byte MMU/GIC Image, compare the result with `9968d333`:

```text
crc32 0x02000000 5010
```

Use the current byte count and CRC after rebuilding. Copy the board's control FDT
to a separate workspace so `booti` can apply its boot fixups without overwriting
the original. The tested control FDT was `0x2ec78` bytes, fitting in `0x40000`:

```text
fdt move ${fdtcontroladdr} 0x12000000 0x40000
fdt header
booti 0x02000000 - 0x12000000
```

This milestone accepts the board's existing firmware DTB for diagnostics. A future
full-kernel target needs a qualified OS DTB and explicit ownership of its memory
and devices. No firmware flashing, storage writes, or saved environment changes
are needed for this procedure.

Expected milestones:

```text
NEVA_DIAG_ENTRY: orangepi-5-ultra
entry_EL=0x0000000000000002
current_EL=0x0000000000000001
NEVA_DIAG_COUNTER_OK
model=Xunlong Orange Pi 5 Ultra
NEVA_DIAG_DTB_OK
NEVA_DIAG_MMU_ON
NEVA_DIAG_MMU_PROTECTION_OK: text-ro rodata-ro data-xn null guards
NEVA_DIAG_DTB_AFTER_MMU_OK
NEVA_DIAG_GIC_READY
NEVA_DIAG_TIMER_MASK_OK
NEVA_DIAG_TIMER_IRQ_OK
NEVA_DIAG_READY: h=help, t=counter, e=exception test; other bytes echo
```

Entry at EL1 is also supported. `h` prints help, `t` reads the counter again,
`i` reports live timer/unexpected IRQ counts, and ordinary bytes echo.
**`e` deliberately executes BRK and halts** after printing
the vector, ESR, ELR and FAR. This fatal BRK test passed in QEMU; the six
recoverable protection tests passed on both QEMU and hardware. The physical board
was left in its interactive diagnostic loop with timer IRQs enabled. Reset the
board to return to U-Boot; there is no monitor return path.

`NEVA_DIAG_READY` only means the polling loop is available: check the separate
counter, DTB, MMU and timer success markers. Missing DTB retains mapped UART
diagnostics but prevents GIC initialization. A synchronous
fault while reading an inaccessible DTB should reach the fatal vectors. No output
after `Starting kernel` points first to UART state, wrong Image/load address, or
an invalid firmware entry state. Recheck the live U-Boot console before changing
SoC clocks or pinmux.

## Verification and next stages

The same diagnostic core/entry can run through the QEMU PL011 adapter:

```sh
python3 tools/menuconfig.py --non-interactive --platform qemu-virt --profile diagnostic
meson test -C build-qemu-diagnostic --print-errorlogs
meson test -C build-meson --print-errorlogs
```

The diagnostic suite checks page-table permissions/bounds/exhaustion, ARM64
header/footprint and movable relocations, then
boots at EL1, EL2, and a second physical address (`0x42000000`). It exercises RX,
MMU protections, counter progress, timer IRQ delivery/masking/rearming and BRK
exception reporting. The relocated test has no DTB and omits GIC setup. QEMU does
not emulate RK3588 hardware; separate physical evidence covers this board's boot
CPU MMU and timer PPI. The existing full QEMU kernel
also passed 38 host tests and its 94-check single-CPU runtime suite after this change.

The remaining port work is explicit:

1. **General memory discovery and ownership:** collect every RAM bank, FDT reservation
   and `/reserved-memory` range; reserve firmware, DTB, image and stacks before
   PMM initialization. The current DTB parser reports one RAM tuple, not a usable
   memory map. The lab board has four discontiguous banks, including RAM above 4 GiB.
2. **Platform resources:** extract QEMU constants from full-kernel console/panic,
   MMU mappings, GIC discovery and service device catalog. Bind resources through
   compatible strings and chosen-console resolution, not loose node-name matches.
3. **Full-kernel integration:** carry the verified bootstrap MMU/GIC behavior into
   the allocator, kernel panic path and scheduler-backed adapters. The diagnostic
   now uses GICD `0xFE600000` and the boot CPU's GICR `0xFE680000`; delegated SPI
   delivery, timer-driven scheduling and the full process VM remain unqualified.
4. **SMP:** use the DTB's PSCI SMC conduit and actual MPIDR affinities, then qualify
   A55/A76 coherency, per-CPU timers, TLB invalidation and repeated lifecycle tests.
5. **Service boot:** supply a board-specific BootBundle/manifest and an interrupt
   driven console. Start initd and a minimal RAM-backed session before storage.
6. **Drivers in EL0:** introduce real RK3588 devices through the existing typed
   MMIO/IRQ/DMA capability boundary, with clocks/resets/pinmux ownership made
   explicit. Qualify storage before enabling Silt's normal filesystem workflow.

Linux support is a useful reference for individual blocks; it does not make the
whole SoC portable through one adapter. Availability of complete Rockchip TRMs
was not established in this milestone. The implementation relied on these public
primary sources and the live firmware probe:

* [U-Boot ARM64 Image handling, v2026.01](https://github.com/u-boot/u-boot/blob/v2026.01/arch/arm/lib/image.c)
* [U-Boot booti documentation](https://docs.u-boot.org/en/latest/usage/cmd/booti.html)
* [ARM64 boot protocol](https://docs.kernel.org/arch/arm64/booting.html)
* [Orange Pi 5 Ultra U-Boot configuration, v2026.01](https://github.com/u-boot/u-boot/blob/v2026.01/configs/orangepi-5-ultra-rk3588_defconfig)
* [Linux RK3588 register descriptions, v6.18](https://github.com/torvalds/linux/blob/v6.18/arch/arm64/boot/dts/rockchip/rk3588-base.dtsi)
* [Linux GICv3 initialization, v6.18](https://github.com/torvalds/linux/blob/v6.18/drivers/irqchip/irq-gic-v3.c)
* [Linux Orange Pi 5 common configuration, v6.18](https://github.com/torvalds/linux/blob/v6.18/arch/arm64/boot/dts/rockchip/rk3588-orangepi-5.dtsi)
