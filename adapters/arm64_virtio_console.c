//
// Virtio-Console Driver for Neva OS (QEMU virt, ARM64)
//
// Interrupt-driven driver for virtio-console (device_id=3).
// Implements IConsole with two virtqueues:
//   - receiveq (queue 0): device -> driver (IRQ-driven)
//   - transmitq (queue 1): driver -> device (polling)
//

#include "console.h"
#include "user_access.h"
#include "debug.h"
#include "virtio_mmio.h"
#include "nameserver.h"
#include "handle.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);

// ============================================================================
// Driver State
// ============================================================================

#define VIRTIO_CONSOLE_QUEUE_SIZE  16
#define VIRTIO_CONSOLE_RX_BUF_SIZE 256
#define VIRTIO_CONSOLE_BUF_LEN     128

// Virtio-console port config (config space, 8 bytes for multiport=off)
typedef struct {
    uint16_t cols;
    uint16_t rows;
    uint32_t max_nr_ports;
} VirtioConsoleConfig;

typedef struct {
    IConsole       interface;
    VirtioTransport rx_vt;      // receiveq (queue 0)
    VirtioTransport tx_vt;      // transmitq (queue 1)

    // RX ring buffer for received characters
    char           rx_buf[VIRTIO_CONSOLE_RX_BUF_SIZE];
    uint32_t       rx_head;
    uint32_t       rx_tail;

    // Per-descriptor RX buffers
    char*          rx_desc_bufs;
} VirtioConsoleDev;

static VirtioConsoleDev* g_virtio_console;

// SPI base for virtio interrupts
#define VIRTIO_CONSOLE_SPI_BASE 48

// ============================================================================
// IRQ Handler (receiveq)
// ============================================================================

static void virtio_console_irq_handler(uint32_t intid, void* ctx) {
    (void)intid;
    VirtioConsoleDev* dev = (VirtioConsoleDev*)ctx;

    uint32_t istatus = virtio_interrupt_status(&dev->rx_vt);
    if (!(istatus & 1)) return;
    virtio_ack_interrupt(&dev->rx_vt);

    // Drain all completed RX descriptors from the used ring
    VirtioTransport* vt = &dev->rx_vt;
    while (vt->used_idx != vt->used->idx) {
        uint16_t slot = vt->used_idx % vt->queue_size;
        uint16_t desc_idx = (uint16_t)vt->used->ring[slot].id;
        uint32_t len = vt->used->ring[slot].len;

        // Copy received bytes into the ring buffer
        char* buf = &dev->rx_desc_bufs[desc_idx * VIRTIO_CONSOLE_BUF_LEN];
        for (uint32_t i = 0; i < len; i++) {
            uint32_t next_tail = (dev->rx_tail + 1) % VIRTIO_CONSOLE_RX_BUF_SIZE;
            if (next_tail != dev->rx_head) {
                dev->rx_buf[dev->rx_tail] = buf[i];
                dev->rx_tail = next_tail;
            }
        }

        // Recycle descriptor: re-add to avail ring
        vt->desc[desc_idx].flags = VRING_DESC_F_WRITE;
        vt->desc[desc_idx].len = VIRTIO_CONSOLE_BUF_LEN;
        vt->avail->ring[vt->avail_idx % vt->queue_size] = desc_idx;
        vt->avail_idx++;

        vt->used_idx++;
    }

    // Notify device that buffers are available again
    __asm__ volatile("dmb ish" ::: "memory");
    vt->avail->idx = vt->avail_idx;
    __asm__ volatile("dmb ish" ::: "memory");
    virtio_write(vt->mmio_base, VIRTIO_MMIO_QUEUE_NOTIFY, vt->queue_sel);
}

// ============================================================================
// IConsole VTable Implementation
// ============================================================================

static void virtio_console_putc(IConsole* self, char c) {
    VirtioConsoleDev* dev = (VirtioConsoleDev*)self;
    VirtioTransport* vt = &dev->tx_vt;

    // Use descriptor 0 for the character
    vt->desc[0].addr = (uint64_t)(uintptr_t)&c;
    vt->desc[0].len = 1;
    vt->desc[0].flags = 0;  // device-readable
    vt->desc[0].next = 0;

    virtio_submit(vt, 0);
    virtio_poll_completion(vt, 1000000);
}

static void virtio_console_print(IConsole* self, const char* str) {
    while (*str) {
        virtio_console_putc(self, *str);
        str++;
    }
}

static char virtio_console_getc(IConsole* self) {
    (void)self;
    VirtioConsoleDev* dev = g_virtio_console;
    if (!dev) return 0;
    if (dev->rx_head == dev->rx_tail) return 0;
    char ch = dev->rx_buf[dev->rx_head];
    dev->rx_head = (dev->rx_head + 1) % VIRTIO_CONSOLE_RX_BUF_SIZE;
    return ch;
}

// RPC dispatch
static uint64_t virtio_console_rpc(NevaObject* self, const NevaMessage* msg) {
    switch (msg->method) {
    case CONSOLE_RPC_PUTC:
        virtio_console_putc((IConsole*)self, (char)msg->arg0);
        return 0;
    case CONSOLE_RPC_PRINT:
    {
        char text[CONSOLE_RPC_TEXT_MAX];
        if (copy_string_from_rpc(msg, text, sizeof(text), (uintptr_t)msg->arg0) < 0) {
            return (uint64_t)-1;
        }
        virtio_console_print((IConsole*)self, text);
        return 0;
    }
    case CONSOLE_RPC_GETC:
        return (uint64_t)(unsigned char)virtio_console_getc((IConsole*)self);
    }
    return (uint64_t)-1;
}

static const IConsoleVTable virtio_console_vtable = {
    .base_vtable = {
        .rpc = virtio_console_rpc,
        .get_type = NULL,
        .destroy = NULL,
    },
    .putc = virtio_console_putc,
    .print = virtio_console_print,
    .getc = virtio_console_getc,
};

// ============================================================================
// Initialization
// ============================================================================

IConsole* virtio_console_init(void) {
    VirtioTransport base_vt;

    if (virtio_scan(VIRTIO_DEVICE_ID_CONSOLE, 0, &base_vt) < 0) {
        LOG_INFO0("virtio-console: no device found\n");
        return NULL;
    }

    LOG_INFO0("virtio-console: device found\n");

    if (virtio_device_init(&base_vt, VIRTIO_DEVICE_ID_CONSOLE, 0) < 0) {
        LOG_ERROR0("virtio-console: device init failed\n");
        return NULL;
    }

    // Allocate device struct
    VirtioConsoleDev* dev = (VirtioConsoleDev*)kmalloc(sizeof(VirtioConsoleDev));
    if (!dev) return NULL;
    uint8_t* dp = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioConsoleDev); i++) dp[i] = 0;

    dev->rx_head = 0;
    dev->rx_tail = 0;

    // Setup receiveq (queue 0)
    dev->rx_vt = base_vt;
    if (virtio_setup_queue(&dev->rx_vt, 0, VIRTIO_CONSOLE_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-console: receiveq setup failed\n");
        return NULL;
    }

    // Setup transmitq (queue 1)
    dev->tx_vt = base_vt;
    if (virtio_setup_queue(&dev->tx_vt, 1, VIRTIO_CONSOLE_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-console: transmitq setup failed\n");
        return NULL;
    }

    // Allocate per-descriptor RX buffers
    dev->rx_desc_bufs = (char*)kmalloc(dev->rx_vt.queue_size * VIRTIO_CONSOLE_BUF_LEN);
    if (!dev->rx_desc_bufs) return NULL;
    uint8_t* bp = (uint8_t*)dev->rx_desc_bufs;
    for (size_t i = 0; i < (size_t)dev->rx_vt.queue_size * VIRTIO_CONSOLE_BUF_LEN; i++)
        bp[i] = 0;

    // Pre-populate ALL RX descriptors with writable buffers
    for (uint32_t i = 0; i < dev->rx_vt.queue_size; i++) {
        dev->rx_vt.desc[i].addr = (uint64_t)(uintptr_t)&dev->rx_desc_bufs[i * VIRTIO_CONSOLE_BUF_LEN];
        dev->rx_vt.desc[i].len = VIRTIO_CONSOLE_BUF_LEN;
        dev->rx_vt.desc[i].flags = VRING_DESC_F_WRITE;
        dev->rx_vt.desc[i].next = 0;
        dev->rx_vt.avail->ring[i] = (uint16_t)i;
    }
    dev->rx_vt.avail_idx = (uint16_t)dev->rx_vt.queue_size;
    __asm__ volatile("dmb ish" ::: "memory");
    dev->rx_vt.avail->idx = (uint16_t)dev->rx_vt.queue_size;
    __asm__ volatile("dmb ish" ::: "memory");

    // Register IRQ handler
    virtio_register_irq(&dev->rx_vt, VIRTIO_CONSOLE_SPI_BASE,
                         virtio_console_irq_handler, dev);

    // DRIVER_OK
    virtio_driver_ok(&dev->rx_vt);

    // Initialize object
    object_init_typed(&dev->interface.base,
                      (const INevaObjectVTable*)&virtio_console_vtable,
                      NEVA_OBJECT_CONSOLE);

    g_virtio_console = dev;

    LOG_INFO0("virtio-console: initialized\n");
    return &dev->interface;
}
