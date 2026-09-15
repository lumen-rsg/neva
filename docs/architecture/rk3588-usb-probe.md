# RK3588 USB descriptor checkpoint

This records the initial experiment committed as `14d592b`. The current
[DMA transport, inspection client and reset automation](rk3588-usb-transport.md)
supersede its one-shot implementation and reproduction commands.

## Accepted scope

The optional `usb_probe=true` experiment on `kernel-probe` has physically read
USB device and configuration descriptors from a keyboard on the Orange Pi 5 Ultra.
It runs in EL1 with polling and is **excluded from production Silt**. No USB
capability or service is published to EL0. The SD installation is unchanged.

The tested connector is the **top blue USB3 Type-A port**, also used for rkdevtool.
Its USB2 path is xHCI `0xfc000000`, root port 1. The attached SINO WEALTH keyboard
is `258a:002a`, full-speed (12 Mbps), with a 59-byte configuration and two HID
interfaces. Interface 0 reports boot keyboard class/subclass/protocol `3/1/1`;
interface 1 reports `3/0/0`. Both advertise one endpoint. The probe does not issue
SET_CONFIGURATION or read interrupt endpoints, so this is not keyboard input in Silt.

[Verification and checksums](../boards/evidence/2026-09-15-rk3588-usb-probe/verification.json)
and the [final UART log](../boards/evidence/2026-09-15-rk3588-usb-probe/hardware-final.log)
record the physical result. The tested Image is 1,413,240 bytes, reserves 2,994,176
bytes, and has SHA-256:

```text
8efd57e2963448056183f9bc0e920519626308e232bc94d19910100adee27f2a
```

## Build and reproduce

```sh
python3 tools/menuconfig.py --non-interactive \
  --platform orangepi-5-ultra --profile kernel-probe --usb-probe
meson compile -C build-rk3588-usb kernel-probe-image
```

The interactive menu also exposes the USB toggle. Meson rejects enabling it on
another platform or profile. Use `--no-usb-probe` to turn it off when reconfiguring
an existing directory.

Connect only the keyboard to that port. Park the board at the SPI U-Boot prompt
and release the serial terminal. The Python interpreter needs `pyserial`; the host
needs `sb` from lrzsz. For the existing local serial environment:

```sh
build-rk3588/host-tools/bin/python tools/test_usb_serial.py \
  build-rk3588-usb/neva-Image --output build-rk3588-usb/hardware-check
```

The loader prepares USB using firmware, stops it, verifies both xHCI controllers
are halted, transfers gzip data into RAM, verifies compressed and decompressed
CRCs, copies the control FDT and calls `booti`. It does not write SD, USB storage,
SPI flash or persistent firmware variables. A hardware reset is needed afterward
because this diagnostic has no reset command. `h` still prints kernel status.

## Firmware handoff and implementation

Live firmware enumeration exposed xHCI at `0xfc000000` and `0xfc400000`, plus the
EHCI/OHCI buses. The keyboard mapped to the first xHCI. Its capabilities report
xHCI 1.10, 64-byte contexts, one scratchpad page and 32-bit DMA addresses.

Firmware shutdown does more than halt DMA: it selects DWC3 device mode, suspends
the USB2 PHY, and disables VBUS on GPIO4 B1. The first Image passed all 600 no-op
commands but timed out with PORTSC `0x2a0` (disconnected). The retained firmware
comparison shows GPIO4 DR changing from `0x200` to `0`, and PHY line status becoming
zero. Restoring VBUS resolved the failure.

`adapters/rk3588_usb_probe.c` owns the hardware experiment. It requires halted
firmware rings and the observed GPIO v2/output configuration, restores port power,
USB2 PHY clock/suspend and DWC3 host mode, then resets xHCI. Only the controller,
PHY GRF and GPIO4 ranges are mapped for this opt-in profile. No PHY tuning, bus
clock, reset-domain or pin-mux initialization from a cold state is claimed.

All DMA memory is statically reserved in the Image, page-aligned and below 4 GiB.
Command rings, event rings, contexts, descriptor data and scratchpads do not share
cache lines between CPU-written and device-written objects. CPU publication cleans
to PoC before doorbells; device-owned output is invalidated before CPU access.
TRB cycle ownership, physical completion pointers, event types, slot/endpoint IDs,
completion codes and exact transfer lengths are checked. Waits have monotonic
counter deadlines; the controller is halted on success or failure. Reserved DMA
pages are never freed, even if halt fails. After successful halt, the saved VBUS,
PHY and DWC3 electrical state is restored.

The one-shot sequence is:

1. Reset and configure owned DCBAA, scratchpad, command and event rings.
2. Complete 600 correlated no-op commands, crossing command Link TRB and event
   ring cycle boundaries twice.
3. Debounce/reset USB2 port 1, enable a slot, address the direct device and create
   EP0. Read the first eight descriptor bytes and evaluate EP0 if its full-speed
   packet size differs from the initial eight bytes.
4. Read the complete 18-byte device descriptor, then the configuration header
   and bounded complete configuration. `core/usb_descriptor.c` checks record
   lengths, interface/alternate identities, endpoint counts and duplicate endpoints.
5. Disable the slot, halt the controller, restore the electrical state and return
   to the ordinary eight-CPU kernel probe console.

The parser accepts at most 512 configuration bytes and eight interface/alternate
records. Short transfers, stalls, malformed descriptors and unsupported bounds
end the experiment; general retry/recovery is not implemented. No hub topology,
SuperSpeed enumeration, other connector, hotplug service or storage transfer is
qualified. Only the stated full-speed keyboard has been tested physically.

## Validation and next boundary

- Physical board: eight CPUs and 16 scheduler/PMM workers; 600 command completions;
  device/configuration descriptors; disabled slot and halted controller; live UART.
- Native tests: all 41 passed, including malformed/truncated USB descriptors,
  alternate settings, duplicate endpoints and unchanged output on parser failure.
- Parser AddressSanitizer/UBSan run passed. Leak detection was disabled because
  the host sandbox uses ptrace; the parser makes no heap allocations.
- QEMU: eight-CPU EL2 kernel probe with 4 GiB passed with USB disabled. This checks
  the existing kernel profile, not RK3588 USB emulation.

The next production step is a constrained xHCI DMA transport resource with
validated queue/context addresses, cache synchronization and quiesce/revocation.
Simply passing raw xHCI MMIO plus a RAM buffer to EL0 would permit arbitrary DMA
addresses in controller-owned structures. That would bypass process isolation.
USB enumeration and HID policy should move to an EL0 service behind the mediated
transport. HID boot-protocol reports and their route into Silt input can then be
qualified separately. See the temporary entry in the
[kernel service-boundary ledger](kernel-model.md#enforced-service-boundary-ledger).

## Primary references

Consulted upstream definitions on 2026-09-15 and checked their board-specific
claims against live firmware registers. These moving upstream URLs are references;
the retained Image hash and UART logs identify the tested implementation.

- [Linux Orange Pi 5 Ultra DTS](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3588-orangepi-5-ultra.dts): GPIO4 B1 VBUS and board identity.
- [Linux RK3588 base DTS](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3588-base.dtsi): controller, PHY GRF and GPIO register ranges.
- [Linux USB2 PHY definitions](https://github.com/torvalds/linux/blob/master/drivers/phy/rockchip/phy-rockchip-inno-usb2.c): RK3588 suspend/480 MHz output fields.
- [U-Boot xHCI definitions](https://github.com/u-boot/u-boot/blob/master/include/usb/xhci.h): capability, context, TRB, PORTSC and completion layouts.
- [U-Boot xHCI ring handling](https://github.com/u-boot/u-boot/blob/master/drivers/usb/host/xhci-ring.c): ownership, cache synchronization and control-transfer reference.
- [U-Boot DWC3 lifecycle](https://github.com/u-boot/u-boot/blob/master/drivers/usb/dwc3/dwc3-generic.c): controller retirement, VBUS and PHY shutdown.
- [U-Boot Rockchip GPIO](https://github.com/u-boot/u-boot/blob/master/drivers/gpio/rk_gpio.c): masked GPIO v2 writes.
