// Bounded EL1 experiment: direct USB2 device enumeration on the top blue port.
// This is deliberately excluded from production Silt and grants no EL0 DMA.
#include "usb_probe.h"
#include "usb_descriptor.h"
#include "kernel_address.h"
#include "timekeeping.h"
#include "debug.h"

#define XHCI_BASE 0xfc000000UL
#define XHCI_BYTES 0x10000U
#define PHY_GRF 0xfd5d0000UL
#define GPIO4_BASE 0xfec50000UL
#define VBUS_BIT (1U << 9)
#define TRBS 256U
#define TYPE(n) ((uint32_t)(n) << 10)
#define CYCLE 1U
#define IOC (1U << 5)
#define MAX_SCRATCH 8U

typedef struct { uint64_t parameter; uint32_t status, control; } Trb;
_Static_assert(sizeof(Trb) == 16, "xHCI TRB size");

// Separate pages prevent CPU-written data sharing cache lines with DMA output.
// These Image pages are permanently reserved, including after a failed halt.
static struct {
    _Alignas(4096) Trb commands[TRBS];
    _Alignas(4096) Trb events[TRBS];
    _Alignas(4096) Trb transfers[TRBS];
    _Alignas(4096) uint64_t dcbaa[256];
    _Alignas(4096) uint64_t erst[2];
    _Alignas(4096) uint8_t input[4096];
    _Alignas(4096) uint8_t output[4096];
    _Alignas(4096) uint8_t data[4096];
    _Alignas(4096) uint64_t scratch_array[MAX_SCRATCH];
    _Alignas(4096) uint8_t scratch[MAX_SCRATCH][4096];
} g_dma;

static const UsbProbeRange g_ranges[] = {
    {XHCI_BASE, XHCI_BYTES}, {PHY_GRF, 4096}, {GPIO4_BASE, 4096},
};
static uint32_t g_op, g_doorbell, g_ir, g_context_bytes;
static unsigned g_command_next, g_command_cycle, g_event_next, g_event_cycle, g_transfer_next;
static uint32_t g_slot;
static size_t g_cache_line;
static int g_started;
static uint32_t g_saved_vbus, g_saved_phy_clock, g_saved_phy_suspend, g_saved_gctl, g_saved_usb2;

const UsbProbeRange* usb_probe_ranges(size_t* count) {
    *count = sizeof(g_ranges) / sizeof(g_ranges[0]);
    return g_ranges;
}

static uint32_t read32(uintptr_t physical) {
    uint32_t value = *(volatile uint32_t*)mmio_to_kernel(physical);
    __asm__ volatile("dmb oshld" ::: "memory");
    return value;
}

static void write32(uintptr_t physical, uint32_t value) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *(volatile uint32_t*)mmio_to_kernel(physical) = value;
    __asm__ volatile("dsb oshst" ::: "memory");
}

static uint32_t reg_read(uint32_t offset) { return read32(XHCI_BASE + offset); }
static void reg_write(uint32_t offset, uint32_t value) { write32(XHCI_BASE + offset, value); }

static void reg_write64(uint32_t offset, uint64_t value) {
    reg_write(offset, (uint32_t)value);
    reg_write(offset + 4, (uint32_t)(value >> 32));
}

static uint64_t dma_address(const void* p) { return kernel_image_to_physical(p); }

static void clean(const void* p, size_t bytes) {
    uintptr_t end = (uintptr_t)p + bytes;
    for (uintptr_t a = (uintptr_t)p & ~(g_cache_line - 1); a < end; a += g_cache_line)
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void invalidate(const void* p, size_t bytes) {
    uintptr_t end = (uintptr_t)p + bytes;
    for (uintptr_t a = (uintptr_t)p & ~(g_cache_line - 1); a < end; a += g_cache_line)
        __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void delay_ms(uint32_t ms) {
    uint64_t deadline = timekeeping_deadline_after_ms(ms);
    while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), deadline))
        __asm__ volatile("yield");
}

static int wait_bits(uint32_t offset, uint32_t mask, uint32_t wanted, uint32_t ms) {
    uint64_t deadline = timekeeping_deadline_after_ms(ms);
    do {
        if ((reg_read(offset) & mask) == wanted) return 0;
        __asm__ volatile("yield");
    } while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), deadline));
    LOG_INFO_X("USB_PROBE: wait offset=", offset);
    LOG_INFO_X("USB_PROBE: wait value=", reg_read(offset));
    return -1;
}

static int halt(void) {
    reg_write(g_op, reg_read(g_op) & ~((1U << 0) | (1U << 2)));
    return wait_bits(g_op + 4, 1, 1, 1000);
}

static int next_event(Trb* out, uint64_t deadline) {
    do {
        volatile Trb* source = &g_dma.events[g_event_next];
        invalidate((const void*)source, sizeof(*source));
        uint32_t control = source->control;
        if ((control & CYCLE) == g_event_cycle) {
            __asm__ volatile("dmb oshld" ::: "memory");
            *out = (Trb){source->parameter, source->status, control};
            if (++g_event_next == TRBS) { g_event_next = 0; g_event_cycle ^= CYCLE; }
            reg_write64(g_ir + 24, dma_address(&g_dma.events[g_event_next]) | (1U << 3));
            return 0;
        }
        if (reg_read(g_op + 4) & ((1U << 2) | (1U << 12))) return -1;
        __asm__ volatile("yield");
    } while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), deadline));
    LOG_INFO_X("USB_PROBE: event timeout status=", reg_read(g_op + 4));
    return -1;
}

static int command(uint32_t type, uint64_t parameter, uint32_t slot, Trb* completion) {
    if (g_command_next == TRBS - 1) {
        Trb* link = &g_dma.commands[g_command_next];
        *link = (Trb){dma_address(g_dma.commands), 0, TYPE(6) | 2U | g_command_cycle};
        clean(link, sizeof(*link));
        g_command_next = 0;
        g_command_cycle ^= CYCLE;
    }
    Trb* entry = &g_dma.commands[g_command_next++];
    uint32_t control = TYPE(type) | (slot << 24) | g_command_cycle;
    *entry = (Trb){parameter, 0, control ^ CYCLE};
    clean(entry, sizeof(*entry));
    entry->control = control;
    clean(entry, sizeof(*entry));
    reg_write(g_doorbell, 0);
    uint64_t deadline = timekeeping_deadline_after_ms(2000);
    while (!next_event(completion, deadline)) {
        uint32_t event_type = (completion->control >> 10) & 63;
        if (event_type == 34) continue; // Asynchronous root-port change.
        if (event_type != 33 || completion->parameter != dma_address(entry)
            || (slot && (completion->control >> 24) != slot)
            || (completion->status >> 24) != 1) {
            LOG_INFO_X("USB_PROBE: command event status=", completion->status);
            LOG_INFO_X("USB_PROBE: command event control=", completion->control);
            return -1;
        }
        return 0;
    }
    return -1;
}

// Only exact-length descriptor reads are accepted. Short/stall/error events fail
// this experiment and halt the controller before any buffer is reused.
static int descriptor(uint8_t type, uint16_t length) {
    if (!length || length > USB_PROBE_CONFIG_MAX || g_transfer_next > TRBS - 4) return -1;
    for (size_t i = 0; i < sizeof(g_dma.data); i++) g_dma.data[i] = 0;
    clean(g_dma.data, sizeof(g_dma.data));
    Trb* t = &g_dma.transfers[g_transfer_next];
    uint64_t setup = 0x80U | (6UL << 8) | ((uint64_t)type << 24) | ((uint64_t)length << 48);
    t[0] = (Trb){setup, 8, TYPE(2) | (1U << 6) | (3U << 16)};
    t[1] = (Trb){dma_address(g_dma.data), length, TYPE(3) | (1U << 16) | (1U << 2) | CYCLE};
    t[2] = (Trb){0, 0, TYPE(4) | IOC | CYCLE};
    clean(t, 3 * sizeof(*t));
    t[0].control |= CYCLE;
    clean(t, sizeof(*t));
    g_transfer_next += 3;
    reg_write(g_doorbell + 4 * g_slot, 1); // Default control endpoint DCI=1.
    uint64_t deadline = timekeeping_deadline_after_ms(2000);
    Trb event;
    while (!next_event(&event, deadline)) {
        if (((event.control >> 10) & 63) == 34) continue;
        if (((event.control >> 10) & 63) != 32 || (event.control >> 24) != g_slot
            || ((event.control >> 16) & 31) != 1 || event.parameter != dma_address(&t[2])
            || (event.status >> 24) != 1 || (event.status & 0xffffff)) {
            LOG_INFO_X("USB_PROBE: transfer event status=", event.status);
            LOG_INFO_X("USB_PROBE: transfer event control=", event.control);
            return -1;
        }
        invalidate(g_dma.data, sizeof(g_dma.data));
        return 0;
    }
    return -1;
}

static int enumerate(void) {
    uint32_t port = g_op + 0x400; // Measured top blue connector: USB2 root port 1.
    reg_write(port, (reg_read(port) & 0x0e00c3e0U) | (1U << 9));
    if (wait_bits(port, 1, 1, 2000)) return -1;
    delay_ms(100); // USB attach debounce before reset.
    reg_write(port, (reg_read(port) & 0x0e00c3e0U) | (1U << 4));
    if (wait_bits(port, (1U << 4) | 3, 3, 1000)) return -1;
    delay_ms(10);
    uint32_t state = reg_read(port);
    uint32_t speed = (state >> 10) & 15;
    LOG_INFO_X("USB_PROBE: port 1 enabled=", state);
    LOG_INFO_U("USB_PROBE: speed id=", speed);
    if (speed < 1 || speed > 3) return -1; // Direct USB2 only; no hub/USB3 contexts.
    reg_write(port, (state & 0x0e00c3e0U) | (state & 0x00fe0000U));
    Trb event;
    if (command(9, 0, 0, &event)) return -1;
    g_slot = event.control >> 24;
    if (!g_slot || g_slot > 8) return -1;
    g_dma.dcbaa[g_slot] = dma_address(g_dma.output);
    clean(g_dma.dcbaa, sizeof(g_dma.dcbaa));
    uint32_t* input = (uint32_t*)g_dma.input;
    uint32_t* slot = (uint32_t*)(g_dma.input + g_context_bytes);
    uint32_t* ep0 = (uint32_t*)(g_dma.input + 2 * g_context_bytes);
    input[1] = 3; // Add slot and EP0.
    slot[0] = (speed << 20) | (1U << 27);
    slot[1] = 1U << 16;
    uint32_t packet = speed == 3 ? 64 : 8;
    ep0[1] = (packet << 16) | (4U << 3) | (3U << 1);
    uint64_t dequeue = dma_address(g_dma.transfers) | CYCLE;
    ep0[2] = (uint32_t)dequeue;
    ep0[3] = (uint32_t)(dequeue >> 32);
    ep0[4] = 8;
    clean(g_dma.input, sizeof(g_dma.input));
    if (command(11, dma_address(g_dma.input), g_slot, &event)) return -1;
    LOG_INFO_U("USB_PROBE: addressed slot=", g_slot);
    if (descriptor(1, 8) || g_dma.data[0] != 18 || g_dma.data[1] != 1) return -1;
    uint32_t actual_packet = g_dma.data[7];
    if (actual_packet != 8 && actual_packet != 16 && actual_packet != 32 && actual_packet != 64)
        return -1;
    if ((speed == 2 && actual_packet != 8) || (speed == 3 && actual_packet != 64)) return -1;
    if (actual_packet != packet) {
        invalidate(g_dma.output, sizeof(g_dma.output));
        const uint32_t* out_ep = (const uint32_t*)(g_dma.output + g_context_bytes);
        for (size_t i = 0; i < g_context_bytes / 4; i++) ep0[i] = out_ep[i];
        input[1] = 2; // Evaluate only EP0; retain its hardware dequeue state.
        ep0[1] = (ep0[1] & 0xffff) | (actual_packet << 16);
        clean(g_dma.input, sizeof(g_dma.input));
        if (command(13, dma_address(g_dma.input), g_slot, &event)) return -1;
    }
    if (descriptor(1, 18) || g_dma.data[0] != 18 || g_dma.data[1] != 1
        || g_dma.data[7] != actual_packet || !g_dma.data[17]) return -1;
    LOG_INFO_X("USB_PROBE: vendor=", g_dma.data[8] | ((uint16_t)g_dma.data[9] << 8));
    LOG_INFO_X("USB_PROBE: product=", g_dma.data[10] | ((uint16_t)g_dma.data[11] << 8));
    LOG_INFO0("USB_PROBE_DEVICE_DESCRIPTOR_OK\n");
    if (descriptor(2, 9) || g_dma.data[0] != 9 || g_dma.data[1] != 2) return -1;
    uint16_t bytes = g_dma.data[2] | ((uint16_t)g_dma.data[3] << 8);
    if (bytes < 9 || bytes > USB_PROBE_CONFIG_MAX || descriptor(2, bytes)) return -1;
    UsbConfigurationSummary configuration;
    if (usb_configuration_parse(g_dma.data, bytes, &configuration)) return -1;
    LOG_INFO_U("USB_PROBE: configuration bytes=", bytes);
    LOG_INFO_U("USB_PROBE: interface descriptors=", configuration.interface_count);
    for (unsigned i = 0; i < configuration.interface_count; i++) {
        const UsbInterfaceSummary* interface = &configuration.interfaces[i];
        LOG_INFO_U("USB_PROBE: interface=", interface->number);
        LOG_INFO_U("USB_PROBE: class=", interface->class_code);
        LOG_INFO_U("USB_PROBE: subclass=", interface->subclass);
        LOG_INFO_U("USB_PROBE: protocol=", interface->protocol);
        LOG_INFO_U("USB_PROBE: endpoints=", interface->endpoints);
    }
    return command(10, 0, g_slot, &event); // Disable slot before controller shutdown.
}

static int start(void) {
    uint32_t cap = reg_read(0), hcs1 = reg_read(4), hcs2 = reg_read(8), hcc = reg_read(16);
    LOG_INFO_X("USB_PROBE: cap=", cap);
    LOG_INFO_X("USB_PROBE: hcs1=", hcs1);
    LOG_INFO_X("USB_PROBE: hcc=", hcc);
    g_op = cap & 255;
    g_doorbell = reg_read(20) & ~3U;
    g_ir = (reg_read(24) & ~31U) + 32;
    unsigned scratch = ((hcs2 >> 16) & 0x3e0) | ((hcs2 >> 27) & 31);
    g_context_bytes = (hcc & 4) ? 64 : 32;
    if (g_op < 32 || g_op > 256 || (g_op & 3) || (cap >> 16) < 0x100
        || (hcs1 & 255) < 8 || (hcs1 >> 24) < 1 || scratch > MAX_SCRATCH
        || g_doorbell < 32 || g_doorbell > XHCI_BYTES - 36
        || g_ir < 64 || g_ir > XHCI_BYTES - 32) return -1;
    if (!(hcc & 1) && dma_address(&g_dma) + sizeof(g_dma) > (1UL << 32)) return -1;
    // U-Boot must have stopped all USB buses. Refuse live firmware DMA rings.
    if (!(reg_read(g_op + 4) & 1) || (reg_read(g_op) & 1)) return -1;
    // The firmware must already have configured GPIO4 B1 as a GPIO output.
    // Touch only that pin using the Rockchip GPIO v2 upper-half write mask.
    if (read32(GPIO4_BASE + 0x78) != 0x0101157c || !(read32(GPIO4_BASE + 8) & VBUS_BIT))
        return -1;
    g_saved_vbus = read32(GPIO4_BASE) & VBUS_BIT;
    g_saved_phy_clock = read32(PHY_GRF) & 1;
    g_saved_phy_suspend = read32(PHY_GRF + 12) & (1U << 11);
    g_saved_gctl = reg_read(0xc110);
    g_saved_usb2 = reg_read(0xc200);
    g_started = 1;
    LOG_INFO_X("USB_PROBE: inherited GCTL=", reg_read(0xc110));
    // Restore host role after U-Boot's DWC3 exit (which selects device mode).
    // PHY tuning, bus clocks and VBUS mux remain firmware prerequisites for now.
    write32(GPIO4_BASE, (VBUS_BIT << 16) | VBUS_BIT);
    write32(PHY_GRF, 0x00010000); // Enable 480 MHz output (active low).
    write32(PHY_GRF + 12, 0x08000000); // Leave USB2 PHY suspend.
    reg_write(0xc110, (reg_read(0xc110) & ~(3U << 12)) | (1U << 12));
    reg_write(0xc200, reg_read(0xc200) & ~((1U << 6) | (1U << 8) | (1U << 30)));
    delay_ms(20);
    LOG_INFO_X("USB_PROBE: PHY status=", read32(PHY_GRF + 0xc0));
    if (halt()) return -1;
    reg_write(g_op, 2);
    if (wait_bits(g_op, 2, 0, 1000) || wait_bits(g_op + 4, 1U << 11, 0, 1000)
        || !(reg_read(g_op + 8) & 1)) return -1;
    for (size_t i = 0; i < sizeof(g_dma); i++) ((uint8_t*)&g_dma)[i] = 0;
    g_command_next = g_event_next = g_transfer_next = 0;
    g_command_cycle = g_event_cycle = CYCLE;
    g_dma.commands[TRBS - 1] = (Trb){dma_address(g_dma.commands), 0, TYPE(6) | 2 | CYCLE};
    g_dma.erst[0] = dma_address(g_dma.events);
    g_dma.erst[1] = TRBS;
    if (scratch) {
        for (unsigned i = 0; i < scratch; i++) g_dma.scratch_array[i] = dma_address(g_dma.scratch[i]);
        g_dma.dcbaa[0] = dma_address(g_dma.scratch_array);
    }
    clean(&g_dma, sizeof(g_dma));
    reg_write(g_op + 0x38, 8);
    reg_write64(g_op + 0x30, dma_address(g_dma.dcbaa));
    reg_write64(g_op + 0x18, dma_address(g_dma.commands) | CYCLE);
    reg_write(g_ir, 0); // Polling: no GIC/interrupt ownership in this milestone.
    reg_write(g_ir + 4, 0);
    reg_write(g_ir + 8, 1);
    reg_write64(g_ir + 16, dma_address(g_dma.erst));
    reg_write64(g_ir + 24, dma_address(g_dma.events));
    reg_write(g_op, 1);
    if (wait_bits(g_op + 4, 1, 0, 1000)) return -1;
    LOG_INFO_U("USB_PROBE: context bytes=", g_context_bytes);
    LOG_INFO_U("USB_PROBE: scratchpad pages=", scratch);
    Trb event;
    // Cross both command-Link and event-cycle boundaries twice on real DMA.
    for (unsigned i = 0; i < 600; i++) if (command(23, 0, 0, &event)) return -1;
    LOG_INFO0("USB_PROBE_COMMAND_WRAP_OK: 600 correlated completions\n");
    return 0;
}

void usb_probe_run(void) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    g_cache_line = 4UL << ((ctr >> 16) & 15);
    LOG_INFO0("USB_PROBE_BEGIN: top blue Type-A, USB2, polled EL1\n");
    int result = start();
    if (!result) result = enumerate();
    if (g_started) {
        if (halt()) { LOG_INFO0("USB_PROBE_HALT_FAILED: DMA pages remain reserved\n"); result = -1; }
        else {
            // Restore the firmware's inactive electrical state only after DMA stops.
            write32(GPIO4_BASE, (VBUS_BIT << 16) | g_saved_vbus);
            reg_write(0xc200, g_saved_usb2);
            reg_write(0xc110, g_saved_gctl);
            write32(PHY_GRF + 12, 0x08000000 | g_saved_phy_suspend);
            write32(PHY_GRF, 0x00010000 | g_saved_phy_clock);
            LOG_INFO0("USB_PROBE_HALTED\n");
        }
    }
    if (result) LOG_INFO0("USB_PROBE_FAILED\n");
    else LOG_INFO0("USB_PROBE_ENUMERATION_OK\n");
}
