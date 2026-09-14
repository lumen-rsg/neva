# Silt on RK3588 with a RAM root filesystem

The explicit `silt-ram` profile boots the production high-address Neva kernel,
then its EL0 initd, blockd, NevFS provider, VFS, provisioning, authentication,
name service, ttyd and session manager. The existing Silt image supplies the
normal `/bin/sh` session, Dash, libc and the ten-command GNU coreutils port.
QEMU can run the same profile without any attached disks or network devices.
The platform's `auto` selection remains the earlier diagnostic.

## Physical checkpoint — 2026-09-14

The Orange Pi 5 Ultra reached the normal `silt$` session with all eight cores
passing MMU protection and timer gates. On that boot, 18 shell checks passed,
including all ten GNU commands and the 20-case Dash conformance script.
Shebang execution returned the expected status, pipes/SIGPIPE and background
waits worked, and a 20-iteration fork/exec loop completed. Silt's `meminfo`
reported 4,169,788 free pages out of 4,193,792 PMM pages across four RAM banks.

The physical Image SHA-256 is
`1ad411ade2c539226fa54ea1ec6f8af6a9563e5e070e989e5672a4bc5ad57eff`,
with board-verified CRC32 `5ea28547`. The Image is 9,638,008 bytes; its reserved
footprint is 11,141,120 bytes. Gzip reduced the transfer to 2,271,343 bytes.
The final rebuild is byte-identical to the physically tested Image. Silt's
existing rootfs was used unchanged (SHA-256
`c96467177c788cbb23bbbba246dea37703654bd20cff782f6d11980879e3247c`).

The first unpaced UART test stopped after a long input line truncated at 69
bytes. It did not complete the suite. Canonical kill-line recovered the same
session; all 18 expanded checks then passed with 2 ms per input byte. The exact
source of the loss was not instrumented, so full-speed console input remains
unqualified. There was one physical boot; this is not a repeated cold-boot claim.

All three build configurations passed 38 native tests. The normal QEMU SMP-8
suite passed 109/109. Diskless Silt passed on one/eight CPUs and EL2 entry, with
two consecutive fresh SMP-8 runs of the 15-check set and a further 18-check run.
The [evidence record](../boards/evidence/2026-09-14-rk3588-silt-ram/verification.json)
contains exact hashes, per-run scope and both the failed burst and successful
paced transcripts. The exact Image/ELF and complete transfer progress are retained
under `build-rk3588-silt/qualified/` in the directory named by the Image hash.

## Ownership and lifetime

The build embeds an explicitly selected, sector-aligned NevFS image of at most
8 MiB in blockd's writable ELF segment. BootBundle verifies that executable
alongside the existing artifact inventory. The kernel still launches only initd;
initd grants the other services explicit capabilities and starts them through
ProcessFactory. The factory borrows immutable bytes from a pinned BootBundle
executable instead of copying the whole ELF into a contiguous kernel-heap block.
Other File implementations retain their existing bounded snapshot path.

ELF loading creates private writable pages for the seed. Only EL0 blockd owns
and changes those pages. Its existing block-volume and shared-ring protocols
carry requests from EL0 fsd, which continues to own NevFS parsing, journaling
and PagerFile-backed executable demand paging. The RAM transport checks sector
bounds; reads and writes copy one sector, and flush completes without persistence.
The kernel gains no filesystem parser or RAM disk object.

Writes survive for the life of blockd and are lost on reboot or service replacement.
This profile uses `Restart=no` for blockd to avoid silently restoring the seed after
a driver crash. Existing bounded filesystem semantics still apply, including the
small private `/tmp` view. This is a volatile bring-up root, not persistent storage
or a general-purpose RAM filesystem.

The reduced manifest omits VirtIO tests, FAT/ext4 providers, graphics and networking.
It publishes only the services it contains. Initd signals session readiness after
that transaction completes; the normal QEMU profile retains its restart/failure
qualification sequence. An empty typed device catalog replaces QEMU MMIO discovery
on RK3588. DTB banks/reservations and the production MMU/PMM are shared with the
qualified kernel probe, with linked state cleaned before secondary CPU startup.

## UART

The DW APB adapter implements the console RPC boundary, checks user strings and
Event capabilities, serializes output, and buffers RX in a 1 KiB locked ring.
RX interrupts wake ttyd's registered Event; line discipline, job control and
terminal ownership remain in EL0 ttyd. The adapter replaces an old registered
Event with proper reference release when ttyd restarts. Overflow drains hardware
and drops bytes beyond the ring's capacity. TX remains polled.

UART2 uses PA `0xfeb50000`, four-byte registers with shift two, and level-high
SPI 333 (INTID 365). These resources were independently checked in the live
U-Boot DTB and agree with
[Linux's RK3588 UART2 node](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3588-base.dtsi).
The adapter inherits U-Boot's baud, clock and pinmux configuration (1500000n8 on
this board). It is a bootstrap console adapter, not a general UART/clock driver.
The GIC API now distinguishes level sources from the existing edge-triggered
VirtIO path; the native distributor test checks neighboring configuration bits.

## Build and UART load

Build the Silt rootfs in its own repository first, then select its exact image:

```sh
python3 tools/menuconfig.py --non-interactive \
  --platform orangepi-5-ultra --profile silt-ram \
  --silt-rootfs /absolute/path/to/silt-os/build/silt-rootfs.img
meson compile -C build-rk3588-silt
meson test -C build-rk3588-silt --print-errorlogs
build-rk3588/host-tools/bin/python tools/test_silt_serial.py \
  build-rk3588-silt/neva-Image --output build-rk3588-silt/hardware
```

The last command requires pyserial and lrzsz `sb`, an exclusive UART, and U-Boot's
`=>` prompt. It gzip-compresses the Image, transfers it with YMODEM to `0x10000000`,
checks the compressed CRC, expands to the fixed load address `0x02000000`, then
checks the complete Image CRC. The firmware DTB is copied to `0x12000000` before
`booti`; the kernel reserves the actual DTB address U-Boot passes in x0. All of
these writes are to volatile RAM. The loader retains exact Image bytes, transfer
progress, boot/command output and a result record. Console commands are paced
at 2 ms per byte by default: the bootstrap UART has no flow control, and
unpaced long-line input was observed to truncate on this board. YMODEM uses its
own handshake and is unaffected by this console pacing. The loader leaves the
board at `silt$`.

For diskless emulator checks:

```sh
python3 tools/menuconfig.py --non-interactive \
  --platform qemu-virt --profile silt-ram \
  --silt-rootfs /absolute/path/to/silt-os/build/silt-rootfs.img
meson compile -C build-qemu-silt-ram
python3 tools/test_silt_ram.py build-qemu-silt-ram --smp 8 \
  --output build-qemu-silt-ram/check
```

`--smp 1` checks UP, and `--el2` checks the EL2 handoff. Each launch reconstructs
private RAM storage from the embedded seed. Tests cover the normal Silt startup,
all ten GNU commands, pipes/SIGPIPE, redirection, script execution and shebang
status, background waits, fork loops, memory reporting and the 20-case Dash
conformance script. Passing these checks is a bounded first Silt hardware
milestone; it does not qualify persistent storage, networking, graphics, USB,
clock/power management or the complete Silt release matrix on RK3588.
