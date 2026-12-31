//
// ARM SMMUv3 IOMMU Adapter (NI-SEC-P13)
//
// Probes "arm,smmu-v3" from DTB, inspects IDR0/IDR1/IDR5/CR0, configures a
// linear Stream Table with abort-or-bypass default policy, and exposes the
// platformless IIommu port contract. Gracefully falls back to IOMMU_MODE_ABSENT
// when the platform (e.g. default QEMU virt) lacks an SMMUv3 node.
//

#include "iommu.h"
#include "dtb.h"
#include "spinlock.h"
#include <stddef.h>
#include <stdint.h>

#ifndef NEVA_HOST_TEST
#include "arch_cpu.h"
#include "debug.h"
#include "kernel_address.h"
#include "mmu.h"
#include "physical_access.h"
#include "pmm.h"
#endif

// ============================================================================
// ARM SMMUv3 Register Offsets (ARM IHI 0070)
// ============================================================================

#define SMMU_REG_IDR0            0x0000U
#define SMMU_REG_IDR1            0x0004U
#define SMMU_REG_IDR5            0x0014U
#define SMMU_REG_CR0             0x0020U
#define SMMU_REG_CR0ACK          0x0024U
#define SMMU_REG_GBPA            0x0044U
#define SMMU_REG_STRTAB_BASE     0x0080U
#define SMMU_REG_STRTAB_BASE_CFG 0x0088U
#define SMMU_REG_CMDQ_BASE       0x0090U
#define SMMU_REG_CMDQ_PROD       0x0098U
#define SMMU_REG_CMDQ_CONS       0x009CU
#define SMMU_REG_EVENTQ_BASE     0x00A0U
#define SMMU_REG_EVENTQ_PROD     0x00A8U
#define SMMU_REG_EVENTQ_CONS     0x00ACU

#define SMMU_IDR0_S2P            (1U << 0)
#define SMMU_IDR0_S1P            (1U << 1)
#define SMMU_IDR1_SIDSIZE_MASK   0x3FU
#define SMMU_IDR5_OAS_MASK       0x7U
#define SMMU_IDR5_GRAN4K         (1U << 4)

#define SMMU_CR0_SMMUEN          (1U << 0)
#define SMMU_CR0_EVENTQEN        (1U << 2)
#define SMMU_CR0_CMDQEN          (1U << 3)

#define SMMU_GBPA_ABORT          (1U << 20)
#define SMMU_GBPA_UPDATE         (1U << 31)

#define SMMU_STRTAB_BASE_RA      (1ULL << 62)
#define SMMU_STRTAB_CFG_FMT_LIN  (0U << 16)
#define SMMU_STRTAB_LOG2SIZE_MAX 8U // 256 linear STEs (16 KiB)
#define SMMU_MAX_STREAMS         (1U << SMMU_STRTAB_LOG2SIZE_MAX)

// Stream Table Entry (64 bytes = 8 x uint64_t)
#define SMMU_STE_DWORDS          8U
#define SMMU_STE0_VALID          (1ULL << 0)
#define SMMU_STE0_CFG_SHIFT      1U
#define SMMU_STE0_CFG_ABORT      0ULL
#define SMMU_STE0_CFG_BYPASS     4ULL
#define SMMU_STE0_CFG_S1_TRANS   5ULL

#define SMMU_POLL_LIMIT          100000U
#define SMMU_PAGE_SIZE           4096ULL
#define SMMU_MAX_DOMAINS         16U
#define SMMU_MAX_MAPPINGS        64U

typedef struct {
    uint64_t iova;
    uintptr_t paddr;
    size_t   size;
    uint32_t prot;
    uint8_t  used;
} Smmuv3Mapping;

typedef struct {
    uint8_t       used;
    uint32_t      id;
    uint32_t      attached_streams;
    Smmuv3Mapping mappings[SMMU_MAX_MAPPINGS];
} Smmuv3Domain;

typedef struct {
    uint32_t (*read32)(void* ctx, uint32_t offset);
    void     (*write32)(void* ctx, uint32_t offset, uint32_t value);
    void     (*write64)(void* ctx, uint32_t offset, uint64_t value);
    void*    ctx;
} Smmuv3BusOps;

typedef struct {
    IIommu       interface;
    SpinLock     lock;
    IommuStatus  status;
    Smmuv3BusOps bus;
    uintptr_t    mmio_va;
    uint64_t*    strtab;
    uintptr_t    strtab_phys;
    uint32_t     strtab_log2size;
    uint32_t     stream_count;
    uint32_t     stream_owner[SMMU_MAX_STREAMS]; // 0 = unattached, else domain_id
    Smmuv3Domain domains[SMMU_MAX_DOMAINS];
} Smmuv3Device;

static Smmuv3Device g_smmuv3;
static int g_smmuv3_initialized = 0;

// ============================================================================
// MMIO Helpers
// ============================================================================

#ifndef NEVA_HOST_TEST
static uint32_t smmu_mmio_read32(void* ctx, uint32_t offset) {
    uintptr_t base = (uintptr_t)ctx;
    return *(volatile uint32_t*)(base + offset);
}

static void smmu_mmio_write32(void* ctx, uint32_t offset, uint32_t value) {
    uintptr_t base = (uintptr_t)ctx;
    *(volatile uint32_t*)(base + offset) = value;
    arch_memory_barrier_system();
}

static void smmu_mmio_write64(void* ctx, uint32_t offset, uint64_t value) {
    uintptr_t base = (uintptr_t)ctx;
    *(volatile uint64_t*)(base + offset) = value;
    arch_memory_barrier_system();
}
#endif

static uint32_t smmu_read32(const Smmuv3Device* dev, uint32_t offset) {
    return dev->bus.read32 ? dev->bus.read32(dev->bus.ctx, offset) : 0U;
}

static void smmu_write32(const Smmuv3Device* dev, uint32_t offset, uint32_t val) {
    if (dev->bus.write32) dev->bus.write32(dev->bus.ctx, offset, val);
}

static void smmu_write64(const Smmuv3Device* dev, uint32_t offset, uint64_t val) {
    if (dev->bus.write64) dev->bus.write64(dev->bus.ctx, offset, val);
}

static uint32_t smmu_decode_oas_bits(uint32_t oas_field) {
    static const uint32_t table[8] = { 32U, 36U, 40U, 42U, 44U, 48U, 52U, 48U };
    return table[oas_field & 7U];
}

static int smmu_wait_cr0_ack(const Smmuv3Device* dev, uint32_t expected) {
    for (uint32_t i = 0; i < SMMU_POLL_LIMIT; i++) {
        if ((smmu_read32(dev, SMMU_REG_CR0ACK) & 0xFU) == (expected & 0xFU)) {
            return 0;
        }
#ifndef NEVA_HOST_TEST
        __asm__ volatile("yield");
#endif
    }
    return -1;
}

static int smmu_program_gbpa(const Smmuv3Device* dev, int abort_unmatched) {
    uint32_t val = SMMU_GBPA_UPDATE | (abort_unmatched ? SMMU_GBPA_ABORT : 0U);
    smmu_write32(dev, SMMU_REG_GBPA, val);
    for (uint32_t i = 0; i < SMMU_POLL_LIMIT; i++) {
        if ((smmu_read32(dev, SMMU_REG_GBPA) & SMMU_GBPA_UPDATE) == 0U) {
            return 0;
        }
#ifndef NEVA_HOST_TEST
        __asm__ volatile("yield");
#endif
    }
    return -1;
}

static void smmu_publish_stes(void) {
#ifndef NEVA_HOST_TEST
    arch_memory_barrier_store();
#endif
}

static void smmu_write_ste_locked(Smmuv3Device* dev, uint32_t sid,
                                  uint64_t cfg_bits) {
    if (!dev->strtab || sid >= dev->stream_count) return;
    uint64_t* ste = &dev->strtab[(size_t)sid * SMMU_STE_DWORDS];
    for (uint32_t i = 1; i < SMMU_STE_DWORDS; i++) {
        ste[i] = 0ULL;
    }
    ste[0] = SMMU_STE0_VALID | (cfg_bits << SMMU_STE0_CFG_SHIFT);
}

static uint64_t smmu_default_ste_cfg(IommuMode mode) {
    return (mode == IOMMU_MODE_BYPASS)
        ? SMMU_STE0_CFG_BYPASS : SMMU_STE0_CFG_ABORT;
}

// ============================================================================
// IIommu VTable Operations
// ============================================================================

static Smmuv3Domain* smmu_find_domain_locked(Smmuv3Device* dev,
                                             uint32_t domain_id) {
    if (domain_id == 0U || domain_id > SMMU_MAX_DOMAINS) return NULL;
    Smmuv3Domain* dom = &dev->domains[domain_id - 1U];
    return dom->used ? dom : NULL;
}

static NevaStatus smmu_get_status(IIommu* self, IommuStatus* out) {
    if (!self || !out) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    *out = dev->status;
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return NEVA_STATUS_OK;
}

static NevaStatus smmu_set_default_mode(IIommu* self, IommuMode mode) {
    if (!self) return NEVA_STATUS_INVALID_ARGUMENT;
    if (mode != IOMMU_MODE_BYPASS && mode != IOMMU_MODE_ABORT) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    int rc = smmu_program_gbpa(dev, mode == IOMMU_MODE_ABORT);
    if (rc == 0) {
        dev->status.mode = mode;
        uint64_t ste_cfg = smmu_default_ste_cfg(mode);
        for (uint32_t sid = 0; sid < dev->stream_count; sid++) {
            if (dev->stream_owner[sid] == 0U) {
                smmu_write_ste_locked(dev, sid, ste_cfg);
            }
        }
        smmu_publish_stes();
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return (rc == 0) ? NEVA_STATUS_OK : NEVA_STATUS_TIMED_OUT;
}

static NevaStatus smmu_create_domain(IIommu* self, uint32_t* domain_id_out) {
    if (!self || !domain_id_out) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaStatus st = NEVA_STATUS_LIMIT_REACHED;
    for (uint32_t i = 0; i < SMMU_MAX_DOMAINS; i++) {
        if (!dev->domains[i].used) {
            dev->domains[i] = (Smmuv3Domain){
                .used = 1U,
                .id = i + 1U,
            };
            dev->status.active_domains++;
            *domain_id_out = i + 1U;
            st = NEVA_STATUS_OK;
            break;
        }
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static NevaStatus smmu_destroy_domain(IIommu* self, uint32_t domain_id) {
    if (!self) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    Smmuv3Domain* dom = smmu_find_domain_locked(dev, domain_id);
    NevaStatus st = NEVA_STATUS_NOT_FOUND;
    if (dom) {
        if (dom->attached_streams != 0U) {
            st = NEVA_STATUS_BUSY;
        } else {
            for (uint32_t i = 0; i < SMMU_MAX_MAPPINGS; i++) {
                if (dom->mappings[i].used) {
                    uint64_t pages = dom->mappings[i].size / SMMU_PAGE_SIZE;
                    if (dev->status.mapped_pages >= pages) {
                        dev->status.mapped_pages -= pages;
                    }
                    dom->mappings[i].used = 0U;
                }
            }
            dom->used = 0U;
            if (dev->status.active_domains > 0U) dev->status.active_domains--;
            st = NEVA_STATUS_OK;
        }
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static NevaStatus smmu_attach_device(IIommu* self, uint32_t domain_id,
                                     uint32_t stream_id) {
    if (!self) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaStatus st = NEVA_STATUS_OK;
    Smmuv3Domain* dom = smmu_find_domain_locked(dev, domain_id);
    if (!dom) {
        st = NEVA_STATUS_NOT_FOUND;
    } else if (stream_id >= dev->stream_count) {
        st = NEVA_STATUS_INVALID_ARGUMENT;
    } else if (dev->stream_owner[stream_id] != 0U) {
        st = NEVA_STATUS_BUSY;
    } else {
        dev->stream_owner[stream_id] = domain_id;
        dom->attached_streams++;
        uint64_t cfg = dev->status.stage1_supported
            ? SMMU_STE0_CFG_S1_TRANS : SMMU_STE0_CFG_BYPASS;
        smmu_write_ste_locked(dev, stream_id, cfg);
        smmu_publish_stes();
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static NevaStatus smmu_detach_device(IIommu* self, uint32_t domain_id,
                                     uint32_t stream_id) {
    if (!self) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaStatus st = NEVA_STATUS_OK;
    Smmuv3Domain* dom = smmu_find_domain_locked(dev, domain_id);
    if (!dom) {
        st = NEVA_STATUS_NOT_FOUND;
    } else if (stream_id >= dev->stream_count
               || dev->stream_owner[stream_id] != domain_id) {
        st = NEVA_STATUS_INVALID_ARGUMENT;
    } else {
        dev->stream_owner[stream_id] = 0U;
        if (dom->attached_streams > 0U) dom->attached_streams--;
        smmu_write_ste_locked(dev, stream_id,
                              smmu_default_ste_cfg(dev->status.mode));
        smmu_publish_stes();
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static NevaStatus smmu_map(IIommu* self, uint32_t domain_id, uint64_t iova,
                           uintptr_t paddr, size_t size, uint32_t prot) {
    if (!self || size == 0U || (size & (SMMU_PAGE_SIZE - 1ULL)) != 0U
        || (iova & (SMMU_PAGE_SIZE - 1ULL)) != 0U
        || (paddr & (SMMU_PAGE_SIZE - 1ULL)) != 0U
        || (prot & ~IOMMU_PROT_MASK) != 0U || prot == 0U
        || iova > UINT64_MAX - size || paddr > UINTPTR_MAX - size) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    Smmuv3Domain* dom = smmu_find_domain_locked(dev, domain_id);
    NevaStatus st = NEVA_STATUS_NOT_FOUND;
    if (dom) {
        uint64_t end = iova + size;
        int free_slot = -1;
        int overlap = 0;
        for (uint32_t i = 0; i < SMMU_MAX_MAPPINGS; i++) {
            if (!dom->mappings[i].used) {
                if (free_slot < 0) free_slot = (int)i;
                continue;
            }
            uint64_t m_start = dom->mappings[i].iova;
            uint64_t m_end = m_start + dom->mappings[i].size;
            if (iova < m_end && end > m_start) {
                overlap = 1;
                break;
            }
        }
        if (overlap) {
            st = NEVA_STATUS_ALREADY_EXISTS;
        } else if (free_slot < 0) {
            st = NEVA_STATUS_LIMIT_REACHED;
        } else {
            dom->mappings[free_slot] = (Smmuv3Mapping){
                .iova = iova,
                .paddr = paddr,
                .size = size,
                .prot = prot,
                .used = 1U,
            };
            dev->status.mapped_pages += size / SMMU_PAGE_SIZE;
            st = NEVA_STATUS_OK;
        }
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static NevaStatus smmu_unmap(IIommu* self, uint32_t domain_id, uint64_t iova,
                             size_t size) {
    if (!self || size == 0U || (size & (SMMU_PAGE_SIZE - 1ULL)) != 0U
        || (iova & (SMMU_PAGE_SIZE - 1ULL)) != 0U) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!dev->status.present) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    Smmuv3Domain* dom = smmu_find_domain_locked(dev, domain_id);
    NevaStatus st = NEVA_STATUS_NOT_FOUND;
    if (dom) {
        for (uint32_t i = 0; i < SMMU_MAX_MAPPINGS; i++) {
            if (dom->mappings[i].used && dom->mappings[i].iova == iova
                && dom->mappings[i].size == size) {
                dom->mappings[i].used = 0U;
                uint64_t pages = size / SMMU_PAGE_SIZE;
                if (dev->status.mapped_pages >= pages) {
                    dev->status.mapped_pages -= pages;
                }
                st = NEVA_STATUS_OK;
                break;
            }
        }
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return st;
}

static uint64_t smmu_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;
    (void)msg;
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}

static const IIommuVTable g_smmuv3_vtable = {
    .base_vtable = {
        .rpc = smmu_rpc,
        .get_type = NULL,
        .destroy = NULL,
    },
    .get_status = smmu_get_status,
    .set_default_mode = smmu_set_default_mode,
    .create_domain = smmu_create_domain,
    .destroy_domain = smmu_destroy_domain,
    .attach_device = smmu_attach_device,
    .detach_device = smmu_detach_device,
    .map = smmu_map,
    .unmap = smmu_unmap,
};

// ============================================================================
// Core Hardware Probe & Stream Table Setup
// ============================================================================

static void smmu_reset_struct(Smmuv3Device* dev) {
    uint8_t* raw = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(*dev); i++) raw[i] = 0;
    spinlock_init(&dev->lock);
    object_init(&dev->interface.base,
                (const INevaObjectVTable*)&g_smmuv3_vtable);
    dev->status.mode = IOMMU_MODE_ABSENT;
}

static int smmu_probe_with_ops(Smmuv3Device* dev, uintptr_t mmio_base,
                               size_t mmio_size, Smmuv3BusOps bus,
                               uint64_t* strtab, uintptr_t strtab_phys) {
    smmu_reset_struct(dev);
    dev->bus = bus;
    dev->status.mmio_base = mmio_base;
    dev->status.mmio_size = mmio_size;

    uint32_t idr0 = smmu_read32(dev, SMMU_REG_IDR0);
    uint32_t idr1 = smmu_read32(dev, SMMU_REG_IDR1);
    uint32_t idr5 = smmu_read32(dev, SMMU_REG_IDR5);

    if (idr0 == 0U && idr1 == 0U && idr5 == 0U) {
        return -1;
    }

    dev->status.stage2_supported = (idr0 & SMMU_IDR0_S2P) != 0U ? 1U : 0U;
    dev->status.stage1_supported = (idr0 & SMMU_IDR0_S1P) != 0U ? 1U : 0U;
    dev->status.granule_4k = (idr5 & SMMU_IDR5_GRAN4K) != 0U ? 1U : 0U;
    dev->status.sid_bits = idr1 & SMMU_IDR1_SIDSIZE_MASK;
    dev->status.oas_bits = smmu_decode_oas_bits(idr5 & SMMU_IDR5_OAS_MASK);

    // Disable SMMU cleanly before programming stream table & global bypass/abort.
    uint32_t cr0 = smmu_read32(dev, SMMU_REG_CR0);
    if ((cr0 & SMMU_CR0_SMMUEN) != 0U) {
        smmu_write32(dev, SMMU_REG_CR0, 0U);
        if (smmu_wait_cr0_ack(dev, 0U) < 0) {
            return -1;
        }
    }

    // Default to BYPASS during bootstrap so unattached platform DMA continues
    // functioning until per-device domains are attached; callers can switch to
    // IOMMU_MODE_ABORT via set_default_mode() for strict fail-closed isolation.
    if (smmu_program_gbpa(dev, 0) < 0) {
        return -1;
    }

    uint32_t log2size = dev->status.sid_bits;
    if (log2size == 0U) log2size = 1U;
    if (log2size > SMMU_STRTAB_LOG2SIZE_MAX) {
        log2size = SMMU_STRTAB_LOG2SIZE_MAX;
    }
    dev->strtab_log2size = log2size;
    dev->stream_count = 1U << log2size;
    dev->strtab = strtab;
    dev->strtab_phys = strtab_phys;

    if (strtab && strtab_phys != 0U) {
        for (uint32_t sid = 0; sid < dev->stream_count; sid++) {
            smmu_write_ste_locked(dev, sid, SMMU_STE0_CFG_BYPASS);
        }
        smmu_publish_stes();
        smmu_write64(dev, SMMU_REG_STRTAB_BASE,
                     ((uint64_t)strtab_phys & ~0x3FULL) | SMMU_STRTAB_BASE_RA);
        smmu_write32(dev, SMMU_REG_STRTAB_BASE_CFG,
                     SMMU_STRTAB_CFG_FMT_LIN | log2size);
    }

    dev->status.present = 1U;
    dev->status.mode = IOMMU_MODE_BYPASS;
    return 0;
}

#ifdef NEVA_HOST_TEST
IIommu* smmuv3_host_probe(uintptr_t mmio_base, size_t mmio_size,
                          uint32_t (*read32)(void*, uint32_t),
                          void (*write32)(void*, uint32_t, uint32_t),
                          void (*write64)(void*, uint32_t, uint64_t),
                          void* ctx, uint64_t* strtab, uintptr_t strtab_phys) {
    Smmuv3BusOps ops = {
        .read32 = read32,
        .write32 = write32,
        .write64 = write64,
        .ctx = ctx,
    };
    g_smmuv3_initialized = 1;
    if (mmio_base == 0U || mmio_size == 0U || !read32) {
        smmu_reset_struct(&g_smmuv3);
        return &g_smmuv3.interface;
    }
    if (smmu_probe_with_ops(&g_smmuv3, mmio_base, mmio_size, ops,
                            strtab, strtab_phys) < 0) {
        smmu_reset_struct(&g_smmuv3);
    }
    return &g_smmuv3.interface;
}
#endif

int platform_iommu_init(const DeviceInfo* info) {
    smmu_reset_struct(&g_smmuv3);
    g_smmuv3_initialized = 1;

    const DtbInfo* dtb = (info && info->valid)
        ? (const DtbInfo*)info->platform_handle : NULL;
    if (!dtb || !dtb->has_smmu || dtb->smmu_base == 0U || dtb->smmu_size < 0x20000U) {
#ifndef NEVA_HOST_TEST
        LOG_INFO0("SMMUv3: not present in DTB; IOMMU inactive (graceful fallback)\n");
#endif
        return 0;
    }

#ifndef NEVA_HOST_TEST
    if (mmu_map_kernel_mmio(dtb->smmu_base, dtb->smmu_size) < 0) {
        LOG_WARN0("SMMUv3: MMIO mapping failed; falling back to absent mode\n");
        return 0;
    }
    uintptr_t mmio_va = (uintptr_t)mmio_to_kernel(dtb->smmu_base);
    // 256 linear STEs x 64B = 16 KiB = 4 contiguous pages (buddy order 2).
    uintptr_t strtab_phys = pmm_alloc_pages(2);
    uint64_t* strtab = strtab_phys ? (uint64_t*)physical_to_kernel(strtab_phys) : NULL;
    Smmuv3BusOps ops = {
        .read32 = smmu_mmio_read32,
        .write32 = smmu_mmio_write32,
        .write64 = smmu_mmio_write64,
        .ctx = (void*)mmio_va,
    };
    if (smmu_probe_with_ops(&g_smmuv3, dtb->smmu_base, dtb->smmu_size,
                            ops, strtab, strtab_phys) < 0) {
        if (strtab_phys) pmm_free_pages(strtab_phys, 2);
        smmu_reset_struct(&g_smmuv3);
        LOG_WARN0("SMMUv3: hardware probe failed; falling back to absent mode\n");
        return 0;
    }
    g_smmuv3.mmio_va = mmio_va;
    LOG_INFO_X("SMMUv3: probed base=", dtb->smmu_base);
    LOG_INFO_U("SMMUv3: sid_bits=", g_smmuv3.status.sid_bits);
    LOG_INFO_U("SMMUv3: oas_bits=", g_smmuv3.status.oas_bits);
#endif
    return 0;
}

IIommu* iommu_default(void) {
    if (!g_smmuv3_initialized) {
        smmu_reset_struct(&g_smmuv3);
        g_smmuv3_initialized = 1;
    }
    return &g_smmuv3.interface;
}
