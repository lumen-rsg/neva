//
// Virtio-Input Driver for Neva OS (QEMU virt, ARM64)
//
// Interrupt-driven driver for virtio-input (device_id=18).
// Handles keyboard (EV_KEY) and mouse (EV_REL + buttons).
// Keyboard characters are buffered in a ring for console getc().
// Mouse state is accumulated for future GUI use.
//

#include "input.h"
#include "user_access.h"
#include "debug.h"
#include "virtio_mmio.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "keymap.h"

extern void* kmalloc(size_t size);
extern void  kfree(void* ptr);

// ============================================================================
// Driver State
// ============================================================================

#define VIRTIO_INPUT_QUEUE_SIZE  64

typedef struct {
    IInputDevice   interface;
    VirtioTransport vt;

    // Per-descriptor event buffers
    InputEvent*    event_bufs;
    int            event_buf_order;

    // Shared input state (pointers to globals)
    volatile uint32_t* kbd_head_ptr;
    volatile uint32_t* kbd_tail_ptr;
    char*              kbd_buf;
    uint8_t*           shift_state_ptr;
    uint8_t*           ctrl_state_ptr;
    uint8_t*           caps_lock_ptr;
    MouseState*        mouse_ptr;
} VirtioInputDev;

// Global singleton — accessed by fb_console for getc()
IInputDevice* g_input_dev;

// Raw event ring buffer for compositor access
#define RAW_EVENT_BUF_SIZE 256
static InputEvent g_raw_events[RAW_EVENT_BUF_SIZE];
static volatile uint32_t g_raw_head;
static volatile uint32_t g_raw_tail;
static SpinLock g_input_state_lock;

// Operational counters
volatile uint32_t g_irq_count;
volatile uint32_t g_key_count;

// First device and aggregate count used for pointer-free diagnostics.
static VirtioInputDev* g_diagnostic_dev;
static uint32_t g_diagnostic_spi;
static uint32_t g_device_count;

// SPI base for virtio interrupts (QEMU virt assigns SPI 48+)
#define VIRTIO_INPUT_SPI_BASE 48

// ============================================================================
// Keyboard Event Processing (called from IRQ context)
// ============================================================================

static void input_process_key(VirtioInputDev* dev, const InputEvent* ev) {
    uint16_t code = ev->code;
    uint32_t value = ev->value;  // 1=press, 0=release, 2=repeat

    // Track modifiers
    if (code == KEY_LEFTSHIFT) {
        if (value) *dev->shift_state_ptr |= 1; else *dev->shift_state_ptr &= ~1;
        return;
    }
    if (code == KEY_RIGHTSHIFT) {
        if (value) *dev->shift_state_ptr |= 2; else *dev->shift_state_ptr &= ~2;
        return;
    }
    if (code == KEY_CAPSLOCK && value == 1) {
        *dev->caps_lock_ptr ^= 1;
        return;
    }
    if (code == KEY_LEFTCTRL) {
        if (value) *dev->ctrl_state_ptr |= 1; else *dev->ctrl_state_ptr &= ~1;
        return;
    }

    // Only produce characters on press or repeat
    if (value == 0) return;
    if (code >= KEYMAP_MAX) return;

    int shifted = *dev->shift_state_ptr ||
                  (*dev->caps_lock_ptr && code >= KEY_A && code <= KEY_Z);
    char ch = shifted ? keymap_shifted[code] : keymap_unshifted[code];

    // Navigation keys: produce private codes bypassing keymap
    if (ch == 0) {
        if (code == KEY_UP)         ch = (char)0x80;
        else if (code == KEY_DOWN)  ch = (char)0x81;
        else if (code == KEY_LEFT)  ch = (char)0x82;
        else if (code == KEY_RIGHT) ch = (char)0x83;
        else return;
    }

    // Ctrl+A-Z → control characters 1-26
    if (*dev->ctrl_state_ptr && ch >= 'a' && ch <= 'z') ch = ch - 'a' + 1;
    if (*dev->ctrl_state_ptr && ch >= 'A' && ch <= 'Z') ch = ch - 'A' + 1;

    // Enqueue to shared ring buffer
    uint32_t tail = *dev->kbd_tail_ptr;
    uint32_t next_tail = (tail + 1) % KBD_BUF_SIZE;
    if (next_tail != *dev->kbd_head_ptr) {
        dev->kbd_buf[tail] = ch;
        *dev->kbd_tail_ptr = next_tail;
        g_key_count++;
    }
}

// ============================================================================
// Mouse Event Processing (called from IRQ context)
// ============================================================================

static void input_process_rel(VirtioInputDev* dev, const InputEvent* ev) {
    switch (ev->code) {
    case REL_X:     dev->mouse_ptr->x += (int32_t)ev->value; break;
    case REL_Y:     dev->mouse_ptr->y += (int32_t)ev->value; break;
    case REL_WHEEL: dev->mouse_ptr->wheel += (int32_t)ev->value; break;
    }
}

static void input_process_btn(VirtioInputDev* dev, const InputEvent* ev) {
    uint8_t bit = 0;
    switch (ev->code) {
    case BTN_LEFT:   bit = 1; break;
    case BTN_RIGHT:  bit = 2; break;
    case BTN_MIDDLE: bit = 4; break;
    default: return;
    }
    if (ev->value) dev->mouse_ptr->buttons |= bit;
    else           dev->mouse_ptr->buttons &= ~bit;
}

// ============================================================================
// IRQ Handler
// ============================================================================

static void virtio_input_irq_handler(uint32_t intid, void* ctx) {
    (void)intid;
    VirtioInputDev* dev = (VirtioInputDev*)ctx;

    g_irq_count++;  // Count entry regardless of istatus

    // Check and acknowledge virtio interrupt
    uint32_t istatus = virtio_interrupt_status(&dev->vt);
    if (istatus == 0) return;
    virtio_ack_interrupt(&dev->vt);
    if (!(istatus & 1)) return;  // Not a used-ring notification

    uint64_t queue_irq_state = spinlock_acquire_irqsave(&dev->vt.queue_lock);
    if (dev->vt.failed) {
        spinlock_release(&dev->vt.queue_lock);
        spinlock_irq_restore(queue_irq_state);
        return;
    }
    uint64_t state_irq_state = spinlock_acquire_irqsave(&g_input_state_lock);

    // Drain all events from the used ring
    VirtioTransport* vt = &dev->vt;
    uint16_t recycled = 0;
    while (vt->used_idx != vt->used->idx) {
        uint16_t slot = vt->used_idx % vt->queue_size;
        uint16_t desc_idx = (uint16_t)vt->used->ring[slot].id;
        if (desc_idx >= vt->queue_size) {
            virtio_device_reset(vt, 1000000);
            break;
        }
        InputEvent* ev = &dev->event_bufs[desc_idx];

        // Capture raw event for compositor (before decoding)
        if (ev->type == EV_KEY || ev->type == EV_REL) {
            uint32_t raw_tail = g_raw_tail;
            uint32_t next_tail = (raw_tail + 1) % RAW_EVENT_BUF_SIZE;
            if (next_tail != g_raw_head) {
                g_raw_events[raw_tail] = *ev;
                g_raw_tail = next_tail;
            }
        }

        // Route event
        if (ev->type == EV_KEY) {
            if (ev->code < BTN_LEFT) {
                input_process_key(dev, ev);
            } else {
                input_process_btn(dev, ev);
            }
        } else if (ev->type == EV_REL) {
            input_process_rel(dev, ev);
        }
        // EV_SYN: no action needed

        // Recycle descriptor: re-add to avail ring
        vt->desc[desc_idx].flags = VRING_DESC_F_WRITE;
        vt->desc[desc_idx].len = sizeof(InputEvent);
        vt->avail->ring[vt->avail_idx % vt->queue_size] = desc_idx;
        vt->avail_idx++;
        recycled++;

        vt->used_idx++;
    }

    // Notify device that buffers are available again
    if (recycled > 0 && !vt->failed) {
        virtio_dma_barrier();
        vt->avail->idx = vt->avail_idx;
        virtio_dma_barrier();
        virtio_write(vt->mmio_base, VIRTIO_MMIO_QUEUE_NOTIFY, vt->queue_sel);
    }

    spinlock_release(&g_input_state_lock);
    spinlock_irq_restore(state_irq_state);
    spinlock_release(&dev->vt.queue_lock);
    spinlock_irq_restore(queue_irq_state);
}

// ============================================================================
// Shared input state (all input devices feed into the same buffers)
// ============================================================================

static volatile uint32_t g_kbd_head;
static volatile uint32_t g_kbd_tail;
static char              g_kbd_buf[KBD_BUF_SIZE];
static uint8_t           g_shift_state;
static uint8_t           g_ctrl_state;
static uint8_t           g_caps_lock;
static MouseState        g_mouse;

// ============================================================================
// IInputDevice VTable
// ============================================================================

// RPC method numbers for input device
#define INPUT_RPC_GET_RAW   10  // arg0=buf_ptr, arg1=buf_size -> count of events

// RPC handler — allows compositor to poll raw events via sys_rpc
static uint64_t virtio_input_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;

    if (msg->method == INPUT_RPC_GET_RAW) {
        uint32_t max_events = (uint32_t)msg->arg1;
        if (max_events == 0) return 0;
        if (max_events > RAW_EVENT_BUF_SIZE) max_events = RAW_EVENT_BUF_SIZE;
        size_t output_size = (size_t)max_events * sizeof(InputEvent);
        if (!rpc_range_accessible(msg, (uintptr_t)msg->arg0, output_size, 1)) {
            return (uint64_t)-1;
        }

        InputEvent events[RAW_EVENT_BUF_SIZE];
        uint32_t count = 0;
        uint64_t irq_state = spinlock_acquire_irqsave(&g_input_state_lock);
        while (g_raw_head != g_raw_tail && count < max_events) {
            events[count] = g_raw_events[g_raw_head];
            g_raw_head = (g_raw_head + 1) % RAW_EVENT_BUF_SIZE;
            count++;
        }
        spinlock_release(&g_input_state_lock);
        spinlock_irq_restore(irq_state);
        if (count > 0
            && copy_to_rpc(msg, (uintptr_t)msg->arg0, events,
                           (size_t)count * sizeof(InputEvent)) < 0) {
            return (uint64_t)-1;
        }
        return (uint64_t)count;
    }

    return (uint64_t)-1;
}

static const char* virtio_input_get_type(NevaObject* self) {
    (void)self;
    return "input";
}

static char virtio_input_getc(IInputDevice* self) {
    (void)self;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_input_state_lock);
    char ch = 0;
    if (g_kbd_head != g_kbd_tail) {
        ch = g_kbd_buf[g_kbd_head];
        g_kbd_head = (g_kbd_head + 1) % KBD_BUF_SIZE;
    }
    spinlock_release(&g_input_state_lock);
    spinlock_irq_restore(irq_state);
    return ch;
}

static void virtio_input_get_mouse(IInputDevice* self, MouseState* out) {
    (void)self;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_input_state_lock);
    *out = g_mouse;
    spinlock_release(&g_input_state_lock);
    spinlock_irq_restore(irq_state);
}

static const IInputDeviceVTable virtio_input_vtable = {
    .base_vtable = {
        .rpc = virtio_input_rpc,
        .get_type = virtio_input_get_type,
        .destroy = NULL,
    },
    .getc = virtio_input_getc,
    .get_mouse = virtio_input_get_mouse,
};

// ============================================================================
// Initialization
// ============================================================================

// Initialize a single virtio-input device at the given transport.
// Returns the VirtioInputDev or NULL on failure.
static VirtioInputDev* init_one_input(VirtioTransport* base_vt) {
    LOG_INFO0("virtio-input: device found\n");

    if (virtio_device_init(base_vt, VIRTIO_DEVICE_ID_INPUT, 0) < 0) {
        LOG_ERROR0("virtio-input: device init failed\n");
        return NULL;
    }

    // Allocate device struct
    VirtioInputDev* dev = (VirtioInputDev*)kmalloc(sizeof(VirtioInputDev));
    if (!dev) return NULL;
    uint8_t* dp = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(VirtioInputDev); i++) dp[i] = 0;
    dev->event_buf_order = -1;

    dev->vt = *base_vt;

    // Point to shared input state
    dev->kbd_head_ptr = &g_kbd_head;
    dev->kbd_tail_ptr = &g_kbd_tail;
    dev->kbd_buf = g_kbd_buf;
    dev->shift_state_ptr = &g_shift_state;
    dev->ctrl_state_ptr = &g_ctrl_state;
    dev->caps_lock_ptr = &g_caps_lock;
    dev->mouse_ptr = &g_mouse;

    // Setup eventq (queue 0)
    if (virtio_setup_queue(&dev->vt, 0, VIRTIO_INPUT_QUEUE_SIZE) < 0) {
        LOG_ERROR0("virtio-input: queue setup failed\n");
        return NULL;
    }

    // Allocate event buffers
    dev->event_bufs = (InputEvent*)virtio_dma_alloc(
        dev->vt.queue_size * sizeof(InputEvent), &dev->event_buf_order);
    if (!dev->event_bufs) {
        kfree(dev);
        return NULL;
    }
    uint8_t* ebp = (uint8_t*)dev->event_bufs;
    for (size_t i = 0; i < (size_t)dev->vt.queue_size * sizeof(InputEvent); i++) ebp[i] = 0;

    // Pre-populate ALL descriptors with device-writable buffers
    for (uint32_t i = 0; i < dev->vt.queue_size; i++) {
        dev->vt.desc[i].addr = (uint64_t)(uintptr_t)&dev->event_bufs[i];
        dev->vt.desc[i].len = sizeof(InputEvent);
        dev->vt.desc[i].flags = VRING_DESC_F_WRITE;
        dev->vt.desc[i].next = 0;
        dev->vt.avail->ring[i] = (uint16_t)i;
    }
    dev->vt.avail_idx = (uint16_t)dev->vt.queue_size;
    virtio_dma_barrier();
    dev->vt.avail->idx = (uint16_t)dev->vt.queue_size;
    virtio_dma_barrier();

    // Enable GIC interrupt + register handler
    uint32_t spi_id = VIRTIO_INPUT_SPI_BASE + dev->vt.transport_idx;
    int rc = virtio_register_irq(&dev->vt, VIRTIO_INPUT_SPI_BASE,
                                  virtio_input_irq_handler, dev);
    LOG_INFO_U("virtio-input: spi=", spi_id);
    LOG_INFO_U(" irq_reg=", (uint32_t)rc);
    if (rc < 0) {
        LOG_ERROR0("virtio-input: IRQ registration failed\n");
        virtio_device_reset(&dev->vt, 1000000);
        virtio_dma_free(dev->event_bufs, dev->event_buf_order);
        kfree(dev);
        return NULL;
    }

    // Store the first device for stable operational counters.
    if (!g_diagnostic_dev) {
        g_diagnostic_dev = dev;
        g_diagnostic_spi = spi_id;
    }

    // DRIVER_OK
    virtio_driver_ok(&dev->vt);

    object_init_typed(&dev->interface.base,
                      (const INevaObjectVTable*)&virtio_input_vtable,
                      NEVA_OBJECT_INPUT);

    LOG_INFO0("virtio-input: initialized\n");
    return dev;
}

void virtio_input_init(void) {
    spinlock_init(&g_input_state_lock);
    int found = 0;
    int skip = 0;

    // Scan for all virtio-input devices
    while (1) {
        VirtioTransport vt;
        if (virtio_scan(VIRTIO_DEVICE_ID_INPUT, skip, &vt) < 0) break;

        VirtioInputDev* dev = init_one_input(&vt);
        if (dev && !g_input_dev) {
            g_input_dev = &dev->interface;
        }
        LOG_INFO_U("virtio-input: found dev_id=18 at transport ", vt.transport_idx);
        found++;
        g_device_count = (uint32_t)found;
        skip++;
    }

    if (found == 0) {
        LOG_INFO0("virtio-input: no device found\n");
    } else {
        LOG_INFO_U("virtio-input: total devices=", (uint32_t)found);
    }
}

void input_get_diagnostics(InputDiagnostics* diagnostics) {
    if (!diagnostics) return;

    for (size_t i = 0; i < sizeof(*diagnostics); i++) {
        ((uint8_t*)diagnostics)[i] = 0;
    }
    diagnostics->irq_count = g_irq_count;
    diagnostics->key_count = g_key_count;
    diagnostics->device_count = g_device_count;
    diagnostics->spi = g_diagnostic_spi;

    VirtioInputDev* dev = g_diagnostic_dev;
    if (!dev) return;
    uint64_t flags = spinlock_acquire_irqsave(&dev->vt.queue_lock);
    diagnostics->transport_index = dev->vt.transport_idx;
    diagnostics->queue_driver_index = dev->vt.used_idx;
    diagnostics->queue_device_index = dev->vt.used ? dev->vt.used->idx : 0;
    diagnostics->device_failed = dev->vt.failed ? 1U : 0U;
    spinlock_release(&dev->vt.queue_lock);
    spinlock_irq_restore(flags);
}
