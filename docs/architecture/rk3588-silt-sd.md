# RK3588 Silt SD root

The `silt-sd` profile builds the full high-address kernel and the minimal Silt
service graph with a persistent NevFS root. The existing SPI U-Boot loads the
kernel from FAT. No SPI firmware is included or replaced.

## Resource and driver boundary

`PlatformDevice` is a boot-owned port contract. The Orange Pi adapter describes
SDMMC at physical `0xfe2c0000`, interrupt 235 (SPI 203, level high), and provides
transport quiescence and confined register access. The core publishes the existing
DeviceCatalog / Device / MMIO / IRQ object families. No new syscall is added.

`blockd` opens these typed capabilities. Register accesses use the existing
supervisor-only MMIO mapping and fault emulation, so the EL0 driver can reach only
its resource. The adapter denies IDMAC descriptor registers and both DMA-enable
bits. The Device reports DMA_NONE and rejects DMA-domain creation. Binding its IRQ
establishes service-domain ownership even though transfers are polled with the
peripheral interrupt mask cleared. Driver retirement resets the controller before
revoking its resource generation. The kernel does not issue SD protocol commands
or interpret partition/filesystem data.

`apps/dw_sd.c` implements SDHC/SDXC initialization, capacity decoding, single-sector
PIO reads and writes, and ready-for-data completion. Protocol waits have deadlines.
A transport error poisons the instance until reinitialization; blockd has no
automatic restart in this initial board profile. Command/status diagnostics are
retained on initialization failure. No DMA, high-speed negotiation, voltage
switching, hotplug recovery, SDSC or eMMC support is claimed.

The driver inherits firmware-enabled power, pinmux and a running input clock no
higher than 200 MHz. It rejects an inherited UHS voltage/DDR setting, initializes
with divider 255 and uses divider 8 for SDR transfers on four data lines. Thus the
reported firmware bus speed is **not** the operating speed of this PIO driver.
The observed SanDisk SK32G handoff is 50 MHz, four bits, 3.3 V. Independent CRU,
regulator and pinctrl drivers remain future work.

Register/protocol references: [U-Boot DW MMC definitions](https://github.com/u-boot/u-boot/blob/master/include/dwmmc.h),
[U-Boot controller driver](https://github.com/u-boot/u-boot/blob/master/drivers/mmc/dw_mmc.c),
and [Linux RK3588 description](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3588-base.dtsi).
The actual board's U-Boot control DTB was also probed over UART; eMMC is a separate
controller at `0xfe2e0000`.

## SD image

```sh
python3 tools/menuconfig.py --non-interactive --platform orangepi-5-ultra --profile silt-sd
meson compile -C build-rk3588-sd
python3 tools/mksilt_sd.py \
  --kernel build-rk3588-sd/neva-Image \
  --rootfs /path/to/silt-os/build/silt-rootfs.img \
  --output build-rk3588-sd/images/silt-orangepi5-ultra.img
```

The assembler requires `mkfs.vfat` and `mcopy`. It writes regular output files and
refuses an existing image destination; it does not flash a device. It validates
the ARM64 Image and NevFS header, extracts the FAT payloads to check their bytes,
and produces an image, gzip copy, SHA-256 and JSON manifest. The Silt rootfs remains
owned/built by Silt; Neva's image assembler consumes that explicit artifact.

| Partition | Start sector | Size | Purpose |
|---|---:|---:|---|
| FAT32, active, type 0x0c | 2048 | 131072 sectors / 64 MiB | `boot.scr`, `boot.cmd`, `neva-Image` |
| NevFS, type 0xda | 133120 | Size of supplied rootfs | Persistent Silt root |

The MBR disk signature is `SILT`. Blockd requires that signature, precisely two
partitions, nonoverlapping ranges and a root entirely inside the physical card.
A foreign Linux/GPT card is rejected before the service becomes ready. Only root
partition sectors are exposed to `nevfsfs`; boot sectors are outside its volume.
The initial root is the existing **8 MiB** Silt image, not the entire 32 GB card.
There is no automatic filesystem growth. `/tmp` remains a private volatile mount;
use a writable path on the NevFS root for persistence tests.

`boot.scr` selects mmc1, loads Image at `0x02000000`, copies the live firmware DTB
to `0x12000000`, and invokes `booti`. Keeping that DTB retains actual RAM banks and
firmware reservations. The script neither substitutes a Linux DTB nor saves
U-Boot environment variables. The observed SPI boot target order starts with mmc1.
When replacing GPT media, clear its old backup GPT as part of the authorized flash,
otherwise partition tools may recover the obsolete layout.

## Idle CPU contention

The first SD boot exposed a scheduler performance defect: each idle CPU released
its scheduler lock with SEV, then WFE immediately consumed that event. The idle
CPUs kept reacquiring shared locks. Changing the final idle wait to WFI lets the
periodic 1 ms timer wake them without reacting to lock-release events. This
retains the timer-based upper bound on discovering newly runnable work; it does
not introduce tickless idle or change the service deadline.

On this board, the same timing probe changed a yielded/polled sector read from
831/680 ms to 2/1 ms. The first four service reads fell from 2166 ms combined to
4 ms; 1024 reads completed in 1026 ms of accumulated driver time. These are PIO
measurements at millisecond resolution, not a claim about maximum SD bandwidth.
The instrumented kernel then passed all 18 Silt checks with all eight CPUs online.
The temporary periodic I/O prints were removed from the final build. UART uploads
also use 1 KiB YMODEM packets, improving observed transfer throughput from about
6.8 KB/s to 51 KB/s without changing baud or the host USB latency setting.

## Verification

The initial physical read probe initialized the SanDisk SK32G, reported 62,333,952
sectors, and read sector zero with CRC32 `53d7c6be`, exactly matching U-Boot. The
existing Linux partition map was then rejected; no card data was written by that
probe. Host protocol tests cover capacity, FIFO transfers, ready polling, timeouts,
media errors and partition bounds. All 39 host checks passed. The scheduler change
passed fresh-media QEMU suites on 1/4/8 CPUs (95/101/109 checks), followed by another
clean SMP-8 run (109 checks). The RAM-backed Silt graph also passed its 18 checks.
Hardware artifacts and the earlier failed startup probes are preserved under
[`docs/boards/evidence/2026-09-14-rk3588-silt-sd`](../boards/evidence/2026-09-14-rk3588-silt-sd/).

Persistence testing uses `/var/lib/shell/sd-persist`, through the existing NevFS
journaled state-file overlay. This driver does not expand that provider's bounded
mutation semantics, add general filesystem growth, or qualify power-loss atomicity.
Final automatic SD boot and cross-reset marker verification are recorded separately
from the UART-loaded timing probe.


The final boot area was read back with CRC32 `81f36338`. The on-card root retained
CRC32 `f7eb8ceb` across that update. U-Boot 2026.07 then reset and discovered
`/boot.scr` through its normal `bootflow scan -lb`; no UART kernel load was used for
that boot. All 18 Silt checks passed, and `/var/lib/shell/sd-persist` still contained
`SILT_SD_PERSIST_20260914`. A final unpaced 113-byte UART command was received intact
and returned its prompt in 32 ms. Longer bursts and simultaneous bulk output are
not qualified by that one console check, so the transfer test retains conservative
command pacing.

The distributable image is 73 MiB (about 2.3 MiB gzip), with SHA-256
`ce9a3134d9cc8eb2e09e46c1410184b507661953b151c42055de291727a5791a`.
Its kernel Image SHA-256 is
`581bf38c702453e653fd617c5c1220585b0e6d5b8caac0b26d80345eaffcb396`.
The seed rootfs SHA-256 remains
`c96467177c788cbb23bbbba246dea37703654bd20cff782f6d11980879e3247c`.
The card now also contains the runtime persistence marker. See
[the verification manifest](../boards/evidence/2026-09-14-rk3588-silt-sd/verification.json)
for exact artifact identities and scope. Two fresh assemblies produced identical
image bytes.
