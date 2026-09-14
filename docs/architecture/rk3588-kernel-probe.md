# RK3588 production-kernel probe

`boot_profile=kernel-probe` enters the production kernel's high-address `kmain`,
MMU, PMM, GICv3, architectural timer, exception vectors and SMP scheduler. Its
16 privileged test threads run timer-preempted allocation/readback/free loops,
require execution on every online CPU, and restore the exact free-page count.
The command `h` prints the worker count, CPU mask, free pages and timer progress.

This profile has no EL0 service graph or device delegation. Its worker polls the
console API (the current UART adapter buffers RX interrupts) and does not start storage, Silt or Dash. The established
`auto` selection remains unchanged; a normal `kernel` profile is still QEMU-only.
The later [`silt-ram` profile](rk3588-silt-ram.md) adds the board's EL0 Silt session.

## Physical checkpoint — 2026-09-14

The Orange Pi 5 Ultra booted the production kernel probe through U-Boot. All
four RAM banks were admitted with reservations, all eight cores passed the
high-layout and timer gates, and the 16 workers completed 102,471 allocation /
boundary-readback / free rounds. The execution mask was `0xff`; the post-test
free count was 4,174,357 pages and matched the pre-worker baseline exactly.
Kernel text, constants and guard protections were checked on every CPU. UART
status requests succeeded after scheduler startup.

Image SHA-256: `ec28dc03e251ca01120ddd7d5708db360a7c47e88f454f5cf79a49c759a0bd60`.
The board CRC32 was `64b114d8`; the file was 1,257,592 bytes and the reserved
physical footprint was 2,756,608 bytes. U-Boot relocated the supplied DTB from
`0x12000000` to `0xecb8b000`; the kernel used and reserved the address actually
passed in x0. The first transfer exceeded its 120-second deadline and was
cancelled at U-Boot; the retry completed at approximately 7,570 bytes/second
with a 240-second deadline. No kernel boot was attempted from the partial transfer.

See the [evidence record](../boards/evidence/2026-09-14-rk3588-kernel-probe/verification.json)
for the retained Image and transcripts. Host tests passed 38/38; QEMU probe
checks cover one/eight CPUs, repeated SMP-8, EL1/EL2 and 4 GiB RAM. The normal
full-kernel suite passed 95 checks on one CPU and two consecutive 109-check
SMP-8 runs after the shared platform/GIC changes.

## Platform boundary

The kernel platform port supplies the selected UART and GIC resources. The
Orange Pi 5 Ultra binding uses UART2 at PA `0xfeb50000`, GICD at `0xfe600000`,
and the redistributor region at `0xfe680000`. UART clocks, baud and pinmux are
inherited from U-Boot. GIC initialization retires firmware SPI/PPI state, enables
non-secure Group 1 routing and checks bounded RWP/wake completion. Redistributor
scanning uses affinity, Last and the optional VLPI frame stride.

The fixed physical load is `0x02000000`; high text stays at
`0xffff800000010000`. The binary carries an ARM64 Image header with the complete
physical footprint, including bootstrap tables, BSS and boot stacks. The
physical trampoline supports a bounded temporary RAM view below 32 GiB and a
separate low-4-GiB device view. It retires low identity mappings before C entry.

Boot memory discovery preserves all DTB banks, memreserve entries and static
reserved-memory ranges. It reserves the Image and live DTB, places production
PMM metadata in an unreserved bank extent, and supplies its separate PA/KVA.
Final direct mappings omit firmware reservations and holes; linked Image pages
retain their permission-protected aliases, and guards remain absent. The final
MMU and PMM are the production implementations, not the earlier high diagnostic's
bounded page-table arena. Linked state is cleaned to PoC before PSCI CPU_ON.

The probe checks page-boundary data in allocated pages; it does not exhaust all
RAM or run full-byte DRAM patterns. The independent earlier high diagnostic's
all-bank exhaustion evidence remains separate.

## Build and load

```sh
python3 tools/menuconfig.py --non-interactive --platform orangepi-5-ultra --profile kernel-probe
meson compile -C build-rk3588-kernel
meson test -C build-rk3588-kernel --print-errorlogs
build-rk3588/host-tools/bin/python tools/test_kernel_serial.py \
  build-rk3588-kernel/neva-Image --output build-rk3588-kernel/hardware
```

The serial loader requires exclusive `/dev/ttyUSB0` access and U-Boot's `=>`
prompt. It uses 1500000 baud and YMODEM, verifies the complete transferred Image
with U-Boot CRC32, copies the firmware DTB to `0x12000000`, and calls `booti`.
Only volatile RAM is written. The larger production Image uses a 240-second
transfer deadline and retains live YMODEM progress. A timed-out receive can be
cancelled back to U-Boot without resetting the board.

For emulator checks, select `qemu-virt` with the same profile, then run:

```sh
python3 tools/test_kernel_probe.py build-qemu-kernel-probe --smp 1 --output build-qemu-kernel-probe/probe1.log
python3 tools/test_kernel_probe.py build-qemu-kernel-probe --smp 8 --output build-qemu-kernel-probe/probe8.log
python3 tools/test_kernel_probe.py build-qemu-kernel-probe --smp 8 --el2 --memory 4G --output build-qemu-kernel-probe/probe8-el2-4g.log
```

The regular full-kernel service regression remains a separate test on
`build-meson`. A successful kernel probe does not qualify full RK3588 process
VM, service lifecycle, storage or Silt. The next integration boundary is a
minimal board-specific BootBundle and RAM-backed EL0 session with explicit
console authority.
