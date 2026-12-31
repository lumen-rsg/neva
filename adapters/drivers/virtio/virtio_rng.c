#include "hw_rng.h"
#include "arch_cpu.h"
#include "arch_mmu.h"
#include "dtb.h"
#include "kernel_address.h"
#include "kernel_platform.h"
#include "physical_access.h"
#include "pmm.h"
#include "spinlock.h"

#define VRNG_MMIO_FALLBACK_BASE   0x0A000000UL
#define VRNG_MMIO_STRIDE          0x200UL
#define VRNG_MMIO_MAGIC           0x000U
#define VRNG_MMIO_VERSION         0x004U
#define VRNG_MMIO_DEVICE_ID       0x008U
#define VRNG_MMIO_DEV_FEAT        0x010U
#define VRNG_MMIO_DEV_FEAT_SEL    0x014U
#define VRNG_MMIO_DRV_FEAT        0x020U
#define VRNG_MMIO_DRV_FEAT_SEL    0x024U
#define VRNG_MMIO_GUEST_PAGE_SIZE 0x028U
#define VRNG_MMIO_QUEUE_SEL       0x030U
#define VRNG_MMIO_QUEUE_NUM_MAX   0x034U
#define VRNG_MMIO_QUEUE_NUM       0x038U
#define VRNG_MMIO_QUEUE_ALIGN     0x03CU
#define VRNG_MMIO_QUEUE_PFN       0x040U
#define VRNG_MMIO_QUEUE_READY     0x044U
#define VRNG_MMIO_QUEUE_NOTIFY    0x050U
#define VRNG_MMIO_INT_STATUS      0x060U
#define VRNG_MMIO_INT_ACK         0x064U
#define VRNG_MMIO_STATUS          0x070U
#define VRNG_MMIO_DESC_LOW        0x080U
#define VRNG_MMIO_DESC_HIGH       0x084U
#define VRNG_MMIO_AVAIL_LOW       0x090U
#define VRNG_MMIO_AVAIL_HIGH      0x094U
#define VRNG_MMIO_USED_LOW        0x0A0U
#define VRNG_MMIO_USED_HIGH       0x0A4U

#define VRNG_MAGIC_VALUE          0x74726976U
#define VRNG_DEVICE_ID_ENTROPY    4U
#define VRNG_STATUS_ACK           1U
#define VRNG_STATUS_DRIVER        2U
#define VRNG_STATUS_DRIVER_OK     4U
#define VRNG_STATUS_FEATURES_OK   8U
#define VRNG_STATUS_FAILED        128U
#define VRNG_DESC_F_WRITE         2U
#define VRNG_QUEUE_DESIRED        8U
#define VRNG_DMA_BUF_OFFSET       5120U
#define VRNG_DMA_BUF_MAX          1024U

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} VrngDesc;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VRNG_QUEUE_DESIRED];
    uint16_t used_event;
} VrngAvail;

typedef struct {
    uint32_t id;
    uint32_t len;
} VrngUsedElem;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    VrngUsedElem ring[VRNG_QUEUE_DESIRED];
} VrngUsed;

_Alignas(64) static SpinLock g_vrng_lock;
static int g_vrng_lock_init = 0;
static uintptr_t g_vrng_mmio_phys = 0;
static uintptr_t g_vrng_ring_phys = 0;
static uint8_t* g_vrng_ring_va = NULL;
static uint32_t g_vrng_queue_num = 0;
static uint16_t g_vrng_avail_idx = 0;
static uint16_t g_vrng_used_idx = 0;
static int g_vrng_active = 0;
static int g_vrng_in_flight = 0;
static uint32_t g_vrng_in_flight_len = 0;
static uint32_t g_vrng_seq = 0;

static void vrng_zero(volatile void* ptr, size_t len) {
    uintptr_t addr = (uintptr_t)ptr;
    size_t i = 0;
    if ((addr & 7U) == 0U) {
        volatile uint64_t* p64 = (volatile uint64_t*)ptr;
        size_t words = len / sizeof(uint64_t);
        for (size_t w = 0; w < words; w++) p64[w] = 0ULL;
        i = words * sizeof(uint64_t);
    }
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (; i < len; i++) p[i] = 0;
}

static inline uint32_t vrng_read32(uintptr_t phys, uint32_t offset) {
    return *(volatile uint32_t*)mmio_to_kernel(phys + offset);
}

static inline void vrng_write32(uintptr_t phys, uint32_t offset, uint32_t val) {
    *(volatile uint32_t*)mmio_to_kernel(phys + offset) = val;
}

static int vrng_reset(uintptr_t phys) {
    vrng_write32(phys, VRNG_MMIO_STATUS, 0);
    for (int i = 0; i < 1000000; i++) {
        if (vrng_read32(phys, VRNG_MMIO_STATUS) == 0) return 0;
    }
    return -1;
}

// Returns 1 if the in-flight descriptor completed (even with 0 bytes),
// or 0 if hardware has not yet produced a used entry.
static int vrng_collect_locked(uint8_t* dst, uint32_t req_len, size_t* out_got) {
    *out_got = 0;
    volatile VrngUsed* used = (volatile VrngUsed*)(g_vrng_ring_va + 4096U);
    uint8_t* dma_va = g_vrng_ring_va + VRNG_DMA_BUF_OFFSET;
    if (kernel_platform()->dma_noncoherent) {
        arch_dma_invalidate_range((uintptr_t)(g_vrng_ring_va + 4096U),
                                  sizeof(VrngUsed));
    }
    arch_memory_barrier_system();
    uint16_t cur_used = __atomic_load_n(&g_vrng_used_idx, __ATOMIC_RELAXED);
    if (used->idx == cur_used) return 0;

    uint32_t u_len = used->ring[cur_used % g_vrng_queue_num].len;
    __atomic_store_n(&g_vrng_used_idx, (uint16_t)(cur_used + 1U),
                     __ATOMIC_RELAXED);
    uint32_t ack = vrng_read32(g_vrng_mmio_phys, VRNG_MMIO_INT_STATUS);
    if (ack) vrng_write32(g_vrng_mmio_phys, VRNG_MMIO_INT_ACK, ack);
    uint32_t wipe_len = g_vrng_in_flight_len;
    if (u_len > wipe_len) u_len = wipe_len;
    if (u_len > req_len) u_len = req_len;
    if (kernel_platform()->dma_noncoherent && u_len > 0U) {
        arch_dma_invalidate_range((uintptr_t)dma_va, u_len);
    }
    if (u_len > 0U) {
        __builtin_memcpy(dst, dma_va, u_len);
    }
    vrng_zero(dma_va, wipe_len > 0U ? wipe_len : VRNG_DMA_BUF_MAX);
    *out_got = u_len;
    return 1;
}

static size_t vrng_read_safe(uint8_t* dst, uint32_t req_len) {
    if (!dst || req_len == 0) return 0;
    if (req_len > VRNG_DMA_BUF_MAX) req_len = VRNG_DMA_BUF_MAX;

    uint64_t flags = spinlock_acquire_irqsave(&g_vrng_lock);
    if (!g_vrng_active) {
        spinlock_release(&g_vrng_lock);
        spinlock_irq_restore(flags);
        return 0;
    }
    if (__atomic_load_n(&g_vrng_in_flight, __ATOMIC_RELAXED)) {
        // A prior call timed out with a live descriptor in hardware; collect
        // it if now complete without overwriting the pending descriptor.
        size_t got = 0;
        if (vrng_collect_locked(dst, req_len, &got)) {
            __atomic_store_n(&g_vrng_in_flight, 0, __ATOMIC_RELEASE);
            g_vrng_in_flight_len = 0;
        }
        spinlock_release(&g_vrng_lock);
        spinlock_irq_restore(flags);
        return got;
    }
    uint32_t my_seq = __atomic_load_n(&g_vrng_seq, __ATOMIC_RELAXED) + 1U;
    __atomic_store_n(&g_vrng_seq, my_seq, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vrng_in_flight, 1, __ATOMIC_RELEASE);
    g_vrng_in_flight_len = req_len;

    volatile VrngDesc* desc = (volatile VrngDesc*)g_vrng_ring_va;
    volatile VrngAvail* avail = (volatile VrngAvail*)(g_vrng_ring_va + 128U);
    uintptr_t dma_phys = g_vrng_ring_phys + VRNG_DMA_BUF_OFFSET;

    desc[0].addr = (uint64_t)dma_phys;
    desc[0].len = req_len;
    desc[0].flags = VRNG_DESC_F_WRITE;
    desc[0].next = 0;

    avail->ring[g_vrng_avail_idx % g_vrng_queue_num] = 0;
    arch_memory_barrier_system();
    g_vrng_avail_idx++;
    avail->idx = g_vrng_avail_idx;
    if (kernel_platform()->dma_noncoherent) {
        arch_dma_clean_range((uintptr_t)g_vrng_ring_va, 256U);
    }
    arch_memory_barrier_system();

    vrng_write32(g_vrng_mmio_phys, VRNG_MMIO_QUEUE_NOTIFY, 0);

    // Fast path: QEMU completes synchronously during QUEUE_NOTIFY. Cap
    // IRQ-masked spinning tightly so interrupts are never starved.
    for (int i = 0; i < 256; i++) {
        size_t got = 0;
        if (vrng_collect_locked(dst, req_len, &got)) {
            __atomic_store_n(&g_vrng_in_flight, 0, __ATOMIC_RELEASE);
            g_vrng_in_flight_len = 0;
            spinlock_release(&g_vrng_lock);
            spinlock_irq_restore(flags);
            return got;
        }
    }
    spinlock_release(&g_vrng_lock);
    spinlock_irq_restore(flags);

    // Slow path for asynchronous devices: poll with lock released and IRQs
    // enabled, taking the lock only when used->idx advances or state changes.
    volatile VrngUsed* used = (volatile VrngUsed*)(g_vrng_ring_va + 4096U);
    int noncoherent = kernel_platform()->dma_noncoherent;
    for (int round = 0; round < 10000; round++) {
        if (!__atomic_load_n(&g_vrng_in_flight, __ATOMIC_ACQUIRE)
            || __atomic_load_n(&g_vrng_seq, __ATOMIC_ACQUIRE) != my_seq) {
            return 0;
        }
        if (noncoherent) {
            arch_dma_invalidate_range((uintptr_t)(g_vrng_ring_va + 4096U),
                                      sizeof(VrngUsed));
        }
        arch_memory_barrier_system();
        if (used->idx == __atomic_load_n(&g_vrng_used_idx, __ATOMIC_RELAXED)) {
            continue;
        }
        flags = spinlock_acquire_irqsave(&g_vrng_lock);
        if (!__atomic_load_n(&g_vrng_in_flight, __ATOMIC_RELAXED)
            || __atomic_load_n(&g_vrng_seq, __ATOMIC_RELAXED) != my_seq) {
            spinlock_release(&g_vrng_lock);
            spinlock_irq_restore(flags);
            return 0;
        }
        size_t got = 0;
        if (vrng_collect_locked(dst, req_len, &got)) {
            __atomic_store_n(&g_vrng_in_flight, 0, __ATOMIC_RELEASE);
            g_vrng_in_flight_len = 0;
            spinlock_release(&g_vrng_lock);
            spinlock_irq_restore(flags);
            return got;
        }
        spinlock_release(&g_vrng_lock);
        spinlock_irq_restore(flags);
    }

    // On timeout, keep g_vrng_in_flight = 1 so no later caller overwrites the
    // live pending descriptor while hardware may still DMA into dma_va.
    flags = spinlock_acquire_irqsave(&g_vrng_lock);
    size_t got = 0;
    if (__atomic_load_n(&g_vrng_in_flight, __ATOMIC_RELAXED)
        && __atomic_load_n(&g_vrng_seq, __ATOMIC_RELAXED) == my_seq
        && vrng_collect_locked(dst, req_len, &got)) {
        __atomic_store_n(&g_vrng_in_flight, 0, __ATOMIC_RELEASE);
        g_vrng_in_flight_len = 0;
    }
    spinlock_release(&g_vrng_lock);
    spinlock_irq_restore(flags);
    return got;
}

int platform_hw_rng_init(const DeviceInfo* info) {
    if (kernel_platform()->rk3588) return -1;
    if (!g_vrng_lock_init) {
        spinlock_init(&g_vrng_lock);
        g_vrng_lock_init = 1;
    }

    const DtbInfo* hw =
        (info && info->valid) ? (const DtbInfo*)info->platform_handle : NULL;
    uintptr_t base = (hw && hw->virtio_mmio_base) ? hw->virtio_mmio_base : VRNG_MMIO_FALLBACK_BASE;
    uint32_t count = (hw && hw->virtio_mmio_count) ? hw->virtio_mmio_count : 32U;
    if (count > 32U) count = 32U;

    for (uint32_t i = 0; i < count; i++) {
        uintptr_t phys = base + (uintptr_t)i * VRNG_MMIO_STRIDE;
        if (vrng_read32(phys, VRNG_MMIO_MAGIC) != VRNG_MAGIC_VALUE) continue;
        uint32_t ver = vrng_read32(phys, VRNG_MMIO_VERSION);
        if (ver != 1U && ver != 2U) continue;
        if (vrng_read32(phys, VRNG_MMIO_DEVICE_ID) != VRNG_DEVICE_ID_ENTROPY) continue;

        if (vrng_reset(phys) < 0) continue;
        vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_ACK);
        vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_ACK | VRNG_STATUS_DRIVER);

        if (ver == 2U) {
            vrng_write32(phys, VRNG_MMIO_DEV_FEAT_SEL, 1);
            uint32_t hi = vrng_read32(phys, VRNG_MMIO_DEV_FEAT);
            if (!(hi & 1U)) {
                vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_FAILED);
                continue;
            }
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT_SEL, 0);
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT, 0);
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT_SEL, 1);
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT, 1U);
            vrng_write32(phys, VRNG_MMIO_STATUS,
                         VRNG_STATUS_ACK | VRNG_STATUS_DRIVER | VRNG_STATUS_FEATURES_OK);
            if (!(vrng_read32(phys, VRNG_MMIO_STATUS) & VRNG_STATUS_FEATURES_OK)) {
                vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_FAILED);
                continue;
            }
        } else {
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT_SEL, 0);
            vrng_write32(phys, VRNG_MMIO_DRV_FEAT, 0);
        }

        vrng_write32(phys, VRNG_MMIO_QUEUE_SEL, 0);
        uint32_t qmax = vrng_read32(phys, VRNG_MMIO_QUEUE_NUM_MAX);
        if (qmax == 0) {
            vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_FAILED);
            continue;
        }
        uint32_t qnum = qmax < VRNG_QUEUE_DESIRED ? qmax : VRNG_QUEUE_DESIRED;
        uint32_t p2 = 1U;
        while ((p2 << 1U) <= qnum) p2 <<= 1U;
        qnum = p2;

        uintptr_t vring_phys = pmm_alloc_pages(1);
        if (!vring_phys) {
            vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_FAILED);
            return -1;
        }
        uint8_t* vring_va = (uint8_t*)physical_to_kernel(vring_phys);
        vrng_zero(vring_va, 8192U);

        vrng_write32(phys, VRNG_MMIO_QUEUE_NUM, qnum);
        if (ver == 1U) {
            vrng_write32(phys, VRNG_MMIO_GUEST_PAGE_SIZE, 4096U);
            vrng_write32(phys, VRNG_MMIO_QUEUE_ALIGN, 4096U);
            vrng_write32(phys, VRNG_MMIO_QUEUE_PFN, (uint32_t)(vring_phys >> 12));
        } else {
            uint64_t desc_p = (uint64_t)vring_phys;
            uint64_t avail_p = (uint64_t)(vring_phys + 128U);
            uint64_t used_p = (uint64_t)(vring_phys + 4096U);
            vrng_write32(phys, VRNG_MMIO_DESC_LOW, (uint32_t)desc_p);
            vrng_write32(phys, VRNG_MMIO_DESC_HIGH, (uint32_t)(desc_p >> 32));
            vrng_write32(phys, VRNG_MMIO_AVAIL_LOW, (uint32_t)avail_p);
            vrng_write32(phys, VRNG_MMIO_AVAIL_HIGH, (uint32_t)(avail_p >> 32));
            vrng_write32(phys, VRNG_MMIO_USED_LOW, (uint32_t)used_p);
            vrng_write32(phys, VRNG_MMIO_USED_HIGH, (uint32_t)(used_p >> 32));
            vrng_write32(phys, VRNG_MMIO_QUEUE_READY, 1U);
        }

        vrng_write32(phys, VRNG_MMIO_STATUS,
                     VRNG_STATUS_ACK | VRNG_STATUS_DRIVER | VRNG_STATUS_DRIVER_OK
                     | (ver == 2U ? VRNG_STATUS_FEATURES_OK : 0U));

        uint64_t flags = spinlock_acquire_irqsave(&g_vrng_lock);
        g_vrng_mmio_phys = phys;
        g_vrng_ring_phys = vring_phys;
        g_vrng_ring_va = vring_va;
        g_vrng_queue_num = qnum;
        g_vrng_avail_idx = 0;
        __atomic_store_n(&g_vrng_used_idx, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&g_vrng_in_flight, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_vrng_seq, 0U, __ATOMIC_RELEASE);
        g_vrng_in_flight_len = 0;
        g_vrng_active = 1;
        spinlock_release(&g_vrng_lock);
        spinlock_irq_restore(flags);
        return 0;
    }

    return -1;
}

size_t platform_hw_rng_read(uint8_t* dst, size_t len) {
    if (!dst || len == 0) return 0;
    if (!g_vrng_lock_init) return 0;
    uint32_t req = len > VRNG_DMA_BUF_MAX ? VRNG_DMA_BUF_MAX : (uint32_t)len;
    return vrng_read_safe(dst, req);
}
