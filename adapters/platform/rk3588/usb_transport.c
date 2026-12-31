// RK3588 xHCI backend: private DMA rings and structured control requests.
// Bound by either the privileged probe or the EL0 service worker.
#include "../core/usb_transport.h"
#include "kernel_address.h"
#include "timekeeping.h"
#include "debug.h"
#if defined(NEVA_USB_SERVICE) && NEVA_USB_SERVICE
#include "arch_cpu.h"
#endif

#define XHCI_BASE 0xfc000000UL
#define XHCI_BYTES 0x10000U
#define PHY_GRF 0xfd5d0000UL
#define GPIO4_BASE 0xfec50000UL
#define VBUS_BIT (1U << 9)
#define TRBS 256U
#define INTERRUPT_TRBS 16U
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
    _Alignas(4096) Trb interrupt[INTERRUPT_TRBS];
    _Alignas(4096) uint8_t interrupt_data[4096];
    _Alignas(4096) uint64_t dcbaa[256];
    _Alignas(4096) uint64_t erst[2];
    _Alignas(4096) uint8_t input[4096];
    _Alignas(4096) uint8_t output[4096];
    _Alignas(4096) uint8_t data[4096];
    _Alignas(4096) uint64_t scratch_array[MAX_SCRATCH];
    _Alignas(4096) uint8_t scratch[MAX_SCRATCH][4096];
} g_dma;

static const UsbMmioRange g_ranges[] = {
    {XHCI_BASE, XHCI_BYTES}, {PHY_GRF, 4096}, {GPIO4_BASE, 4096},
};
static uint32_t g_op, g_doorbell, g_ir, g_context_bytes;
static unsigned g_command_next, g_command_cycle, g_event_next, g_event_cycle, g_transfer_next, g_transfer_cycle;
static uint32_t g_slot, g_speed, g_interrupt_id, g_interrupt_packet;
static unsigned g_interrupt_next, g_interrupt_cycle;
static Trb* g_interrupt_pending;
static size_t g_cache_line;
static int g_started;
static uint32_t g_saved_vbus, g_saved_phy_clock, g_saved_phy_suspend, g_saved_gctl, g_saved_usb2;

const UsbMmioRange* kernel_usb_ranges(size_t* count) {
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

static size_t align_cache_span(size_t bytes, size_t max_bytes) {
    if (bytes == 0U) return 0U;
    size_t mask = g_cache_line - 1U;
    size_t aligned = (bytes + mask) & ~mask;
    return aligned > max_bytes ? max_bytes : aligned;
}

static void delay_ms(uint32_t ms) {
#if defined(NEVA_USB_SERVICE) && NEVA_USB_SERVICE
    if (ms > 0U) {
        arch_kernel_sleep_ms(ms);
        return;
    }
#endif
    uint64_t deadline = timekeeping_deadline_after_ms(ms);
    while (!timekeeping_deadline_reached(timekeeping_monotonic_ticks(), deadline))
        __asm__ volatile("yield");
}

static int wait_bits(uint32_t offset, uint32_t mask, uint32_t wanted, uint32_t ms) {
    uint64_t deadline = timekeeping_deadline_after_ms(ms);
    uint32_t spins = 0U;
    do {
        if ((reg_read(offset) & mask) == wanted) return 0;
#if defined(NEVA_USB_SERVICE) && NEVA_USB_SERVICE
        if (++spins >= 64U) {
            arch_kernel_sleep_ms(1);
            continue;
        }
#else
        (void)spins;
#endif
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

// A nonblocking poll leaves an idle interrupt TD owned by the controller.
// 0 = event, 1 = no event, -1 = controller fault.
static int poll_event(Trb* out) {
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
    return (reg_read(g_op + 4) & ((1U << 2) | (1U << 12))) ? -1 : 1;
}

static int next_event(Trb* out, uint64_t deadline) {
    uint32_t spins = 0U;
    do {
        int status = poll_event(out);
        if (status != 1) return status;
#if defined(NEVA_USB_SERVICE) && NEVA_USB_SERVICE
        if (++spins >= 64U) {
            arch_kernel_sleep_ms(1);
            continue;
        }
#else
        (void)spins;
#endif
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

// Publish the first TRB only after the entire TD (including wrap links) exists.
static Trb* transfer_append(uint64_t parameter, uint32_t status, uint32_t control, int first) {
    if (g_transfer_next == TRBS - 1) {
        Trb* link = &g_dma.transfers[g_transfer_next];
        *link = (Trb){dma_address(g_dma.transfers), 0, TYPE(6) | 2U | g_transfer_cycle};
        clean(link, sizeof(*link));
        g_transfer_next = 0;
        g_transfer_cycle ^= CYCLE;
    }
    Trb* entry = &g_dma.transfers[g_transfer_next++];
    *entry = (Trb){parameter, status, control | (g_transfer_cycle ^ (first ? CYCLE : 0))};
    clean(entry, sizeof(*entry));
    return entry;
}

static int control_transfer(const UsbTransportRequest* request, UsbTransportResult* result) {
    uint16_t length = request->length;
    int input = (request->request_type & 0x80) != 0;
    size_t dma_span = align_cache_span(length, sizeof(g_dma.data));
    if (dma_span > 0U) {
        __builtin_memset(g_dma.data, 0, dma_span);
        if (!input && length > 0U) __builtin_memcpy(g_dma.data, request->data, length);
        clean(g_dma.data, dma_span);
    }
    uint64_t setup = request->request_type | ((uint64_t)request->request << 8)
        | ((uint64_t)request->value << 16) | ((uint64_t)request->index << 32)
        | ((uint64_t)length << 48);
    uint32_t transfer_type = length ? (input ? 3U : 2U) : 0;
    Trb* first = transfer_append(setup, 8, TYPE(2) | (1U << 6) | (transfer_type << 16), 1);
    Trb* data = NULL;
    if (length) data = transfer_append(dma_address(g_dma.data), length,
        TYPE(3) | (input ? (1U << 16) | (1U << 2) : 0), 0);
    Trb* status = transfer_append(0, 0, TYPE(4) | IOC | ((input && length) ? 0 : (1U << 16)), 0);
    first->control ^= CYCLE;
    clean(first, sizeof(*first));
    reg_write(g_doorbell + 4 * g_slot, 1);
    uint64_t deadline = timekeeping_deadline_after_ms(2000);
    Trb event;
    uint32_t actual = length;
    int short_seen = 0;
    while (!next_event(&event, deadline)) {
        if (((event.control >> 10) & 63) == 34) continue;
        uint32_t code = event.status >> 24, residual = event.status & 0xffffff;
        if (((event.control >> 10) & 63) != 32 || (event.control >> 24) != g_slot
            || ((event.control >> 16) & 31) != 1) return -1;
        if (code == 13 && input && data && !short_seen
            && event.parameter == dma_address(data) && residual <= length) {
            actual = length - residual;
            short_seen = 1;
            continue; // Status stage must also complete before returning buffer ownership.
        }
        if (code != 1 || event.parameter != dma_address(status) || residual) {
            LOG_INFO_X("USB_TRANSPORT: transfer event status=", event.status);
            return -1;
        }
        if (dma_span > 0U) invalidate(g_dma.data, dma_span);
        result->actual_length = actual;
        if (input && actual > 0U) __builtin_memcpy(result->data, g_dma.data, actual);
        return 0;
    }
    return -1;
}

static int attach(UsbTransportResult* result) {
    uint32_t port = g_op + 0x400; // Measured top blue connector: USB2 root port 1.
    reg_write(port, (reg_read(port) & 0x0e00c3e0U) | (1U << 9));
    if (wait_bits(port, 1, 1, 2000)) return -1;
    delay_ms(100); // USB attach debounce before reset.
    reg_write(port, (reg_read(port) & 0x0e00c3e0U) | (1U << 4));
    if (wait_bits(port, (1U << 4) | 3, 3, 1000)) return -1;
    delay_ms(10);
    uint32_t state = reg_read(port);
    uint32_t speed = (state >> 10) & 15;
    g_speed = speed;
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
    result->speed = speed;
    return 0;
}

static int ep0_packet(uint32_t packet) {
    if ((g_speed == 2 && packet != 8) || (g_speed == 3 && packet != 64)) return -1;
    uint32_t* input = (uint32_t*)g_dma.input;
    uint32_t* ep0 = (uint32_t*)(g_dma.input + 2 * g_context_bytes);
    invalidate(g_dma.output, sizeof(g_dma.output));
    const uint32_t* out_ep = (const uint32_t*)(g_dma.output + g_context_bytes);
    for (size_t i = 0; i < g_context_bytes / 4; i++) ep0[i] = out_ep[i];
    input[1] = 2;
    ep0[1] = (ep0[1] & 0xffff) | (packet << 16);
    clean(g_dma.input, sizeof(g_dma.input));
    Trb event;
    return command(13, dma_address(g_dma.input), g_slot, &event);
}

static int interrupt_configure(const UsbTransportRequest* request) {
    if (g_interrupt_id || (g_speed != 1 && g_speed != 2)) return -1;
    uint32_t id = 2 * (request->index & 15) + 1;
    uint32_t interval = 3;
    for (uint32_t frames = request->value; frames > 1; frames >>= 1) interval++;
    // Copy only the slot context; EP0 is unchanged. Context Entries names the
    // highest enabled endpoint, not the number of endpoints.
    invalidate(g_dma.output, sizeof(g_dma.output));
    __builtin_memset(g_dma.input, 0, sizeof(g_dma.input));
    uint32_t* input = (uint32_t*)g_dma.input;
    uint32_t* slot = (uint32_t*)(g_dma.input + g_context_bytes);
    __builtin_memcpy(slot, g_dma.output, g_context_bytes);
    input[1] = 1U | (1U << id);
    slot[0] = (slot[0] & ~(31U << 27)) | (id << 27);
    uint32_t* ep = (uint32_t*)(g_dma.input + (id + 1) * g_context_bytes);
    ep[0] = interval << 16;
    ep[1] = (request->packet_size << 16) | (7U << 3) | (3U << 1);
    uint64_t dequeue = dma_address(g_dma.interrupt) | CYCLE;
    ep[2] = (uint32_t)dequeue;
    ep[3] = (uint32_t)(dequeue >> 32);
    ep[4] = request->packet_size | ((uint32_t)request->packet_size << 16);
    clean(g_dma.input, sizeof(g_dma.input));
    Trb event;
    if (command(12, dma_address(g_dma.input), g_slot, &event)) return -1;
    invalidate(g_dma.output, sizeof(g_dma.output));
    LOG_INFO_X("USB_HID: endpoint state=", ((uint32_t*)(g_dma.output + id * g_context_bytes))[0]);
    g_interrupt_id = id;
    g_interrupt_packet = request->packet_size;
    return 0;
}

static int interrupt_poll(const UsbTransportRequest* request, UsbTransportResult* result) {
    if (!g_interrupt_id || request->length != g_interrupt_packet) return -1;
    if (!g_interrupt_pending) {
        if (g_interrupt_next == INTERRUPT_TRBS - 1) {
            Trb* link = &g_dma.interrupt[g_interrupt_next];
            *link = (Trb){dma_address(g_dma.interrupt), 0, TYPE(6) | 2U | g_interrupt_cycle};
            clean(link, sizeof(*link));
            g_interrupt_next = 0;
            g_interrupt_cycle ^= CYCLE;
        }
        // Only reuse this buffer after the preceding TD's matching completion.
        size_t intr_span = align_cache_span(request->length, sizeof(g_dma.interrupt_data));
        __builtin_memset(g_dma.interrupt_data, 0, intr_span);
        clean(g_dma.interrupt_data, intr_span);
        g_interrupt_pending = &g_dma.interrupt[g_interrupt_next++];
        uint32_t control = TYPE(1) | IOC | (1U << 2) | g_interrupt_cycle;
        *g_interrupt_pending = (Trb){dma_address(g_dma.interrupt_data), request->length, control ^ CYCLE};
        clean(g_interrupt_pending, sizeof(*g_interrupt_pending));
        g_interrupt_pending->control = control;
        clean(g_interrupt_pending, sizeof(*g_interrupt_pending));
        reg_write(g_doorbell + 4 * g_slot, g_interrupt_id);
    }
    // Bound even a stream of port events. Disconnect retires the whole lease.
    for (unsigned i = 0; i < TRBS; i++) {
        Trb event;
        int status = poll_event(&event);
        if (status == 1) return 0;
        if (status) return -1;
        uint32_t type = (event.control >> 10) & 63;
        if (type == 34) {
            if ((reg_read(g_op + 0x400) & 3) != 3) return -1;
            continue;
        }
        uint32_t code = event.status >> 24, residual = event.status & 0xffffff;
        if (type != 32 || (event.control >> 24) != g_slot
            || ((event.control >> 16) & 31) != g_interrupt_id
            || event.parameter != dma_address(g_interrupt_pending)
            || (code != 1 && code != 13) || residual > request->length
            || (code == 1 && residual)) return -1;
        size_t intr_span = align_cache_span(request->length, sizeof(g_dma.interrupt_data));
        invalidate(g_dma.interrupt_data, intr_span);
        result->actual_length = request->length - residual;
        if (result->actual_length > 0U) {
            __builtin_memcpy(result->data, g_dma.interrupt_data, result->actual_length);
        }
        g_interrupt_pending = NULL;
        return 0;
    }
    return -1;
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
    __builtin_memset(&g_dma, 0, sizeof(g_dma));
    g_command_next = g_event_next = g_transfer_next = 0;
    g_command_cycle = g_event_cycle = g_transfer_cycle = CYCLE;
    g_slot = g_speed = g_interrupt_id = g_interrupt_packet = g_interrupt_next = 0;
    g_interrupt_pending = NULL;
    g_interrupt_cycle = CYCLE;
    g_dma.commands[TRBS - 1] = (Trb){dma_address(g_dma.commands), 0, TYPE(6) | 2 | CYCLE};
    g_dma.transfers[TRBS - 1] = (Trb){dma_address(g_dma.transfers), 0, TYPE(6) | 2 | CYCLE};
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
    return 0;
}

static NevaStatus backend_start(void* context) {
    (void)context;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    g_cache_line = 4UL << ((ctr >> 16) & 15);
    if (g_cache_line > 4096) return NEVA_STATUS_NOT_SUPPORTED;
    return start() ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}

static NevaStatus backend_execute(void* context, const UsbTransportRequest* request,
                                  UsbTransportResult* result) {
    (void)context;
    Trb event;
    int status;
    switch (request->operation) {
    case USB_TRANSPORT_NOOP: status = command(23, 0, 0, &event); break;
    case USB_TRANSPORT_ATTACH: status = attach(result); break;
    case USB_TRANSPORT_EP0_PACKET: status = ep0_packet(request->packet_size); break;
    case USB_TRANSPORT_CONTROL: status = control_transfer(request, result); break;
    case USB_TRANSPORT_INTERRUPT_CONFIGURE: status = interrupt_configure(request); break;
    case USB_TRANSPORT_INTERRUPT_POLL: status = interrupt_poll(request, result); break;
    default: return NEVA_STATUS_NOT_SUPPORTED;
    }
    return status ? NEVA_STATUS_IO : NEVA_STATUS_OK;
}

static NevaStatus backend_stop(void* context) {
    (void)context;
    if (!g_started) return NEVA_STATUS_OK;
    // Halting fences every endpoint even after a stall or timeout. No command
    // ring completion is required to cancel transfers on a failing controller.
    if (halt()) {
        LOG_INFO0("USB_PROBE_HALT_FAILED: DMA pages remain reserved\n");
        return NEVA_STATUS_IO;
    }
    write32(GPIO4_BASE, (VBUS_BIT << 16) | g_saved_vbus);
    reg_write(0xc200, g_saved_usb2);
    reg_write(0xc110, g_saved_gctl);
    write32(PHY_GRF + 12, 0x08000000 | g_saved_phy_suspend);
    write32(PHY_GRF, 0x00010000 | g_saved_phy_clock);
    g_started = 0;
    g_slot = 0;
    LOG_INFO0("USB_PROBE_HALTED\n");
    return NEVA_STATUS_OK;
}

static const UsbTransportBackend g_backend = {
    .start = backend_start, .execute = backend_execute, .stop = backend_stop,
};
static UsbTransport g_transport = {.backend = &g_backend};

UsbTransport* kernel_usb_transport(void) {
    return &g_transport;
}
