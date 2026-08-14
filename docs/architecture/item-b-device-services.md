# Item B Device-Service Boundary

Status: B7 closed on 2026-08-14

Audit source: `AUDIT.md`, architectural roadmap Item B

ABI sources: `ports/device_abi.h`, `ports/device_service.h`

## Ownership boundary

Normal-runtime VirtIO network, GPU, keyboard, and mouse ownership belongs to
supervised EL0 processes. EL1 discovers transports and exposes typed
`DeviceCatalog`, `Device`, `Irq`, `MmioRegion`, `DmaDomain`, and `DmaBuffer`
objects. It does not negotiate device features, construct queues, parse input,
compose pixels, or process packets for those devices.

The accepted device-side EL1 responsibilities are capability validation, MMIO
fault mediation, bounded DMA allocation/mapping, IRQ delivery, generation
tracking, and synchronous reset when the owning service domain stops. The early
PL011 console and panic path remain the explicit bootstrap/recovery exception.

The production owners are:

| Device or protocol | EL0 owner | Consumer boundary |
| --- | --- | --- |
| VirtIO network queues | `netd.service` | `net.driver` stable remote plus packet ring |
| IPv4/ARP/UDP/TCP/DHCP | `tcpip.service` | network service endpoint |
| VirtIO GPU control queue | `compositor.service` | compositor surface protocol |
| VirtIO keyboard and mouse queues | `compositor.service` | compositor input routing |

`netd` and `compositord` have `Root=empty`. Their unit manifests explicitly name
the console, system clock, and device catalog capabilities they retain. No
framebuffer, input, network, compatibility VFS, or ambient nameserver handle is
injected.

## Resource and lifecycle contract

A driver opens a catalog entry by immutable device identity and catalog
generation. Every resource open names the current reset generation. MMIO and DMA
mappings become stale after reset or removal.

Before programming a queue, the driver must:

1. bind the device IRQ to an event with `MASK_ON_DELIVERY`;
2. create a bounded DMA domain and allocate only its declared buffers;
3. validate the transport identity/version and negotiate supported features;
4. program descriptor, available, and used-ring addresses; and
5. publish `DRIVER_OK` only after the complete queue is visible.

The IRQ binding records the owning service domain. Domain teardown masks the IRQ,
retires the event, resets the device, increments generations, and invalidates its
MMIO/DMA objects before frames can be reclaimed. A replacement process must open
fresh resources and reconstruct every queue; it cannot reuse the predecessor's
mapping, generation, or descriptor state.

## Network packet-ring ABI

`NEVA_NET_DRIVER_INTERFACE_ID` is a stable service interface with `QUERY`,
`OPEN_RING`, `KICK`, and `CLOSE`. `OPEN_RING` transfers exactly one 64 KiB shared
region and one event capability. The region contains a v1 header, two arrays of
16 fixed-size descriptors, and separate 1,536-byte TX/RX slots. Packets are
bounded to 1,514 bytes.

Producer and consumer counters are unsigned monotonic counters whose difference
must not exceed 16. The driver snapshots and validates the complete descriptor
before touching packet bytes: expected slot offset, length, direction flag,
reserved fields, and ring generation. Invalid headers, counters, descriptors, or
offsets return `INVALID_ARGUMENT`; they never reach device DMA. Completion status
and generation are written before publishing the consumer counter. RX publication
signals the transferred event.

The stable `net.driver` remote survives service death, but the shared mapping
does not. Initd restarts `netd`, then restarts `tcpipd`; the consumer opens a new
ring against the new driver generation. Peer death releases transferred handles
and all process mappings.

## Compositor and input queues

Compositord opens one display and up to two input catalog entries. It owns a
bounded GPU control queue, at most two 1 MiB framebuffer DMA chunks, and one
16-entry event queue per input device. Virtqueue available rings follow the
legacy-required descriptor-table offset and used rings are page aligned, which
also remains valid for modern MMIO transports.

The GPU mode is capped at 800x600x32 so the complete scanout backing fits the
declared DMA budget. A compositor frame copies the shared software framebuffer
into the DMA backing, sends `TRANSFER_TO_HOST_2D`, then `RESOURCE_FLUSH`. Input
descriptors accept only exact `NevaInputEvent` records and are recycled after
consumption. Both GPU and input IRQs are bound to the compositor domain so a
crash triggers the same reset and stale-resource contract as network/storage.

## B7 acceptance evidence

`b7-device-test` boots QEMU with four storage devices, VirtIO mouse/keyboard/GPU,
and VirtIO net. It checks EL1 cutover, the EL0 drivers, a deliberately corrupted
packet-ring header, post-crash queue reconstruction, a complete compositor
flush, DHCP packet submission, and a QEMU-monitor-injected keyboard event. The
gate passes at 1, 4, and 8 vCPUs.

The post-restart QEMU-relative counter samples from the closing run were:

| vCPUs | network DHCP send | compositor frame/flush | input dequeue |
| ---: | ---: | ---: | ---: |
| 1 | 64,230 | 52,511 | 7,765 |
| 4 | 88,675 | 47,198 | 8,742 |
| 8 | 368,030 | 74,243 | 11,336 |

These are architectural-counter ticks under QEMU, not physical-hardware latency
claims or a statistically controlled performance benchmark. This repository has
no supported physical ARM64 device profile for these VirtIO GPU/input/network
resources, so the conditional hardware gate is not applicable to B7.

B7 removes the old normal-runtime EL1 GPU, input, framebuffer-console, and network
objects from the production kernel source set. B8 remains the next open Item B
milestone; the transitional storage/filesystem/nameserver removal belongs to B9.
