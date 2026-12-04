# RK3588 EL0 USB transport capability

## Scope

The `usb-service` boot profile launches initd and an EL0 `usbcheck` service from
an exact verified BootBundle. It uses the existing RK3588 USB2 xHCI backend through
a private kernel worker. Descriptor parsing and enumeration policy run at EL0.
This is an opt-in, RAM-only qualification profile, not a production Silt USB daemon.
It launches no filesystem service and performs no SD or USB storage writes.

The previous [transport checkpoint](rk3588-usb-transport.md) established the
private DMA rings, cache maintenance, control transfers and firmware handoff.
Those hardware limits remain: top blue Type-A port, USB2 root port 1, one device,
512-byte control requests, polling and firmware-provided clocks/PHY initialization.
USB3, hubs, hotplug, bulk transfers and Silt integration remain later work.
The opt-in [boot keyboard checkpoint](rk3588-usb-keyboard.md) extends this transport
with one polled interrupt-IN endpoint and EL0 HID reports.

## Authority and ABI

`ports/usb_abi.h` defines version 1, fixed-size request and result records. Object
tag 45 (`USB_HOST`), Device method 7 (`OPEN_USB`) and device class 5 (`USB`) append
to existing allocations. No existing published method or object number changes.

DeviceCatalog publishes a USB Device with zero IRQ and MMIO resources and no
DMA allocation interface. It supports QUERY and OPEN_USB only. Raw IRQ, MMIO,
DMA-domain, reset and removal requests return NOT_SUPPORTED. Opening the Device
requires catalog administration; opening a lease requires Device administration.

OPEN_USB consumes a validated `NevaDeviceResourceOpenV1` and returns an exclusive
lease immediately. Hardware startup completes asynchronously. The lease retains
the opening Process object and compares every RPC caller against that identity.
Neither PIDs nor client integers supply ownership. The worker independently retains
the owning ServiceDomain. Lease handles omit TRANSFER; inherited fork handles
cannot invoke the lease because the child's Process identity differs.

| Lease method | Required rights, in addition to RPC | Behavior |
| --- | --- | --- |
| QUERY | INSPECT | Copy a bounded result/state snapshot; never consume completion |
| SUBMIT | WRITE | Copy one versioned request into private kernel storage |
| RETIRE | ADMIN | Close admission and request asynchronous hardware retirement |

Requests carry a strictly increasing sequence starting at 1. There is one command
slot and one result slot. A second request cannot overwrite an opening, queued or
running operation. A valid next submission replaces the previous completed result;
QUERY is repeatable, including after copyout faults. Counters refuse overflow.
The lease generation is monotonic and old handles return STALE after replacement.
Generic SYS_RPC handle/rights lookup failures retain the existing `-1` ABI; a valid
lease invoked by a different Process returns ACCESS_DENIED.

Malformed ABI headers fail at submission. The worker passes a copied request to
the checked transport, which validates operation-specific lengths, unused fields,
root port, packet size and setup packet before any hardware command. Such semantic
errors are asynchronous completions. No ABI field can name physical RAM, MMIO,
a controller slot, endpoint context or ring pointer. No EL0 mapping aliases DMA.

## Lifetime and cancellation

`core/usb_service.c` owns static request/result storage. Its one kernel worker is
the only caller of the hardware transport in this profile. It saves its own EL1
continuation through the existing SVC sleep path between polls; it does not run a
busy idle loop. PID-based signal permission rejects targets without an EL0
address space, including for root; EL0 cannot stop or kill this worker. Hardware polling happens with no admission, scheduler or capability
lock held, and can be preempted independently of the EL0 owner.

ServiceDomain member exit calls `usb_service_domain_stopped()` from the existing
device teardown hook under the scheduler lock. That callback only marks
cancellation under a short IRQ-safe lock. It does not poll hardware, drop object
references or depend on resuming the dying process's kernel stack. Domain-wide
retirement is deliberate: even a forked member exiting retires the domain's lease.
Explicit RETIRE and destruction of the last lease handle use the same mechanism.
Copied/inherited handles retain the lease object until their last reference closes;
owner/domain death still cancels independently of those references.

Cancellation immediately prevents new admission and masks result data. An active
backend operation finishes its bounded wait, then the worker halts the controller
and discards its result. No replacement lease is admitted until that fence has
completed. RETIRED is the successful halt state; a request to retire is not itself
proof of retirement. A failed halt sets QUARANTINED and rejects all future opens
until system reset. DMA remains in permanently reserved kernel Image storage, even
if the EL0 address space, handles or domain have already been reaped.

Only the admission lock protects shared engine state. User copying, capability
registration, reference destruction and hardware calls happen outside it. The
worker never dereferences a lease object or a process's userspace buffer.

## Qualification profile and board loop

The dedicated manifest requests only console, DeviceCatalog and System access.
Initd permits no namespace port in this profile only when every service has an
empty root, no private temporary directory and no filesystem rules. The checker
has a two-process domain for its inherited-handle test. Normal profiles retain
their original service graphs and BootBundle artifact lists.

```sh
python3 tools/menuconfig.py --non-interactive \
  --platform orangepi-5-ultra --profile usb-service
meson compile -C build-rk3588-usb-service kernel-probe-image
build-rk3588/host-tools/bin/python tools/test_usb_serial.py \
  build-rk3588-usb-service/neva-Image --service --reset-after \
  --output build-rk3588-usb-service/qualification
```

Starting from a responsive qualification image, add `--reset-before`. Firmware
runs `usb start` then `usb stop`; the loader verifies both xHCI controllers halted,
transfers the compressed Image over UART, checks CRCs and boots it from RAM.
The profile's `h`/`r` monitor permits PSCI reset only while USB is quiescent.
It is the sole UART reader; this profile does not launch interactive rescue
after initd failure. This reset monitor is not enabled in Silt SD, whose reset needs a flush/shutdown
contract. A hung kernel still needs physical reset.

The checker exits with status 77 while an attach request is RUNNING. Initd restarts
it, and the replacement must reclaim the controller at a new generation. It then
checks actual signal-0/SIGSTOP/SIGKILL denial against the worker, invalid pointers,
raw-resource denial, inherited-handle identity, reduced
rights, stale leases, 600 no-op commands, 260 repeated descriptor reads, short
configuration input, last-handle close/reopen and a second enumeration. It reports
VID/PID and interface summaries parsed at EL0, then retires its lease before READY.

## Evidence

[Exact artifact identities and retained logs](../boards/evidence/2026-09-15-rk3588-usb-service/verification.json)
record two consecutive final-image runs on eight physical CPUs. The Image SHA-256
is `b8d786b9599d1e0d06446748fc598a0ab8405c21edcff0b60e2fca6580f1d0ba`.
Both runs identify keyboard `258a:002a`, a 59-byte configuration and two HID
interfaces (protocols 1 and 0, one endpoint each). Both reset and park automatically.

All 43 host tests pass for both profiles. ASan/UBSan pass for the USB capability
and process-signal tests. The common QEMU regressions pass 95 checks at SMP-1,
101 at SMP-4 and 109 at SMP-8 twice consecutively. All final acceptance runs follow
the kernel-worker signal exclusion added during review.

Host tests use the real handle
implementation and a fake backend paused during start, execution and halt to
exercise concurrent cancellation, close, allocation rollback and quarantine.
QEMU regression results test the ordinary kernel/service graph, not RK3588 USB
hardware. Physical evidence is required separately.
