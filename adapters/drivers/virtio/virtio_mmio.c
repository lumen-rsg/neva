//
// Shared Virtio-MMIO Transport Layer for Neva OS (ARM64)
//
// Implements common virtio-mmio device scanning, initialization, and
// virtqueue management shared by all virtio device drivers.
//

#include "drivers/virtio/virtio_mmio.h"
#include "debug.h"
#include "pmm.h"
#include "irq_controller.h"
#include "irq.h"
#include <stdint.h>
#include <stddef.h>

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
    if (num == 0 || num > 32768 || (num & (num - 1)) != 0) return 0;

    size_t desc_size = num * sizeof(VirtioVringDesc);
    // Available ring: flags(2) + idx(2) + ring[num](num*2) + used_event(2)
    size_t avail_size = 6 + (size_t)num * sizeof(uint16_t);
    // Used ring: flags(2) + idx(2) + ring[num](num*8) + avail_event(2)
    size_t used_size = 6 + (size_t)num * sizeof(VirtioVringUsedElem);

    // Align used ring start to page boundary per legacy virtio spec
    if (desc_size > SIZE_MAX - avail_size) return 0;
    size_t total = desc_size + avail_size;
    if (total > SIZE_MAX - 4095) return 0;
    total = (total + 4095) & ~(size_t)4095;
    if (total > SIZE_MAX - used_size) return 0;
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

void* virtio_dma_alloc(size_t size, int* out_order) {
    if (!out_order || size == 0 || size > SIZE_MAX - (PAGE_SIZE - 1)) return NULL;
    size_t num_pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (num_pages == 0 || num_pages > ((size_t)1 << BUDDY_MAX_ORDER)) return NULL;

    int order = 0;
    while (((size_t)1 << order) < num_pages) order++;

    uintptr_t phys = pmm_alloc_pages(order);
    if (phys == 0) return NULL;
    if ((phys & (PAGE_SIZE - 1)) != 0) {
        pmm_free_pages(phys, order);
        return NULL;
    }

    *out_order = order;
    return (void*)phys;
}

void virtio_dma_free(void* buffer, int order) {
    if (!buffer || order < 0 || order > BUDDY_MAX_ORDER) return;
    pmm_free_pages((uintptr_t)buffer, order);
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
            vt->requested_features = 0;
            vt->negotiated_features = 0;
            vt->vring_mem = NULL;
            vt->vring_mem_size = 0;
            vt->vring_order = -1;
            vt->desc = NULL;
            vt->avail = NULL;
            vt->used = NULL;
            vt->avail_idx = 0;
            vt->used_idx = 0;
            vt->queue_size = 0;
            vt->failed = 0;
            spinlock_init(&vt->queue_lock);
            return 0;
        }
    }

    return -1;
}

// ============================================================================
// Device Initialization (reset + negotiate, no queues yet)
// ============================================================================

int virtio_device_reset(VirtioTransport* vt, int timeout_cycles) {
    if (!vt || timeout_cycles <= 0) return -1;

    virtio_write(vt->mmio_base, VIRTIO_MMIO_STATUS, 0);
    for (int i = 0; i < timeout_cycles; i++) {
        if (virtio_read(vt->mmio_base, VIRTIO_MMIO_STATUS) == 0) {
            vt->failed = 1;
            return 0;
        }
    }
    vt->failed = 1;
    return -1;
}

static uint64_t virtio_read_device_features(uintptr_t base, uint32_t version) {
    virtio_write(base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t features = virtio_read(base, VIRTIO_MMIO_DEVICE_FEATURES);
    if (version == 2) {
        virtio_write(base, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
        features |= (uint64_t)virtio_read(base, VIRTIO_MMIO_DEVICE_FEATURES) << 32;
    }
    return features;
}

int virtio_device_init(VirtioTransport* vt, uint32_t target_device_id,
                       uint64_t driver_features) {
    if (!vt || vt->device_id != target_device_id
        || virtio_read(vt->mmio_base, VIRTIO_MMIO_DEVICE_ID) != target_device_id) {
        return -1;
    }
    uintptr_t base = vt->mmio_base;

    // Reset
    if (virtio_device_reset(vt, 1000000) < 0) return -1;

    // Acknowledge
    virtio_write(base, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_ACKNOWLEDGE);

    // Driver
    virtio_write(base, VIRTIO_MMIO_STATUS,
                 VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);

    // Negotiate every 32-bit feature page. Modern devices are unsafe without
    // VIRTIO_F_VERSION_1 because the driver uses the non-legacy queue layout.
    uint64_t device_features = virtio_read_device_features(base, vt->version);
    if (vt->version == 2 && !(device_features & VIRTIO_F_VERSION_1)) {
        virtio_write(base, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
        vt->failed = 1;
        return -1;
    }

    uint64_t accepted = device_features & driver_features;
    if (vt->version == 2) accepted |= VIRTIO_F_VERSION_1;

    virtio_write(base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    virtio_write(base, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)accepted);
    if (vt->version == 2) {
        virtio_write(base, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
        virtio_write(base, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(accepted >> 32));
    }

    if (vt->version == 2) {
        // Set FEATURES_OK and verify it stuck
        virtio_write(base, VIRTIO_MMIO_STATUS,
                     VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                     VIRTIO_STATUS_FEATURES_OK);
        uint32_t status = virtio_read(base, VIRTIO_MMIO_STATUS);
        if (!(status & VIRTIO_STATUS_FEATURES_OK)) {
            virtio_write(base, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
            vt->failed = 1;
            return -1;
        }
    }

    vt->requested_features = driver_features;
    vt->negotiated_features = accepted;
    vt->failed = 0;
    return 0;
}

// ============================================================================
// Queue Setup
// ============================================================================

int virtio_setup_queue(VirtioTransport* vt, uint32_t queue_sel, uint32_t desired_size) {
    if (!vt || vt->failed || desired_size == 0) return -1;
    uintptr_t base = vt->mmio_base;

    virtio_write(base, VIRTIO_MMIO_QUEUE_SEL, queue_sel);
    uint32_t queue_max = virtio_read(base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (queue_max == 0) {
        // Device doesn't support this queue
        return -1;
    }

    uint32_t queue_num = queue_max < desired_size ? queue_max : desired_size;
    if ((queue_num & (queue_num - 1)) != 0) return -1;
    if (vt->version == 2 && virtio_read(base, VIRTIO_MMIO_QUEUE_READY) != 0) return -1;

    if (vt->version == 1) {
        virtio_write(base, VIRTIO_MMIO_GUEST_PAGE_SIZE, 4096);
    }

    virtio_write(base, VIRTIO_MMIO_QUEUE_NUM, queue_num);

    // Allocate vring memory
    size_t mem_size = virtio_vring_mem_size(queue_num);
    int vring_order = -1;
    void* vring_mem = virtio_dma_alloc(mem_size, &vring_order);
    if (!vring_mem) return -1;

    // Set up vring pointers
    VirtioVringDesc* desc;
    VirtioVringAvail* avail;
    VirtioVringUsed* used;
    virtio_vring_setup(vring_mem, queue_num, &desc, &avail, &used);

    // Write addresses to device
    if (vt->version == 1) {
        if (((uintptr_t)vring_mem >> PAGE_SHIFT) > UINT32_MAX) {
            virtio_dma_free(vring_mem, vring_order);
            return -1;
        }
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
    vt->vring_order = vring_order;
    vt->desc = desc;
    vt->avail = avail;
    vt->used = used;
    vt->avail_idx = 0;
    vt->used_idx = 0;
    vt->queue_size = queue_num;
    spinlock_init(&vt->queue_lock);

    return 0;
}

// ============================================================================
// Descriptor Submission and Completion
// ============================================================================

void virtio_submit(VirtioTransport* vt, uint16_t desc_idx) {
    vt->avail->ring[vt->avail_idx % vt->queue_size] = desc_idx;
    virtio_dma_barrier();
    vt->avail->idx = vt->avail_idx + 1;
    vt->avail_idx++;
    virtio_dma_barrier();
    virtio_write(vt->mmio_base, VIRTIO_MMIO_QUEUE_NOTIFY, vt->queue_sel);
}

int virtio_poll_completion(VirtioTransport* vt, int timeout_cycles) {
    if (!vt || vt->failed || !vt->used || vt->queue_size == 0 || timeout_cycles <= 0) {
        return -1;
    }
    for (int i = 0; i < timeout_cycles; i++) {
        if (vt->used->idx != vt->used_idx) {
            virtio_dma_barrier();
            int desc_idx = (int)vt->used->ring[vt->used_idx % vt->queue_size].id;
            if ((uint32_t)desc_idx >= vt->queue_size) return -1;
            vt->used_idx++;
            return desc_idx;
        }
    }
    // Timeout — still consume the entry if it completed at the last moment
    if (vt->used->idx != vt->used_idx) {
        virtio_dma_barrier();
        int desc_idx = (int)vt->used->ring[vt->used_idx % vt->queue_size].id;
        if ((uint32_t)desc_idx >= vt->queue_size) return -1;
        vt->used_idx++;
        return desc_idx;
    }
    return -1;
}

static int virtio_program_existing_queue(VirtioTransport* vt) {
    uintptr_t base = vt->mmio_base;
    virtio_write(base, VIRTIO_MMIO_QUEUE_SEL, vt->queue_sel);
    uint32_t queue_max = virtio_read(base, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (queue_max < vt->queue_size) return -1;

    virtio_write(base, VIRTIO_MMIO_QUEUE_NUM, vt->queue_size);
    if (vt->version == 1) {
        if (((uintptr_t)vt->vring_mem >> PAGE_SHIFT) > UINT32_MAX) return -1;
        virtio_write(base, VIRTIO_MMIO_GUEST_PAGE_SIZE, PAGE_SIZE);
        virtio_write(base, VIRTIO_MMIO_QUEUE_ALIGN, PAGE_SIZE);
        virtio_write(base, VIRTIO_MMIO_QUEUE_PFN,
                     (uint32_t)((uintptr_t)vt->vring_mem >> PAGE_SHIFT));
    } else {
        uintptr_t desc_addr = (uintptr_t)vt->desc;
        uintptr_t avail_addr = (uintptr_t)vt->avail;
        uintptr_t used_addr = (uintptr_t)vt->used;
        virtio_write(base, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used_addr);
        virtio_write(base, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used_addr >> 32));
        virtio_write(base, VIRTIO_MMIO_QUEUE_READY, 1);
    }
    return 0;
}

int virtio_recover_queue(VirtioTransport* vt) {
    if (!vt || !vt->vring_mem || vt->vring_mem_size == 0 || vt->queue_size == 0) {
        return -1;
    }

    if (virtio_device_init(vt, vt->device_id, vt->requested_features) < 0) return -1;

    virtio_vring_setup(vt->vring_mem, vt->queue_size,
                       &vt->desc, &vt->avail, &vt->used);
    vt->avail_idx = 0;
    vt->used_idx = 0;
    if (virtio_program_existing_queue(vt) < 0) {
        virtio_device_reset(vt, 1000000);
        return -1;
    }
    virtio_driver_ok(vt);
    return 0;
}

// ============================================================================
// Driver OK
// ============================================================================

void virtio_driver_ok(VirtioTransport* vt) {
    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER |
                      VIRTIO_STATUS_DRIVER_OK;
    if (vt->version == 2) status |= VIRTIO_STATUS_FEATURES_OK;
    virtio_write(vt->mmio_base, VIRTIO_MMIO_STATUS, status);
    vt->failed = 0;
}

// ============================================================================
// Interrupt Helpers
// ============================================================================

int virtio_register_irq(VirtioTransport* vt, uint32_t spi_base,
                         void (*handler)(uint32_t intid, void* ctx), void* ctx) {
    uint32_t spi_id = spi_base + vt->transport_idx;
    if (irq_register(spi_id, handler, ctx) < 0) return -1;
    irq_controller_enable_line(spi_id, 0xA0, 0);
    return 0;
}

void virtio_ack_interrupt(VirtioTransport* vt) {
    uint32_t istatus = virtio_read(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_STATUS);
    virtio_write(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_ACK, istatus);
}

uint32_t virtio_interrupt_status(VirtioTransport* vt) {
    return virtio_read(vt->mmio_base, VIRTIO_MMIO_INTERRUPT_STATUS);
}
