//
// Shared Virtio-MMIO Transport Layer for Neva OS (ARM64)
//
// Implements common virtio-mmio device scanning, initialization, and
// virtqueue management shared by all virtio device drivers.
//

#include "virtio_mmio.h"
#include "debug.h"
#include "pmm.h"
#include "gic.h"
#include "irq.h"
#include <stdint.h>
#include <stddef.h>

extern void* kmalloc(size_t size);

// ============================================================================
// Scanning Constants
// ============================================================================

#define VIRTIO_MMIO_BASE           0x0A000000UL
#define VIRTIO_MMIO_STRIDE         0x200UL
#define VIRTIO_MMIO_MAX_TRANSPORTS 32

// ============================================================================
// Virtqueue Memory Layout
// ============================================================================

size_t virtio_vring_mem_size(uint32_t num) {
    size_t desc_size = num * sizeof(VirtioVringDesc);
    // Available ring: flags(2) + idx(2) + ring[num](num*2) + used_event(2)
    size_t avail_size = 2 + 2 + num * sizeof(uint16_t) + 2;
    // Used ring: flags(2) + idx(2) + ring[num](num*8) + avail_event(2)
    size_t used_size = 2 + 2 + num * sizeof(VirtioVringUsedElem) + 2;

    // Align used ring start to page boundary per legacy virtio spec
    size_t total = desc_size + avail_size;
    total = (total + 4095) & ~(size_t)4095;
    total += used_size;
    return total;
}

void virtio_vring_setup(void* vring_mem, uint32_t num,
                         VirtioVringDesc** out_desc,
                         VirtioVringAvail** out_avail,
                         VirtioVringUsed** out_used) {
    uint8_t* base = (uint8_t*)vring_mem;

    *out_desc = (VirtioVringDesc*)base;
    base += num * sizeof(VirtioVringDesc);

    *out_avail = (VirtioVringAvail*)base;
    base += 2 + 2 + num * sizeof(uint16_t) + 2;

    // Align to page boundary for used ring per legacy virtio spec
    base = (uint8_t*)(((uintptr_t)base + 4095) & ~(uintptr_t)4095);
    *out_used = (VirtioVringUsed*)base;

    // Zero everything
    size_t total = virtio_vring_mem_size(num);
    for (size_t i = 0; i < total; i++) ((uint8_t*)vring_mem)[i] = 0;
}

// ============================================================================
// Vring Memory Allocation
// ============================================================================

void* virtio_alloc_vring(size_t mem_size) {
    size_t num_pages = (mem_size + 4095) / 4096;

    if (num_pages == 1) {
        uintptr_t phys = pmm_alloc_page();
        if (phys == 0) return NULL;
        return (void*)phys;
    }

    // Multiple pages: kmalloc + page-align
    void* raw = kmalloc(mem_size + 4096);
    if (!raw) return NULL;
    return (void*)(((uintptr_t)raw + 4095) & ~(uintptr_t)4095);
}

// ============================================================================
// Device Scanning
// ============================================================================

int virtio_scan(uint32_t target_device_id, int skip_count, VirtioTransport* vt) {
    int found = 0;

    for (uint32_t i = 0; i < VIRTIO_MMIO_MAX_TRANSPORTS; i++) {
        uintptr_t probe = VIRTIO_MMIO_BASE + i * VIRTIO_MMIO_STRIDE;
        uint32_t magic = virtio_read(probe, VIRTIO_MMIO_MAGIC_VALUE);
        if (magic != VIRTIO_MAGIC) continue;

        uint32_t ver = virtio_read(probe, VIRTIO_MMIO_VERSION);
        if (ver != 1 && ver != 2) continue;

        uint32_t dev_id = virtio_read(probe, VIRTIO_MMIO_DEVICE_ID);
        if (dev_id == target_device_id) {
            if (found < skip_count) {
                found++;
                continue;
            }

            vt->mmio_base = probe;
            vt->version = ver;
            vt->transport_idx = i;
            vt->device_id = dev_id;
            return 0;
        }
    }

    return -1;
}

// ============================================================================
// Device Initialization (reset + negotiate, no queues yet)
// ============================================================================

int virtio_device_init(VirtioTransport* vt, uint32_t target_device_id,
                        uint32_t driver_features) {
    (void)target_device_id;
    uintptr_t base = vt->mmio_base;

    // Reset
    virtio_write(base, VIRTIO_MMIO_STATUS, 0);

    // Acknowledge
    virtio_write(base, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);

    // Driver
    virtio_write(base, VIRTIO_MMIO_STATUS,
                 VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    // Negotiate features: accept only the bits the driver supports
    virtio_write(base, VIRTIO_MMIO_DRIVER_FEATURES, driver_features);

    if (vt->version == 2) {
        // Set FEATURES_OK and verify it stuck
        virtio_write(base, VIRTIO_MMIO_STATUS,
                     VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                     VIRTIO_STATUS_FEATURES_OK);
        uint32_t status = virtio_read(base, VIRTIO_MMIO_STATUS);
        if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
            virtio_write(base, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
            return -1;
        }
    }

    return 0;
}

// ============================================================================
// Queue Setup
// ============================================================================

int virtio_setup_queue(VirtioTransport* vt, uint32_t queue_sel, uint32_t desired_size) {
    uintptr_t base = vt->mmio_base;

    virtio_write(base, VIRTIO_MMIO_QUEUE_SEL, queue_sel);
    uint32_t queue_max = virtio_read(base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (queue_max == 0) {
        // Device doesn't support this queue
        return -1;
    }

    uint32_t queue_num = queue_max < desired_size ? queue_max : desired_size;

    if (vt->version == 1) {
        virtio_write(base, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
    }

    virtio_write(base, VIRTIO_MMIO_QUEUE_NUM, queue_num);

    // Allocate vring memory
    size_t mem_size = virtio_vring_mem_size(queue_num);
    void* vring_mem = virtio_alloc_vring(mem_size);
    if (!vring_mem) return -1;

    // Set up vring pointers
    VirtioVringDesc* desc;
    VirtioVringAvail* avail;
    VirtioVringUsed* used;
    virtio_vring_setup(vring_mem, queue_num, &desc, &avail, &used);

    // Write addresses to device
    if (vt->version == 1) {
        virtio_write(base, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
        virtio_write(base, VIRTIO_MMIO_QUEUE_ALIGN, 4096);
        virtio_write(base, VIRTIO_MMIO_QUEUE_PFN,
                     (uint32_t)((uintptr_t)vring_mem >> 12));
    } else {
        uintptr_t desc_addr = (uintptr_t)desc;
        uintptr_t avail_addr = (uintptr_t)avail;
        uintptr_t used_addr = (uintptr_t)used;
        virtio_write(base, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_READY, 1);
    }

    // Fill transport state
    vt->queue_sel = queue_sel;
    vt->vring_mem = vring_mem;
    vt->vring_mem_size = mem_size;
    vt->desc = desc;
    vt->avail = avail;
    vt->used = used;
    vt->avail_idx = 0;
    vt->used_idx = 0;
    vt->queue_size = queue_num;

    return 0;
}

// ============================================================================
// Descriptor Submission and Completion
// ============================================================================

void virtio_submit(VirtioTransport* vt, uint16_t desc_idx) {
    vt->avail->ring[vt->avail_idx % vt->queue_size] = desc_idx;
    __asm__ volatile("dmb ish" ::: "memory");
    vt->avail->idx = vt->avail_idx + 1;
    vt->avail_idx++;
    __asm__ volatile("dmb ish" ::: "memory");
    virtio_write(vt->mmio_base, VIRTIO_MMIO_QUEUE_NOTIFY, vt->queue_sel);
}

int virtio_poll_completion(VirtioTransport* vt, int timeout_cycles) {
    uint16_t target = vt->used_idx + 1;
    for (int i = 0; i < timeout_cycles; i++) {
        if (vt->used->idx >= target) {
            int desc_idx = (int)vt->used->ring[vt->used_idx % vt->queue_size].id;
            vt->used_idx = target;
            return desc_idx;
        }
    }
    // Timeout — still consume the entry if it completed at the last moment
    if (vt->used->idx >= target) {
        int desc_idx = (int)vt->used->ring[vt->used_idx % vt->queue_size].id;
        vt->used_idx = target;
        return desc_idx;
    }
    return -1;
}

// ============================================================================
// Driver OK
// ============================================================================

void virtio_driver_ok(VirtioTransport* vt) {
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                      VIRTIO_STATUS_DRIVER_OK;
    if (vt->version == 2) status |= VIRTIO_STATUS_FEATURES_OK;
    virtio_write(vt->mmio_base, VIRTIO_MMIO_STATUS, status);
}

// ============================================================================
// Interrupt Helpers
// ============================================================================

int virtio_register_irq(VirtioTransport* vt, uint32_t spi_base,
                         void (*handler)(uint32_t intid, void* ctx), void* ctx) {
    uint32_t spi_id = spi_base + vt->transport_idx;
    gic_enable_spi(spi_id, 0xA0);
    return irq_register(spi_id, handler, ctx);
}

void virtio_ack_interrupt(VirtioTransport* vt) {
    uint32_t istatus = virtio_read(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_STATUS);
    virtio_write(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_ACK, istatus);
}

uint32_t virtio_interrupt_status(VirtioTransport* vt) {
    return virtio_read(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_STATUS);
}
