# RK3588 EL0 boot keyboard checkpoint

This extends the [owner-bound USB transport](rk3588-usb-service.md) with one
polled USB interrupt-IN endpoint and an EL0 HID boot keyboard reader. It remains
an opt-in RAM diagnostic. Silt console input, an input service, LEDs, typematic,
layout selection, mouse reports, hubs, USB3 and hotplug recovery are later work.
USB interrupt endpoints describe the USB transfer type; controller events are
still polled with xHCI interrupt delivery disabled.

## Transport contract

V1 request/result sizes and existing operation numbers are unchanged. Two
operations append to the USB capability ABI:

| Operation | Input fields | Result |
| --- | --- | --- |
| INTERRUPT_CONFIGURE (5) | `index`: IN address 0x81..0x8f; `packet_size`: 1..64; `value`: bInterval 1..255 frames | Configures one low/full-speed endpoint |
| INTERRUPT_POLL (6) | `length`: exactly the configured packet size | Inline input; zero bytes means no report |

All unused fields must be zero. Low-speed packets are limited to 8 bytes;
high-speed configuration is rejected before calling hardware. Configuration
requires an attached device and is allowed once per lease. After configuration,
only POLL is admitted. EL0 completes SET_CONFIGURATION and HID class requests
before configuring the endpoint. No caller can provide an xHCI context, slot,
TRB, DMA address or endpoint ring pointer.

The backend builds its own interrupt-IN endpoint context, rounding the full/low
speed frame interval down to a power of two in microframes. Slot Context Entries
names the highest active endpoint. The endpoint has a 16-TRB ring (15 Normal TRBs
plus its cycle-toggling Link TRB), separate from EP0, and a separate page of private
input DMA. One outstanding transfer is sufficient for this bounded reader.

POLL queues a Normal TRB only when none is pending, then consumes a bounded
number of event-ring entries. An empty event ring is a successful idle result;
it does not halt USB or return DMA ownership. A later poll resumes the same
transfer. A completion must match slot, endpoint ID and the exact pending TRB,
with Success or Short Packet and a bounded residual, before cache invalidation
and copying input. Reuse happens only after this completion. Device errors and
disconnect events fail through the existing halt/quarantine path.

Lease retirement, last-handle close and domain death halt the entire controller,
including an idle armed endpoint. A replacement remains blocked until that
fence completes. Failed halt retains permanently reserved DMA and quarantines
all future opens. The kernel worker remains the sole hardware owner and does
not hold service/admission locks across hardware calls.

## EL0 policy

The descriptor selector validates the full configuration before selecting exactly
one default-alternate HID boot keyboard with one interrupt-IN endpoint. It rejects
ambiguous keyboards, non-boot interfaces, OUT/bulk endpoints, invalid intervals,
unsupported packet sizes and high-bandwidth encodings. Enumeration, device
SET_CONFIGURATION, SET_PROTOCOL(boot), SET_IDLE and report interpretation live
in EL0.

The eight-byte report parser emits modifier transitions and key releases/presses.
Repeated reports do not repeat key-down events. Truncated, reserved-byte,
duplicate-key and rollover/error reports leave the previous state and output
unchanged. The diagnostic's small US ASCII mapping supports letters, digits,
Shift, space, Enter, Backspace and Tab. Ctrl/Alt/GUI combinations remain usage
events rather than text. This is not a general HID report-descriptor interpreter.

## Running the checkpoint

```sh
python3 tools/setup_meson.py build-rk3588-usb-hid -- \
  -Dplatform=orangepi-5-ultra -Dboot_profile=usb-service -Dusb_hid_test=true
meson compile -C build-rk3588-usb-hid kernel-probe-image
build-rk3588/host-tools/bin/python tools/test_usb_serial.py \
  build-rk3588-usb-hid/neva-Image --service --hid --reset-after \
  --output build-rk3588-usb-hid/qualification
```

Use `--reset-before` only when a responsive RAM diagnostic is already running.
Keep the keyboard in the top blue Type-A port. Firmware initializes USB then
halts its controllers before the CRC-verified RAM transfer. SD is never written.
The ordinary `usb-service` profile keeps its previous noninteractive checks;
`usb_hid_test` is rejected with other boot profiles.

The checker first runs the existing owner-death/rights/descriptor tests. It then
performs 1,000 interrupt polls, verifies idle without retirement, and retires with
a transfer armed. After close/reopen and another enumeration, it waits for
`NevaNeva` followed by Enter, with Shift for both capitals and all keys released.
At least 16 received reports are required to cross the interrupt ring's Link TRB.
It retires USB before reporting qualification and permitting automatic PSCI reset.

The first stress experiment requested periodic reports using SET_IDLE(1). This
keyboard produced no reports during 10,000 idle polls; that experiment does not
establish whether its idle setting is honored. It was replaced by the real typing
check. A previous startup-deadline failure demonstrated controller halt on service
exit. Initd READY is now sent before the longer HID qualification, not treated as
proof that keyboard input passed.

## Verification status

Host coverage includes invalid endpoint requests, no-event polls, zeroed result
tails, cancellation with pending DMA, delayed halt blocking replacement, parser
rollback, rollover, duplicate keys, modifiers and key transitions. All 44 host
tests and USB transport/service/keyboard ASan+UBSan checks pass. Ordinary QEMU
regressions pass SMP-1 (95), SMP-4 (101), and two SMP-8 runs (109 each); these do
not exercise RK3588 USB hardware.

Physical interrupt input and ring-wrap acceptance remains pending the typing
check. The current board run has passed idle polling and armed retirement/reopen.

## Primary references

- [USB-IF HID 1.11, boot keyboard and class requests](https://www.usb.org/sites/default/files/hid1_11.pdf)
- [Linux xHCI endpoint context and interval setup](https://github.com/torvalds/linux/blob/master/drivers/usb/host/xhci-mem.c)

These informed the protocol/context implementation. No Linux or U-Boot driver
source was copied into Neva.
