//
// ChaCha20 Fast-Key-Erasure CSPRNG for Neva OS
// Seeded from architectural counters and optional VirtIO-RNG (device ID 4).
//

#include "prng.h"

#include <stddef.h>
#include <stdint.h>

#if !defined(NEVA_HOST_TEST)
#include "kernel_address.h"
#include "physical_access.h"
#include "pmm.h"
#include "spinlock.h"
#endif

// ============================================================================
// Internal State & Synchronization
// ============================================================================

#if defined(NEVA_HOST_TEST)
typedef struct {
    volatile uint32_t lock;
} PrngLock;
static inline void prng_lock_init(PrngLock* l) { l->lock = 0; }
static inline uint64_t prng_lock_acquire(PrngLock* l) {
    (void)l;
    return 0;
}
static inline void prng_lock_release(PrngLock* l, uint64_t flags) {
    (void)l;
    (void)flags;
}
#else
typedef SpinLock PrngLock;
static inline void prng_lock_init(PrngLock* l) { spinlock_init(l); }
static inline uint64_t prng_lock_acquire(PrngLock* l) {
    return spinlock_acquire_irqsave(l);
}
static inline void prng_lock_release(PrngLock* l, uint64_t flags) {
    spinlock_release(l);
    spinlock_irq_restore(flags);
}
#endif

static PrngLock g_prng_lock;
static int g_lock_initialized = 0;
static uint8_t g_key[32];
static uint64_t g_reseed_epoch = 0;
static uint64_t g_bytes_since_reseed = 0;
static uint32_t g_entropy_flags = 0;

static void secure_zero(volatile void* ptr, size_t len) {
    volatile uint8_t* p = (volatile uint8_t*)ptr;
    for (size_t i = 0; i < len; i++) p[i] = 0;
}

static uint64_t read_arch_counter(void) {
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    uint64_t cnt;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
    return cnt;
#else
    return 0;
#endif
}

static void ensure_lock_init(void) {
    if (!g_lock_initialized) {
        prng_lock_init(&g_prng_lock);
        g_lock_initialized = 1;
    }
}

// ============================================================================
// RFC 8439 ChaCha20 Core
// ============================================================================

static inline uint32_t rotl32(uint32_t v, int c) {
    return (v << c) | (v >> (32 - c));
}

static inline uint32_t load_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void store_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static inline void chacha_qr(uint32_t* a, uint32_t* b,
                             uint32_t* c, uint32_t* d) {
    *a += *b; *d = rotl32(*d ^ *a, 16);
    *c += *d; *b = rotl32(*b ^ *c, 12);
    *a += *b; *d = rotl32(*d ^ *a, 8);
    *c += *d; *b = rotl32(*b ^ *c, 7);
}

static void chacha20_block(const uint8_t key[32], uint32_t counter,
                           const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t state[16];
    uint32_t working[16];

    state[0] = 0x61707865U;
    state[1] = 0x3320646EU;
    state[2] = 0x79622D32U;
    state[3] = 0x6B206574U;
    for (int i = 0; i < 8; i++) {
        state[4 + i] = load_le32(key + i * 4);
    }
    state[12] = counter;
    for (int i = 0; i < 3; i++) {
        state[13 + i] = load_le32(nonce + i * 4);
    }

    for (int i = 0; i < 16; i++) working[i] = state[i];

    for (int round = 0; round < 10; round++) {
        chacha_qr(&working[0], &working[4], &working[8],  &working[12]);
        chacha_qr(&working[1], &working[5], &working[9],  &working[13]);
        chacha_qr(&working[2], &working[6], &working[10], &working[14]);
        chacha_qr(&working[3], &working[7], &working[11], &working[15]);
        chacha_qr(&working[0], &working[5], &working[10], &working[15]);
        chacha_qr(&working[1], &working[6], &working[11], &working[12]);
        chacha_qr(&working[2], &working[7], &working[8],  &working[13]);
        chacha_qr(&working[3], &working[4], &working[9],  &working[14]);
    }

    for (int i = 0; i < 16; i++) {
        store_le32(out + i * 4, working[i] + state[i]);
    }
    secure_zero(working, sizeof(working));
    secure_zero(state, sizeof(state));
}

static void build_nonce(uint64_t epoch, uint64_t extra, uint8_t nonce[12]) {
    store_le32(nonce + 0, (uint32_t)(epoch & 0xFFFFFFFFU));
    store_le32(nonce + 4, (uint32_t)(epoch >> 32));
    store_le32(nonce + 8, (uint32_t)(extra ^ (extra >> 32)));
}

static void mix_entropy_locked(const uint8_t* data, size_t len) {
    uint8_t nonce[12];
    uint8_t block[64];
    size_t offset = 0;

    if (len == 0) {
        g_reseed_epoch++;
        build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
        chacha20_block(g_key, 0, nonce, block);
        for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
    } else {
        while (offset < len) {
            size_t chunk = len - offset;
            if (chunk > 32U) chunk = 32U;
            for (size_t i = 0; i < chunk; i++) {
                g_key[i] ^= data[offset + i];
            }
            g_reseed_epoch++;
            build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
            chacha20_block(g_key, 0, nonce, block);
            for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
            offset += chunk;
        }
    }
    secure_zero(block, sizeof(block));
    secure_zero(nonce, sizeof(nonce));
}

// ============================================================================
// VirtIO-RNG Driver (VirtIO Device ID 4, MMIO v1/v2)
// ============================================================================

#if !defined(NEVA_HOST_TEST)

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
#define VRNG_F_VERSION_1          (1ULL << 32)
#define VRNG_DESC_F_WRITE         2U
#define VRNG_QUEUE_DESIRED        8U
#define VRNG_DMA_BUF_OFFSET       5120U
#define VRNG_DMA_BUF_MAX          64U
#define VRNG_RESEED_INTERVAL      65536U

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

static uintptr_t g_vrng_mmio_phys = 0;
static uintptr_t g_vrng_ring_phys = 0;
static uint8_t* g_vrng_ring_va = NULL;
static uint32_t g_vrng_queue_num = 0;
static uint16_t g_vrng_avail_idx = 0;
static uint16_t g_vrng_used_idx = 0;
static int g_vrng_active = 0;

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

static size_t vrng_read_locked(uint8_t* dst, uint32_t req_len) {
    if (!g_vrng_active || !dst || req_len == 0) return 0;
    if (req_len > VRNG_DMA_BUF_MAX) req_len = VRNG_DMA_BUF_MAX;

    volatile VrngDesc* desc = (volatile VrngDesc*)g_vrng_ring_va;
    volatile VrngAvail* avail = (volatile VrngAvail*)(g_vrng_ring_va + 128U);
    volatile VrngUsed* used = (volatile VrngUsed*)(g_vrng_ring_va + 4096U);
    uint8_t* dma_va = g_vrng_ring_va + VRNG_DMA_BUF_OFFSET;
    uintptr_t dma_phys = g_vrng_ring_phys + VRNG_DMA_BUF_OFFSET;

    desc[0].addr = (uint64_t)dma_phys;
    desc[0].len = req_len;
    desc[0].flags = VRNG_DESC_F_WRITE;
    desc[0].next = 0;

    avail->ring[g_vrng_avail_idx % g_vrng_queue_num] = 0;
    __asm__ volatile("dmb ish" ::: "memory");
    g_vrng_avail_idx++;
    avail->idx = g_vrng_avail_idx;
    __asm__ volatile("dsb sy" ::: "memory");

    vrng_write32(g_vrng_mmio_phys, VRNG_MMIO_QUEUE_NOTIFY, 0);

    for (int i = 0; i < 2000000; i++) {
        __asm__ volatile("dmb ish" ::: "memory");
        if (used->idx != g_vrng_used_idx) {
            uint32_t u_len = used->ring[g_vrng_used_idx % g_vrng_queue_num].len;
            g_vrng_used_idx++;
            uint32_t ack = vrng_read32(g_vrng_mmio_phys, VRNG_MMIO_INT_STATUS);
            if (ack) vrng_write32(g_vrng_mmio_phys, VRNG_MMIO_INT_ACK, ack);
            if (u_len > req_len) u_len = req_len;
            for (uint32_t j = 0; j < u_len; j++) dst[j] = dma_va[j];
            secure_zero(dma_va, VRNG_DMA_BUF_MAX);
            return u_len;
        }
    }
    return 0;
}

void prng_init_virtio_rng(uintptr_t virtio_mmio_base, uint32_t virtio_mmio_count) {
    ensure_lock_init();
    uintptr_t base = virtio_mmio_base ? virtio_mmio_base : VRNG_MMIO_FALLBACK_BASE;
    uint32_t count = virtio_mmio_count ? virtio_mmio_count : 32U;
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
        // Round down to power of two if needed
        uint32_t p2 = 1U;
        while ((p2 << 1U) <= qnum) p2 <<= 1U;
        qnum = p2;

        uintptr_t vring_phys = pmm_alloc_pages(1); // 2 pages = 8 KiB
        if (!vring_phys) {
            vrng_write32(phys, VRNG_MMIO_STATUS, VRNG_STATUS_FAILED);
            return;
        }
        uint8_t* vring_va = (uint8_t*)physical_to_kernel(vring_phys);
        secure_zero(vring_va, 8192U);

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

        uint64_t flags = prng_lock_acquire(&g_prng_lock);
        g_vrng_mmio_phys = phys;
        g_vrng_ring_phys = vring_phys;
        g_vrng_ring_va = vring_va;
        g_vrng_queue_num = qnum;
        g_vrng_avail_idx = 0;
        g_vrng_used_idx = 0;
        g_vrng_active = 1;

        uint8_t hw_seed[64];
        size_t got = vrng_read_locked(hw_seed, sizeof(hw_seed));
        if (got > 0) {
            mix_entropy_locked(hw_seed, got);
            g_entropy_flags |= NEVA_ENTROPY_STATUS_READY | NEVA_ENTROPY_STATUS_HW_RNG;
            g_bytes_since_reseed = 0;
            secure_zero(hw_seed, sizeof(hw_seed));
            prng_lock_release(&g_prng_lock, flags);
            return;
        }

        g_vrng_active = 0;
        g_vrng_ring_va = NULL;
        g_vrng_ring_phys = 0;
        g_vrng_mmio_phys = 0;
        prng_lock_release(&g_prng_lock, flags);

        (void)vrng_reset(phys);
        pmm_free_pages(vring_phys, 1);
    }
}

#else

void prng_init_virtio_rng(uintptr_t virtio_mmio_base, uint32_t virtio_mmio_count) {
    (void)virtio_mmio_base;
    (void)virtio_mmio_count;
}

#endif

// ============================================================================
// Public CSPRNG API
// ============================================================================

void prng_mix_entropy(const uint8_t* data, size_t len) {
    if (!data && len > 0) return;
    ensure_lock_init();
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    mix_entropy_locked(data, len);
    g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    prng_lock_release(&g_prng_lock, flags);
}

void prng_seed(uint64_t seed) {
    ensure_lock_init();
    uint64_t material[4];
    material[0] = seed;
#if defined(__aarch64__) && !defined(NEVA_HOST_TEST)
    uint64_t cntpct = 0;
    uint64_t cntvct = 0;
    uint64_t mpidr = 0;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cntpct));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cntvct));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    material[1] = cntpct;
    material[2] = cntvct;
    material[3] = mpidr;
#else
    material[1] = seed ^ 0x9E3779B97F4A7C15ULL;
    material[2] = ~seed;
    material[3] = (seed << 17) | (seed >> 47);
#endif
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    mix_entropy_locked((const uint8_t*)material, sizeof(material));
    g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    g_bytes_since_reseed = 0;
    prng_lock_release(&g_prng_lock, flags);
    secure_zero(material, sizeof(material));
}

int prng_fill_bytes(uint8_t* out, size_t len) {
    if (!out && len > 0) return -1;
    if (len == 0) return 0;
    ensure_lock_init();

    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    if (!(g_entropy_flags & NEVA_ENTROPY_STATUS_READY)) {
        uint64_t fallback = read_arch_counter() ^ 0xA5A55A5A12345678ULL;
        mix_entropy_locked((const uint8_t*)&fallback, sizeof(fallback));
        g_entropy_flags |= NEVA_ENTROPY_STATUS_READY;
    }

#if !defined(NEVA_HOST_TEST)
    if (g_vrng_active && g_bytes_since_reseed >= VRNG_RESEED_INTERVAL) {
        uint8_t hw_buf[32];
        size_t got = vrng_read_locked(hw_buf, sizeof(hw_buf));
        if (got > 0) {
            mix_entropy_locked(hw_buf, got);
            secure_zero(hw_buf, sizeof(hw_buf));
            g_bytes_since_reseed = 0;
        }
    }
#endif

    // Fast-key-erasure: block 0 rotates g_key with bytes [0..31] and yields
    // the first 32 output bytes in [32..63]; subsequent blocks use req_key.
    uint8_t req_key[32];
    uint8_t nonce[12];
    uint8_t block[64];
    for (size_t i = 0; i < 32; i++) req_key[i] = g_key[i];

    g_reseed_epoch++;
    build_nonce(g_reseed_epoch, read_arch_counter(), nonce);
    chacha20_block(req_key, 0, nonce, block);
    for (size_t i = 0; i < 32; i++) g_key[i] = block[i];
    g_bytes_since_reseed += len;
    prng_lock_release(&g_prng_lock, flags);

    size_t written = 0;
    size_t first = len < 32U ? len : 32U;
    for (size_t i = 0; i < first; i++) out[i] = block[32U + i];
    written += first;

    uint32_t counter = 1;
    while (written < len) {
        chacha20_block(req_key, counter++, nonce, block);
        size_t chunk = len - written;
        if (chunk > 64U) chunk = 64U;
        for (size_t i = 0; i < chunk; i++) out[written + i] = block[i];
        written += chunk;
    }

    secure_zero(req_key, sizeof(req_key));
    secure_zero(nonce, sizeof(nonce));
    secure_zero(block, sizeof(block));
    return 0;
}

uint32_t prng_entropy_status(void) {
    ensure_lock_init();
    uint64_t flags = prng_lock_acquire(&g_prng_lock);
    uint32_t status = g_entropy_flags;
    prng_lock_release(&g_prng_lock, flags);
    return status;
}

uint64_t prng_next(void) {
    uint64_t val = 0;
    (void)prng_fill_bytes((uint8_t*)&val, sizeof(val));
    return val;
}

uint64_t prng_range(uint64_t lo, uint64_t hi) {
    if (hi <= lo) return lo;
    uint64_t range = hi - lo;
    uint64_t r = prng_next();
    return lo + (r % range);
}

uint64_t prng_range_aligned(uint64_t lo, uint64_t hi, uint64_t alignment) {
    lo = (lo + alignment - 1) & ~(alignment - 1);
    hi = hi & ~(alignment - 1);
    if (hi <= lo) return lo;
    uint64_t range = (hi - lo) / alignment;
    uint64_t r = prng_next();
    return lo + (r % range) * alignment;
}
