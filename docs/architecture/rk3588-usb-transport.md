# RK3588 USB DMA transport and automated board loop

## Checkpoint

The subsequent [EL0 capability checkpoint](rk3588-usb-service.md) adds owner-bound
publication and service teardown. This page records the earlier privileged checkpoint.

The descriptor experiment committed as `14d592b` now has a separate checked
transport manager, an xHCI hardware backend, and a privileged client. The final
Image is physically qualified on the Orange Pi 5 Ultra with the same `258a:002a`
keyboard. The host can boot, test, inspect, reset and park the board without a
manual reset between successful runs.

This remains an **opt-in kernel-probe checkpoint**. It does not publish a USB
capability to EL0 or change production Silt's DeviceCatalog, SD driver or rootfs.
The owner/generation interface is an internal C contract, not a syscall ABI or a
substitute for capability authentication. A future binding must derive owner
identity from a retained process/service capability, never a user-supplied number.

[Exact artifacts and retained evidence](../boards/evidence/2026-09-15-rk3588-usb-transport/verification.json)
identify the tested source and Image. See the
[earlier checkpoint](rk3588-usb-probe.md) for firmware register discovery and VBUS
handoff evidence.

## Request and memory boundary

`ports/usb_transport.h` defines bounded requests and pointer-free results.
`core/usb_transport.c` implements admission, snapshots, generation checks and
retirement. `adapters/rk3588_usb_transport.c` owns the registers, contexts, command,
event and transfer rings, scratchpads and transfer buffer. `core/usb_probe.c`
implements descriptor interpretation and the diagnostic client.

Operations are no-op, attach root port 1, update EP0 packet size, and control
transfer. A control request contains the USB setup fields and at most 512 inline
bytes. It cannot specify a DMA address, raw TRB, ring/context pointer, MMIO access,
hardware slot or endpoint index. SET_ADDRESS is rejected because the hardware
Address Device operation owns that state. Reserved/unused fields, excessive
lengths, unsupported ports and invalid packet sizes fail before backend admission.

The backend constructs all DMA structures from private addresses. Buffers are
page-aligned, permanently reserved in the Image, and checked against the
controller's 32-bit address limit. Cache ownership uses clean-to-PoC publication
and invalidation of device-written output. The transfer ring now supports repeated
requests and wraparound. Control IN short packets are accepted only after the
status stage completes. Result copying excludes unused bytes and OUT payloads.

One request may execute at a time. The manager holds its IRQ-safe lock only for
state transitions and result publication, never while polling hardware.

| State/event | Result |
| --- | --- |
| Another owner attempts an operation | ACCESS_DENIED; no backend access |
| A retired generation is used | STALE; no backend access |
| A second open/request overlaps an active operation | BUSY |
| Retirement during startup or an active request | Admission revoked immediately; WOULD_BLOCK while the active operation owns deferred stop |
| Cancellation completes | Controller halted; partial result discarded; CANCELLED |
| Backend error or invalid completion length | Controller halted before IDLE/reopen; caller result unchanged |
| Halt fails | QUARANTINED permanently until system reset; DMA storage retained |
| Generation reaches its maximum | New leases refused; no wrap or token alias |

Callers must observe IDLE before considering retirement complete. This contract
has host coverage for concurrent retirement, but it is not yet wired into EL0
process death, handle revocation or ServiceDomain teardown. Static reservation
also means failed DMA shutdown cannot turn into freed-memory DMA in this probe.

## Automated boot, reset and parking

The diagnostic's `h` command advertises reset support; `r` invokes PSCI
SYSTEM_RESET through the DTB-selected conduit. Only kernel-probe exposes this
command. It has no running filesystem service to flush. A production Silt reboot
command must first coordinate filesystem and device shutdown.

```sh
python3 tools/menuconfig.py --non-interactive \
  --platform orangepi-5-ultra --profile kernel-probe --usb-probe
meson compile -C build-rk3588-usb kernel-probe-image

# Starting at U-Boot: transfer, qualify, inspect twice, reset and park.
build-rk3588/host-tools/bin/python tools/test_usb_serial.py \
  build-rk3588-usb/neva-Image --transport --inspect --reset-after \
  --output build-rk3588-usb/run

# Starting in a responsive new kernel-probe: add --reset-before to that command.
# Or just reset and park without loading anything:
build-rk3588/host-tools/bin/python tools/board_reset.py \
  --output build-rk3588-usb/reset.log
```

`board_reset.py --source uboot` starts with U-Boot's own reset command instead.
The host waits for the real autoboot countdown, sends Ctrl-C, then requires a
fresh U-Boot banner, prompt, and `NEVA_BOARD_PARKED` command round trip. It does not
save firmware environment variables. The serial port is released on exit.

Software reset requires a responsive diagnostic. It cannot recover a hung CPU,
inaccessible UART or a firmware failure; those still need a hardware reset path.
The SD image and SPI firmware remain unchanged.

## First inspection tool

The running diagnostic accepts `i` for inspection. The host client emits JSON and
retains raw UART evidence:

```sh
# Load without --reset-after to leave the diagnostic running, then:
build-rk3588/host-tools/bin/python tools/usb_inspect_serial.py \
  --output build-rk3588-usb/inspection
```

It reports VID/PID, USB version, speed, device class, configuration number/length,
and each interface's number, alternate setting, class, subclass, protocol and
endpoint count. Each invocation obtains a new lease and retires it after reading
descriptors. It does not issue storage commands or configure HID endpoints.
This is a UART diagnostic tool, not a Silt `lsusb` executable. Only the top blue
connector's USB2 path and the stated keyboard are physically qualified.

## Validation

The final hardware test performs:

- Eight-CPU kernel/PMM/scheduler checks and 600 correlated xHCI command completions.
- Rejection of wrong owners, unsupported requests, oversize payloads, invalid EP0
  packet sizes and client SET_ADDRESS before hardware access.
- Descriptor reads, a short 512-byte configuration request returning 59 bytes,
  a no-data SET_CONFIGURATION(0), and 260 repeated device-descriptor reads across
  transfer-ring boundaries.
- Explicit retirement/reopen with stale-generation rejection, then a real stall
  from an unsupported descriptor request, DMA halt, and successful fresh-lease
  recovery. The qualification sequence completes 876 successful requests.
- Two matching inspection responses, PSCI reset and automatic prompt parking.

All 42 native host tests pass. The transport tests cover snapshots, bounds,
unchanged output on failure, concurrent revocation during start/execute/stop,
generation exhaustion and failed-halt quarantine. AddressSanitizer/UBSan also
pass; leak detection is disabled because the host sandbox uses ptrace (these tests
allocate no DMA heap storage). Eight-CPU QEMU probes test PSCI reset from both
EL1 and EL2 with USB disabled; they are not RK3588 USB emulation.

No real hardware test injects a failed controller halt or an owner dying mid-DMA;
those paths currently have host-model coverage. Control OUT with a data stage,
low/high-speed devices, other ports, hubs, SuperSpeed and interrupt/bulk endpoints
remain unqualified. Firmware still supplies PHY tuning, bus clocks and pin mux.

The next production step is owner-bound capability publication and retirement
integration, followed by an EL0 inspection service/Silt command and HID input.
Protocol parsing should remain outside the hardware adapter. Raw xHCI MMIO or
client-selected DMA addresses must not bypass the checked transport.

## References

- [Arm Trusted Firmware PSCI function IDs](https://github.com/ARM-software/arm-trusted-firmware/blob/master/include/lib/psci/psci.h): SYSTEM_RESET `0x84000009`.
- [U-Boot autoboot handling](https://github.com/u-boot/u-boot/blob/master/common/autoboot.c): countdown and stop input.
- [xHCI and board references](rk3588-usb-probe.md#primary-references): register layouts, control transfers and firmware handoff.
