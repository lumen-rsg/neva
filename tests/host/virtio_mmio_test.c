#include "drivers/virtio/virtio_mmio.h"
#include "pmm.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t device_id;
    uint64_t device_features;
    uint32_t device_features_sel;
    uint32_t driver_features_sel;
    uint32_t driver_features[2];
    uint32_t status;
    uint32_t queue_num_max;
    uint32_t queue_num;
    uint32_t queue_ready;
    uint32_t queue_desc_low;
    uint32_t queue_desc_high;
    uint32_t queue_avail_low;
    uint32_t queue_avail_high;
    uint32_t queue_used_low;
    uint32_t queue_used_high;
    int reject_features;
    int reset_stuck;
} FakeDevice;

static FakeDevice fake;
static void* last_allocation;
static int last_order = -1;

static void fail(const char* message) {
    fprintf(stderr, "virtio_mmio_test: %s\n", message);
    exit(1);
}

static void reset_fake(uint64_t features) {
    memset(&fake, 0, sizeof(fake));
    fake.device_id = VIRTIO_DEVICE_ID_BLK;
    fake.device_features = features;
    fake.queue_num_max = 8;
}

static VirtioTransport make_transport(void) {
    VirtioTransport vt;
    memset(&vt, 0, sizeof(vt));
    vt.mmio_base = 0x1000;
    vt.version = 2;
    vt.device_id = VIRTIO_DEVICE_ID_BLK;
    vt.vring_order = -1;
    spinlock_init(&vt.queue_lock);
    return vt;
}

uint32_t virtio_read(uintptr_t base, uint32_t offset) {
    (void)base;
    switch (offset) {
    case VIRTIO_MMIO_DEVICE_ID: return fake.device_id;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return (uint32_t)(fake.device_features >> (fake.device_features_sel * 32));
    case VIRTIO_MMIO_STATUS: return fake.status;
    case VIRTIO_MMIO_QUEUE_NUM_MAX: return fake.queue_num_max;
    case VIRTIO_MMIO_QUEUE_READY: return fake.queue_ready;
    default: return 0;
    }
}

void virtio_write(uintptr_t base, uint32_t offset, uint32_t value) {
    (void)base;
    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        fake.device_features_sel = value;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        fake.driver_features_sel = value;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (fake.driver_features_sel < 2) fake.driver_features[fake.driver_features_sel] = value;
        break;
    case VIRTIO_MMIO_STATUS:
        if (value == 0) {
            if (!fake.reset_stuck) {
                fake.status = 0;
                fake.queue_ready = 0;
            }
        } else if ((value & VIRTIO_STATUS_FEATURES_OK)
                   && (fake.reject_features
                       || !(fake.driver_features[1] & 1U))) {
            fake.status = value & ~VIRTIO_STATUS_FEATURES_OK;
        } else {
            fake.status = value;
        }
        break;
    case VIRTIO_MMIO_QUEUE_NUM: fake.queue_num = value; break;
    case VIRTIO_MMIO_QUEUE_READY: fake.queue_ready = value; break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW: fake.queue_desc_low = value; break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH: fake.queue_desc_high = value; break;
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW: fake.queue_avail_low = value; break;
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH: fake.queue_avail_high = value; break;
    case VIRTIO_MMIO_QUEUE_USED_LOW: fake.queue_used_low = value; break;
    case VIRTIO_MMIO_QUEUE_USED_HIGH: fake.queue_used_high = value; break;
    default: break;
    }
}

uintptr_t pmm_alloc_pages(int order) {
    size_t size = (size_t)PAGE_SIZE << order;
    last_allocation = aligned_alloc(PAGE_SIZE, size);
    if (!last_allocation) return 0;
    memset(last_allocation, 0, size);
    last_order = order;
    return (uintptr_t)last_allocation;
}

void pmm_free_pages(uintptr_t paddr, int order) {
    if ((void*)paddr != last_allocation || order != last_order) {
        fail("vring released with the wrong PMM allocation contract");
    }
    free((void*)paddr);
    last_allocation = NULL;
    last_order = -1;
}

void irq_controller_enable_line(uint32_t intid, uint8_t priority,
                                int level_triggered) {
    (void)intid;
    (void)priority;
    (void)level_triggered;
}

int irq_register(uint32_t intid, void (*handler)(uint32_t, void*), void* ctx) {
    (void)intid;
    (void)handler;
    (void)ctx;
    return 0;
}

int main(void) {
    if (virtio_vring_mem_size(0) != 0 || virtio_vring_mem_size(3) != 0
        || virtio_vring_mem_size(65536) != 0) {
        fail("invalid queue sizes were accepted");
    }

    reset_fake(VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS);
    VirtioTransport vt = make_transport();
    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, VIRTIO_NET_F_MAC) != 0) {
        fail("modern feature negotiation failed");
    }
    if (vt.negotiated_features != (VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC)
        || fake.driver_features[0] != (uint32_t)VIRTIO_NET_F_MAC
        || fake.driver_features[1] != 1) {
        fail("64-bit feature pages were negotiated incorrectly");
    }

    reset_fake(VIRTIO_NET_F_MAC);
    vt = make_transport();
    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, VIRTIO_NET_F_MAC) == 0
        || !(fake.status & VIRTIO_STATUS_FAILED)) {
        fail("modern device without VERSION_1 was accepted");
    }

    reset_fake(VIRTIO_F_VERSION_1 | VIRTIO_NET_F_MAC);
    fake.reject_features = 1;
    vt = make_transport();
    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, VIRTIO_NET_F_MAC) == 0) {
        fail("device rejection of FEATURES_OK was ignored");
    }

    reset_fake(VIRTIO_F_VERSION_1);
    fake.reset_stuck = 1;
    fake.status = VIRTIO_STATUS_DRIVER_OK;
    vt = make_transport();
    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, 0) == 0) {
        fail("stuck device reset was accepted");
    }

    reset_fake(VIRTIO_F_VERSION_1);
    vt = make_transport();
    if (virtio_device_init(&vt, VIRTIO_DEVICE_ID_BLK, 0) != 0
        || virtio_setup_queue(&vt, 0, 8) != 0) {
        fail("queue initialization failed");
    }
    if (((uintptr_t)vt.vring_mem & (PAGE_SIZE - 1)) != 0 || vt.vring_order != 1
        || last_order != 1 || fake.queue_num != 8 || fake.queue_ready != 1) {
        fail("vring is not an explicit aligned contiguous PMM allocation");
    }
    uint64_t desc_addr = ((uint64_t)fake.queue_desc_high << 32) | fake.queue_desc_low;
    uint64_t avail_addr = ((uint64_t)fake.queue_avail_high << 32) | fake.queue_avail_low;
    uint64_t used_addr = ((uint64_t)fake.queue_used_high << 32) | fake.queue_used_low;
    if (desc_addr != (uintptr_t)vt.desc || avail_addr != (uintptr_t)vt.avail
        || used_addr != (uintptr_t)vt.used) {
        fail("modern queue addresses were truncated");
    }

    void* original_vring = vt.vring_mem;
    if (virtio_poll_completion(&vt, 2) != -1) fail("timeout was not reported");
    if (virtio_recover_queue(&vt) != 0 || vt.failed || vt.vring_mem != original_vring
        || vt.avail_idx != 0 || vt.used_idx != 0 || fake.queue_ready != 1) {
        fail("single-queue timeout recovery failed");
    }

    virtio_submit(&vt, 0);
    vt.used->ring[0].id = 0;
    vt.used->idx = 1;
    if (virtio_poll_completion(&vt, 2) != 0 || vt.used_idx != 1) {
        fail("recovered queue did not complete a request");
    }

    vt.used_idx = UINT16_MAX;
    vt.used->idx = 0;
    vt.used->ring[UINT16_MAX % vt.queue_size].id = 0;
    if (virtio_poll_completion(&vt, 2) != 0 || vt.used_idx != 0) {
        fail("used index wrap was treated as a stale completion");
    }

    vt.used->ring[0].id = vt.queue_size;
    vt.used->idx = 1;
    if (virtio_poll_completion(&vt, 2) != -1) {
        fail("out-of-range used descriptor ID was accepted");
    }

    virtio_dma_free(vt.vring_mem, vt.vring_order);
    puts("virtio_mmio_test: PASS");
    return 0;
}
