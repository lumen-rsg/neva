//
// ARM SMMUv3 IOMMU Adapter (NI-SEC-P13)
//
// Probes "arm,smmu-v3" from DTB, inspects IDR0/IDR1/IDR5/CR0, configures a
// linear Stream Table, Command Queue, Event Queue, Stage-1 Context Descriptors,
// and 4-level VMSAv8-64 translation tables, then enables SMMU_CR0_SMMUEN only
// when hardware prerequisites and queues succeed. Never reports
// IOMMU_MODE_TRANSLATE unless SMMU_CR0_SMMUEN is genuinely active in CR0ACK.
// Gracefully falls back to IOMMU_MODE_ABSENT when no SMMUv3 node is present.
//

#include "iommu.h"
#include "dtb.h"
#include "spinlock.h"
#include <stddef.h>
#include <stdint.h>

#ifndef NEVA_HOST_TEST
#include "arch_cpu.h"
#include "arch_mmu.h"
#include "debug.h"
#include "kernel_address.h"
#include "mmu.h"
#include "physical_access.h"
#include "pmm.h"
#endif

// ============================================================================
// ARM SMMUv3 Register Offsets & Bit Definitions (ARM IHI 0070)
// ============================================================================

#define SMMU_REG_IDR0            0x0000U
#define SMMU_REG_IDR1            0x0004U
#define SMMU_REG_IDR5            0x0014U
#define SMMU_REG_CR0             0x0020U
#define SMMU_REG_CR0ACK          0x0024U
#define SMMU_REG_CR1             0x0028U
#define SMMU_REG_CR2             0x002CU
#define SMMU_REG_GBPA            0x0044U
#define SMMU_REG_GERROR          0x0060U
#define SMMU_REG_GERRORN         0x0064U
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
#define SMMU_IDR0_TTF_AARCH64    (1U << 3)
#define SMMU_IDR0_COHACC         (1U << 4)
#define SMMU_IDR1_SIDSIZE_MASK   0x3FU
#define SMMU_IDR1_EVENTQS_SHIFT  16U
#define SMMU_IDR1_CMDQS_SHIFT    21U
#define SMMU_IDR1_QS_MASK        0x1FU
#define SMMU_IDR5_OAS_MASK       0x7U
#define SMMU_IDR5_GRAN4K         (1U << 4)

#define SMMU_CR0_SMMUEN          (1U << 0)
#define SMMU_CR0_PRIQEN          (1U << 1)
#define SMMU_CR0_EVENTQEN        (1U << 2)
#define SMMU_CR0_CMDQEN          (1U << 3)
#define SMMU_CR0_MASK            0xFU

// WB-cacheable Inner-Shareable for stream tables, CDs, and queues.
#define SMMU_CR1_DEFAULT         ((3U << 10) | (1U << 8) | (1U << 6) \
                                  | (3U << 4) | (1U << 2) | (1U << 0))
#define SMMU_CR2_RECINVSID       (1U << 1)
#define SMMU_CR2_PTM             (1U << 2)

#define SMMU_GBPA_ABORT          (1U << 20)
#define SMMU_GBPA_UPDATE         (1U << 31)

#define SMMU_GERROR_CMDQ_ERR     (1U << 0)
#define SMMU_CMDQ_CONS_ERR_MASK  (0x7FU << 24)

#define SMMU_ADDR_MASK_64B       0x000FFFFFFFFFFFC0ULL
#define SMMU_ADDR_MASK_4K        0x000FFFFFFFFFF000ULL
#define SMMU_Q_BASE_RWA          (1ULL << 62)
#define SMMU_STRTAB_BASE_RA      (1ULL << 62)
#define SMMU_STRTAB_CFG_FMT_LIN  (0U << 16)
#define SMMU_STRTAB_LOG2SIZE_MAX 8U // 256 linear STEs (16 KiB)
#define SMMU_MAX_STREAMS         (1U << SMMU_STRTAB_LOG2SIZE_MAX)
#define SMMU_CMDQ_LOG2SIZE_MAX   8U // 256 x 16B = 4 KiB
#define SMMU_EVENTQ_LOG2SIZE_MAX 7U // 128 x 32B = 4 KiB

// Stream Table Entry (64 bytes = 8 x uint64_t)
#define SMMU_STE_DWORDS          8U
#define SMMU_STE0_VALID          (1ULL << 0)
#define SMMU_STE0_CFG_SHIFT      1U
#define SMMU_STE0_CFG_ABORT      0ULL
#define SMMU_STE0_CFG_BYPASS     4ULL
#define SMMU_STE0_CFG_S1_TRANS   5ULL
#define SMMU_STE1_S1DSS_SSID0    (2ULL << 0)
#define SMMU_STE1_S1CIR_WBRAWA   (1ULL << 2)
#define SMMU_STE1_S1COR_WBRAWA   (1ULL << 4)
#define SMMU_STE1_S1CSH_IS       (3ULL << 6)
#define SMMU_STE1_SHCFG_INCOMING (1ULL << 44)

// Stage-1 Context Descriptor (64 bytes = 8 x uint64_t)
#define SMMU_CD_DWORDS           8U
#define SMMU_CD0_T0SZ_48BIT      16ULL
#define SMMU_CD0_TG0_4K          (0ULL << 6)
#define SMMU_CD0_IR0_WBRAWA      (1ULL << 8)
#define SMMU_CD0_OR0_WBRAWA      (1ULL << 10)
#define SMMU_CD0_SH0_IS          (3ULL << 12)
#define SMMU_CD0_T1SZ_48BIT      (16ULL << 16)
#define SMMU_CD0_TG1_4K          (2ULL << 22)
#define SMMU_CD0_EPD1            (1ULL << 30)
#define SMMU_CD0_VALID           (1ULL << 31)
#define SMMU_CD0_IPS_SHIFT       32U
#define SMMU_CD0_AFFD            (1ULL << 35)
#define SMMU_CD0_AA64            (1ULL << 41)
#define SMMU_CD0_R               (1ULL << 45)
#define SMMU_CD0_A               (1ULL << 46)
#define SMMU_CD0_ASET            (1ULL << 47)
#define SMMU_CD0_ASID_SHIFT      48U
// MAIR0: Attr0=0x00 (Device-nGnRnE), Attr1=0xFF (Normal WB), Attr2=0x44 (NC).
#define SMMU_CD3_MAIR_DEFAULT    0x000000000044FF00ULL

// Command Queue Opcodes (16 bytes = 2 x uint64_t)
#define SMMU_CMD_OP_CFGI_STE      0x03ULL
#define SMMU_CMD_OP_CFGI_ALL      0x04ULL
#define SMMU_CMD_OP_CFGI_CD       0x05ULL
#define SMMU_CMD_OP_TLBI_NH_ASID  0x11ULL
#define SMMU_CMD_OP_TLBI_NSNH_ALL 0x30ULL
#define SMMU_CMD_OP_SYNC          0x46ULL

// VMSAv8-64 Stage-1 4-level 4 KiB Page Table Descriptors
#define SMMU_PTE_VALID           (1ULL << 0)
#define SMMU_PTE_TABLE           (1ULL << 1)
#define SMMU_PTE_PAGE            (SMMU_PTE_VALID | SMMU_PTE_TABLE)
#define SMMU_PTE_ATTR_NORMAL     (1ULL << 2) // MAIR Attr1 (Normal WB)
#define SMMU_PTE_AP_USER         (1ULL << 6) // AP[1]: Unprivileged DMA access
#define SMMU_PTE_AP_RO           (1ULL << 7) // AP[2]: Read-Only (0b11 RO / 0b01 RW)
#define SMMU_PTE_SH_IS           (3ULL << 8) // Inner Shareable
#define SMMU_PTE_AF              (1ULL << 10)
#define SMMU_PTE_PXN             (1ULL << 53)
#define SMMU_PTE_UXN             (1ULL << 54)
#define SMMU_PTE_ENTRIES         512U
#define SMMU_IOVA_MAX_48BIT      (1ULL << 48)

#define SMMU_POLL_LIMIT          100000U
#define SMMU_PAGE_SIZE           4096ULL
#define SMMU_MAX_DOMAINS         16U
#define SMMU_MAX_MAPPINGS        64U

typedef struct {
    uint64_t  iova;
    uintptr_t paddr;
    size_t    size;
    uint32_t  prot;
    uint8_t   used;
} Smmuv3Mapping;

typedef struct {
    uint8_t       used;
    uint32_t      id;
    uint32_t      attached_streams;
    uint64_t*     pgd;
    uintptr_t     pgd_phys;
    Smmuv3Mapping mappings[SMMU_MAX_MAPPINGS];
} Smmuv3Domain;

typedef struct {
    uint32_t (*read32)(void* ctx, uint32_t offset);
    void     (*write32)(void* ctx, uint32_t offset, uint32_t value);
    void     (*write64)(void* ctx, uint32_t offset, uint64_t value);
    void*    ctx;
} Smmuv3BusOps;

typedef struct {
    uintptr_t (*alloc_page)(void* ctx, void** va_out);
    void      (*free_page)(void* ctx, uintptr_t phys, void* va);
    void*     (*phys_to_va)(void* ctx, uintptr_t phys);
    void      (*clean_range)(void* ctx, void* va, size_t len);
    void*     ctx;
} Smmuv3MemOps;

typedef struct {
    IIommu       interface;
    SpinLock     lock;
    IommuStatus  status;
    IommuMode    default_unmatched_mode;
    uint8_t      hw_translate_enabled;
    uint8_t      cmdq_enabled;
    uint8_t      coherent_walk;
    uint32_t     oas_field;
    Smmuv3BusOps bus;
    Smmuv3MemOps mem;
    uintptr_t    mmio_va;
    uint64_t*    strtab;
    uintptr_t    strtab_phys;
    uint32_t     strtab_log2size;
    uint32_t     stream_count;
    uint64_t*    cmdq;
    uintptr_t    cmdq_phys;
    uint32_t     cmdq_log2size;
    uint32_t     cmdq_prod;
    uint64_t*    eventq;
    uintptr_t    eventq_phys;
    uint32_t     eventq_log2size;
    uint64_t*    cd_table;
    uintptr_t    cd_table_phys;
    uint32_t     stream_owner[SMMU_MAX_STREAMS]; // 0 = unattached, else domain_id
    Smmuv3Domain domains[SMMU_MAX_DOMAINS];
} Smmuv3Device;

static Smmuv3Device g_smmuv3;
static int g_smmuv3_initialized = 0;

// ============================================================================
// MMIO & Memory Helpers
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

static uintptr_t smmu_pmm_alloc_page(void* ctx, void** va_out) {
    (void)ctx;
    uintptr_t phys = pmm_alloc_page();
    if (!phys) return 0U;
    uint64_t* va = (uint64_t*)physical_to_kernel(phys);
    for (uint32_t i = 0; i < SMMU_PTE_ENTRIES; i++) {
        va[i] = 0ULL;
    }
    if (va_out) *va_out = va;
    return phys;
}

static void smmu_pmm_free_page(void* ctx, uintptr_t phys, void* va) {
    (void)ctx;
    (void)va;
    if (phys) pmm_free_page(phys);
}

static void* smmu_pmm_phys_to_va(void* ctx, uintptr_t phys) {
    (void)ctx;
    return phys ? physical_to_kernel(phys) : NULL;
}

static void smmu_pmm_clean_range(void* ctx, void* va, size_t len) {
    const Smmuv3Device* dev = (const Smmuv3Device*)ctx;
    if (!va || len == 0U) return;
    if (dev && !dev->coherent_walk) {
        arch_dma_clean_range((uintptr_t)va, len);
    } else {
        arch_memory_barrier_store();
    }
}
#endif

static uint32_t smmu_read32(const Smmuv3Device* dev, uint32_t offset) {
    return dev->bus.read32 ? dev->bus.read32(dev->bus.ctx, offset) : 0U;
}

static void smmu_write32(const Smmuv3Device* dev, uint32_t offset,
                         uint32_t val) {
    if (dev->bus.write32) dev->bus.write32(dev->bus.ctx, offset, val);
}

static void smmu_write64(const Smmuv3Device* dev, uint32_t offset,
                         uint64_t val) {
    if (dev->bus.write64) dev->bus.write64(dev->bus.ctx, offset, val);
}

static void smmu_mem_clean(const Smmuv3Device* dev, void* va, size_t len) {
    if (dev->mem.clean_range) {
        dev->mem.clean_range(dev->mem.ctx, va, len);
    }
#ifndef NEVA_HOST_TEST
    else {
        (void)va;
        (void)len;
        arch_memory_barrier_store();
    }
#endif
}

static uint32_t smmu_decode_oas_bits(uint32_t oas_field) {
    static const uint32_t table[8] = { 32U, 36U, 40U, 42U, 44U, 48U, 52U, 48U };
    return table[oas_field & 7U];
}

static int smmu_wait_cr0_ack(const Smmuv3Device* dev, uint32_t expected) {
    for (uint32_t i = 0; i < SMMU_POLL_LIMIT; i++) {
        if ((smmu_read32(dev, SMMU_REG_CR0ACK) & SMMU_CR0_MASK)
            == (expected & SMMU_CR0_MASK)) {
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

// Live-check CR0ACK.SMMUEN: never claim hardware translation is active if
// SMMUEN is clear in hardware or was never enabled during probe.
static int smmu_hw_translate_active_locked(const Smmuv3Device* dev) {
    if (!dev || !dev->status.present || !dev->hw_translate_enabled) {
        return 0;
    }
    uint32_t cr0ack = smmu_read32(dev, SMMU_REG_CR0ACK);
    return (cr0ack & SMMU_CR0_SMMUEN) != 0U;
}

// ============================================================================
// Command Queue Submission & Synchronization
// ============================================================================

static int smmu_cmdq_has_error(const Smmuv3Device* dev) {
    uint32_t gerror = smmu_read32(dev, SMMU_REG_GERROR);
    uint32_t gerrorn = smmu_read32(dev, SMMU_REG_GERRORN);
    if (((gerror ^ gerrorn) & SMMU_GERROR_CMDQ_ERR) != 0U) {
        return 1;
    }
    uint32_t cons = smmu_read32(dev, SMMU_REG_CMDQ_CONS);
    return (cons & SMMU_CMDQ_CONS_ERR_MASK) != 0U;
}

static int smmu_cmdq_push_locked(Smmuv3Device* dev, uint64_t cmd0,
                                 uint64_t cmd1) {
    if (!dev->cmdq_enabled || !dev->cmdq || dev->cmdq_log2size == 0U) {
        return -1;
    }
    uint32_t idx_mask = (1U << dev->cmdq_log2size) - 1U;
    uint32_t wrap_bit = 1U << dev->cmdq_log2size;
    uint32_t ptr_mask = (2U << dev->cmdq_log2size) - 1U;

    for (uint32_t i = 0; i < SMMU_POLL_LIMIT; i++) {
        if (smmu_cmdq_has_error(dev)) return -1;
        uint32_t cons = smmu_read32(dev, SMMU_REG_CMDQ_CONS) & ptr_mask;
        if (((dev->cmdq_prod ^ cons) & ptr_mask) != wrap_bit) {
            break;
        }
        if (i + 1U == SMMU_POLL_LIMIT) return -1;
#ifndef NEVA_HOST_TEST
        __asm__ volatile("yield");
#endif
    }

    uint32_t slot = dev->cmdq_prod & idx_mask;
    uint64_t* entry = &dev->cmdq[(size_t)slot * 2U];
    entry[0] = cmd0;
    entry[1] = cmd1;
    smmu_mem_clean(dev, entry, 16U);
    dev->cmdq_prod = (dev->cmdq_prod + 1U) & ptr_mask;
    return 0;
}

static int smmu_cmdq_sync_locked(Smmuv3Device* dev, uint32_t saved_prod) {
    if (!dev->cmdq_enabled) return 0;
    if (smmu_cmdq_push_locked(dev, SMMU_CMD_OP_SYNC, 0ULL) < 0) {
        dev->cmdq_prod = saved_prod;
        return -1;
    }
    uint32_t ptr_mask = (2U << dev->cmdq_log2size) - 1U;
    smmu_write32(dev, SMMU_REG_CMDQ_PROD, dev->cmdq_prod);
    for (uint32_t i = 0; i < SMMU_POLL_LIMIT; i++) {
        if (smmu_cmdq_has_error(dev)) return -1;
        uint32_t cons = smmu_read32(dev, SMMU_REG_CMDQ_CONS) & ptr_mask;
        if (cons == (dev->cmdq_prod & ptr_mask)) {
            return 0;
        }
#ifndef NEVA_HOST_TEST
        __asm__ volatile("yield");
#endif
    }
    return -1;
}

static int smmu_cmd_cfgi_all_locked(Smmuv3Device* dev) {
    if (!dev->cmdq_enabled) return 0;
    uint32_t saved_prod = dev->cmdq_prod;
    if (smmu_cmdq_push_locked(dev, SMMU_CMD_OP_CFGI_ALL, 31ULL) < 0) {
        dev->cmdq_prod = saved_prod;
        return -1;
    }
    return smmu_cmdq_sync_locked(dev, saved_prod);
}

static int smmu_cmd_cfgi_ste_locked(Smmuv3Device* dev, uint32_t sid,
                                    int include_cd) {
    if (!dev->cmdq_enabled) return 0;
    uint32_t saved_prod = dev->cmdq_prod;
    uint64_t ste_cmd0 = SMMU_CMD_OP_CFGI_STE | ((uint64_t)sid << 32);
    if (smmu_cmdq_push_locked(dev, ste_cmd0, 1ULL) < 0) {
        dev->cmdq_prod = saved_prod;
        return -1;
    }
    if (include_cd) {
        uint64_t cd_cmd0 = SMMU_CMD_OP_CFGI_CD | ((uint64_t)sid << 32);
        if (smmu_cmdq_push_locked(dev, cd_cmd0, 1ULL) < 0) {
            dev->cmdq_prod = saved_prod;
            return -1;
        }
    }
    return smmu_cmdq_sync_locked(dev, saved_prod);
}

static int smmu_cmd_tlbi_asid_locked(Smmuv3Device* dev, uint32_t asid) {
    if (!dev->cmdq_enabled) return 0;
    uint32_t saved_prod = dev->cmdq_prod;
    uint64_t cmd0 = SMMU_CMD_OP_TLBI_NH_ASID
        | ((uint64_t)(asid & 0xFFFFU) << 48);
    if (smmu_cmdq_push_locked(dev, cmd0, 0ULL) < 0) {
        dev->cmdq_prod = saved_prod;
        return -1;
    }
    return smmu_cmdq_sync_locked(dev, saved_prod);
}

static int smmu_cmd_tlbi_all_locked(Smmuv3Device* dev) {
    if (!dev->cmdq_enabled) return 0;
    uint32_t saved_prod = dev->cmdq_prod;
    if (smmu_cmdq_push_locked(dev, SMMU_CMD_OP_TLBI_NSNH_ALL, 0ULL) < 0) {
        dev->cmdq_prod = saved_prod;
        return -1;
    }
    return smmu_cmdq_sync_locked(dev, saved_prod);
}

// ============================================================================
// Stream Table Entry (STE) & Context Descriptor (CD) Helpers
// ============================================================================

static uint64_t smmu_default_ste_cfg(IommuMode mode) {
    return (mode == IOMMU_MODE_BYPASS)
        ? SMMU_STE0_CFG_BYPASS : SMMU_STE0_CFG_ABORT;
}

static uintptr_t smmu_domain_cd_phys(const Smmuv3Device* dev,
                                     uint32_t domain_id) {
    return dev->cd_table_phys + (uintptr_t)(domain_id - 1U)
        * (SMMU_CD_DWORDS * sizeof(uint64_t));
}

static uint64_t* smmu_domain_cd_va(const Smmuv3Device* dev,
                                   uint32_t domain_id) {
    return &dev->cd_table[(size_t)(domain_id - 1U) * SMMU_CD_DWORDS];
}

static void smmu_write_cd_locked(Smmuv3Device* dev, const Smmuv3Domain* dom) {
    if (!dev->cd_table || !dom || dom->id == 0U || dom->id > SMMU_MAX_DOMAINS) {
        return;
    }
    uint64_t* cd = smmu_domain_cd_va(dev, dom->id);
    cd[0] = 0ULL;
    smmu_mem_clean(dev, cd, SMMU_CD_DWORDS * sizeof(uint64_t));
    cd[1] = (uint64_t)dom->pgd_phys & SMMU_ADDR_MASK_4K;
    cd[2] = 0ULL;
    cd[3] = SMMU_CD3_MAIR_DEFAULT;
    cd[4] = 0ULL;
    cd[5] = 0ULL;
    cd[6] = 0ULL;
    cd[7] = 0ULL;
    smmu_mem_clean(dev, cd, SMMU_CD_DWORDS * sizeof(uint64_t));
    cd[0] = SMMU_CD0_T0SZ_48BIT | SMMU_CD0_TG0_4K
        | SMMU_CD0_IR0_WBRAWA | SMMU_CD0_OR0_WBRAWA | SMMU_CD0_SH0_IS
        | SMMU_CD0_T1SZ_48BIT | SMMU_CD0_TG1_4K | SMMU_CD0_EPD1
        | SMMU_CD0_VALID
        | ((uint64_t)(dev->oas_field & 7U) << SMMU_CD0_IPS_SHIFT)
        | SMMU_CD0_AFFD | SMMU_CD0_AA64 | SMMU_CD0_R | SMMU_CD0_A
        | SMMU_CD0_ASET
        | ((uint64_t)(dom->id & 0xFFFFU) << SMMU_CD0_ASID_SHIFT);
    smmu_mem_clean(dev, cd, sizeof(uint64_t));
}

static void smmu_clear_cd_locked(Smmuv3Device* dev, uint32_t domain_id) {
    if (!dev->cd_table || domain_id == 0U || domain_id > SMMU_MAX_DOMAINS) {
        return;
    }
    uint64_t* cd = smmu_domain_cd_va(dev, domain_id);
    cd[0] = 0ULL;
    smmu_mem_clean(dev, cd, sizeof(uint64_t));
    for (uint32_t i = 1U; i < SMMU_CD_DWORDS; i++) {
        cd[i] = 0ULL;
    }
    smmu_mem_clean(dev, cd, SMMU_CD_DWORDS * sizeof(uint64_t));
}

static void smmu_write_ste_simple_locked(Smmuv3Device* dev, uint32_t sid,
                                         uint64_t cfg_bits) {
    if (!dev->strtab || sid >= dev->stream_count) return;
    uint64_t* ste = &dev->strtab[(size_t)sid * SMMU_STE_DWORDS];
    ste[0] = 0ULL;
    smmu_mem_clean(dev, ste, sizeof(uint64_t));
    ste[1] = (cfg_bits == SMMU_STE0_CFG_BYPASS)
        ? SMMU_STE1_SHCFG_INCOMING : 0ULL;
    for (uint32_t i = 2U; i < SMMU_STE_DWORDS; i++) {
        ste[i] = 0ULL;
    }
    smmu_mem_clean(dev, ste, SMMU_STE_DWORDS * sizeof(uint64_t));
    ste[0] = SMMU_STE0_VALID | (cfg_bits << SMMU_STE0_CFG_SHIFT);
    smmu_mem_clean(dev, ste, sizeof(uint64_t));
}

static int smmu_write_ste_s1_locked(Smmuv3Device* dev, uint32_t sid,
                                    uintptr_t cd_phys) {
    if (!dev->strtab || sid >= dev->stream_count || cd_phys == 0U) return -1;
    uint64_t* ste = &dev->strtab[(size_t)sid * SMMU_STE_DWORDS];
    // Break-before-make STE update when hardware translation is live.
    ste[0] = 0ULL;
    smmu_mem_clean(dev, ste, sizeof(uint64_t));
    if (smmu_cmd_cfgi_ste_locked(dev, sid, 0) < 0) return -1;

    ste[1] = SMMU_STE1_S1DSS_SSID0 | SMMU_STE1_S1CIR_WBRAWA
        | SMMU_STE1_S1COR_WBRAWA | SMMU_STE1_S1CSH_IS
        | SMMU_STE1_SHCFG_INCOMING;
    for (uint32_t i = 2U; i < SMMU_STE_DWORDS; i++) {
        ste[i] = 0ULL;
    }
    smmu_mem_clean(dev, ste, SMMU_STE_DWORDS * sizeof(uint64_t));
    ste[0] = SMMU_STE0_VALID
        | (SMMU_STE0_CFG_S1_TRANS << SMMU_STE0_CFG_SHIFT)
        | ((uint64_t)cd_phys & SMMU_ADDR_MASK_64B);
    smmu_mem_clean(dev, ste, sizeof(uint64_t));
    return smmu_cmd_cfgi_ste_locked(dev, sid, 1);
}

// ============================================================================
// Stage-1 4-Level VMSAv8-64 Page Table Management
// ============================================================================

static uint64_t* smmu_pt_next_level_locked(Smmuv3Device* dev, uint64_t* table,
                                           uint32_t idx, int alloc) {
    uint64_t entry = table[idx];
    if ((entry & SMMU_PTE_PAGE) == SMMU_PTE_PAGE) {
        uintptr_t child_phys = (uintptr_t)(entry & SMMU_ADDR_MASK_4K);
        return (uint64_t*)dev->mem.phys_to_va(dev->mem.ctx, child_phys);
    }
    if (!alloc || !dev->mem.alloc_page) return NULL;
    void* child_va = NULL;
    uintptr_t child_phys = dev->mem.alloc_page(dev->mem.ctx, &child_va);
    if (child_phys == 0U || !child_va) return NULL;
    smmu_mem_clean(dev, child_va, (size_t)SMMU_PAGE_SIZE);
    table[idx] = ((uint64_t)child_phys & SMMU_ADDR_MASK_4K) | SMMU_PTE_PAGE;
    smmu_mem_clean(dev, &table[idx], sizeof(uint64_t));
    return (uint64_t*)child_va;
}

static int smmu_pt_map_page_locked(Smmuv3Device* dev, Smmuv3Domain* dom,
                                   uint64_t iova, uintptr_t paddr,
                                   uint32_t prot) {
    if (!dom->pgd) return -1;
    uint32_t l0_i = (uint32_t)((iova >> 39) & 0x1FFU);
    uint32_t l1_i = (uint32_t)((iova >> 30) & 0x1FFU);
    uint32_t l2_i = (uint32_t)((iova >> 21) & 0x1FFU);
    uint32_t l3_i = (uint32_t)((iova >> 12) & 0x1FFU);

    uint64_t* l1 = smmu_pt_next_level_locked(dev, dom->pgd, l0_i, 1);
    if (!l1) return -1;
    uint64_t* l2 = smmu_pt_next_level_locked(dev, l1, l1_i, 1);
    if (!l2) return -1;
    uint64_t* l3 = smmu_pt_next_level_locked(dev, l2, l2_i, 1);
    if (!l3) return -1;

    // Set AP[1]=1 (SMMU_PTE_AP_USER) because STE[1] uses STRW=0 (NS-EL1&0)
    // with incoming privilege (PRIVCFG=0), and standard PCIe/VirtIO DMA is
    // unprivileged: AP[2:1]=0b01 grants RW, 0b11 grants RO.
    uint64_t desc = ((uint64_t)paddr & SMMU_ADDR_MASK_4K)
        | SMMU_PTE_PAGE | SMMU_PTE_ATTR_NORMAL | SMMU_PTE_AP_USER
        | SMMU_PTE_SH_IS | SMMU_PTE_AF | SMMU_PTE_PXN | SMMU_PTE_UXN;
    if ((prot & IOMMU_PROT_WRITE) == 0U) {
        desc |= SMMU_PTE_AP_RO;
    }
    l3[l3_i] = desc;
    smmu_mem_clean(dev, &l3[l3_i], sizeof(uint64_t));
    return 0;
}

static void smmu_pt_unmap_page_locked(Smmuv3Device* dev, Smmuv3Domain* dom,
                                      uint64_t iova) {
    if (!dom->pgd) return;
    uint32_t l0_i = (uint32_t)((iova >> 39) & 0x1FFU);
    uint32_t l1_i = (uint32_t)((iova >> 30) & 0x1FFU);
    uint32_t l2_i = (uint32_t)((iova >> 21) & 0x1FFU);
    uint32_t l3_i = (uint32_t)((iova >> 12) & 0x1FFU);

    uint64_t* l1 = smmu_pt_next_level_locked(dev, dom->pgd, l0_i, 0);
    if (!l1) return;
    uint64_t* l2 = smmu_pt_next_level_locked(dev, l1, l1_i, 0);
    if (!l2) return;
    uint64_t* l3 = smmu_pt_next_level_locked(dev, l2, l2_i, 0);
    if (!l3) return;
    if (l3[l3_i] != 0ULL) {
        l3[l3_i] = 0ULL;
        smmu_mem_clean(dev, &l3[l3_i], sizeof(uint64_t));
    }
}

static void smmu_pt_free_domain_locked(Smmuv3Device* dev, Smmuv3Domain* dom) {
    if (!dom->pgd || !dev->mem.free_page || !dev->mem.phys_to_va) {
        dom->pgd = NULL;
        dom->pgd_phys = 0U;
        return;
    }
    for (uint32_t i0 = 0; i0 < SMMU_PTE_ENTRIES; i0++) {
        uint64_t e0 = dom->pgd[i0];
        if ((e0 & SMMU_PTE_PAGE) != SMMU_PTE_PAGE) continue;
        uintptr_t l1_phys = (uintptr_t)(e0 & SMMU_ADDR_MASK_4K);
        uint64_t* l1 = (uint64_t*)dev->mem.phys_to_va(dev->mem.ctx, l1_phys);
        if (l1) {
            for (uint32_t i1 = 0; i1 < SMMU_PTE_ENTRIES; i1++) {
                uint64_t e1 = l1[i1];
                if ((e1 & SMMU_PTE_PAGE) != SMMU_PTE_PAGE) continue;
                uintptr_t l2_phys = (uintptr_t)(e1 & SMMU_ADDR_MASK_4K);
                uint64_t* l2 = (uint64_t*)dev->mem.phys_to_va(dev->mem.ctx,
                                                              l2_phys);
                if (l2) {
                    for (uint32_t i2 = 0; i2 < SMMU_PTE_ENTRIES; i2++) {
                        uint64_t e2 = l2[i2];
                        if ((e2 & SMMU_PTE_PAGE) != SMMU_PTE_PAGE) continue;
                        uintptr_t l3_phys = (uintptr_t)(e2 & SMMU_ADDR_MASK_4K);
                        void* l3 = dev->mem.phys_to_va(dev->mem.ctx, l3_phys);
                        dev->mem.free_page(dev->mem.ctx, l3_phys, l3);
                    }
                }
                dev->mem.free_page(dev->mem.ctx, l2_phys, l2);
            }
        }
        dev->mem.free_page(dev->mem.ctx, l1_phys, l1);
    }
    dev->mem.free_page(dev->mem.ctx, dom->pgd_phys, dom->pgd);
    dom->pgd = NULL;
    dom->pgd_phys = 0U;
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
    if (dev->status.present) {
        if (smmu_hw_translate_active_locked(dev)) {
            out->mode = IOMMU_MODE_TRANSLATE;
        } else {
            // Never report IOMMU_MODE_TRANSLATE when CR0ACK.SMMUEN == 0.
            out->mode = dev->default_unmatched_mode;
        }
    } else {
        out->mode = IOMMU_MODE_ABSENT;
    }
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
        dev->default_unmatched_mode = mode;
        uint64_t ste_cfg = smmu_default_ste_cfg(mode);
        for (uint32_t sid = 0; sid < dev->stream_count; sid++) {
            if (dev->stream_owner[sid] == 0U) {
                smmu_write_ste_simple_locked(dev, sid, ste_cfg);
            }
        }
        if (dev->cmdq_enabled && smmu_cmd_cfgi_all_locked(dev) < 0) {
            rc = -1;
        }
        dev->status.mode = smmu_hw_translate_active_locked(dev)
            ? IOMMU_MODE_TRANSLATE : mode;
    }
    spinlock_release(&dev->lock);
    spinlock_irq_restore(flags);
    return (rc == 0) ? NEVA_STATUS_OK : NEVA_STATUS_TIMED_OUT;
}

static NevaStatus smmu_create_domain(IIommu* self, uint32_t* domain_id_out) {
    if (!self || !domain_id_out) return NEVA_STATUS_INVALID_ARGUMENT;
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!smmu_hw_translate_active_locked(dev) || !dev->mem.alloc_page
        || !dev->cd_table) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaStatus st = NEVA_STATUS_LIMIT_REACHED;
    for (uint32_t i = 0; i < SMMU_MAX_DOMAINS; i++) {
        if (!dev->domains[i].used) {
            void* pgd_va = NULL;
            uintptr_t pgd_phys = dev->mem.alloc_page(dev->mem.ctx, &pgd_va);
            if (pgd_phys == 0U || !pgd_va) {
                st = NEVA_STATUS_NO_MEMORY;
                break;
            }
            smmu_mem_clean(dev, pgd_va, (size_t)SMMU_PAGE_SIZE);
            dev->domains[i] = (Smmuv3Domain){
                .used = 1U,
                .id = i + 1U,
                .pgd = (uint64_t*)pgd_va,
                .pgd_phys = pgd_phys,
            };
            smmu_write_cd_locked(dev, &dev->domains[i]);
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
            smmu_clear_cd_locked(dev, dom->id);
            (void)smmu_cmd_tlbi_asid_locked(dev, dom->id);
            smmu_pt_free_domain_locked(dev, dom);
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
    if (!smmu_hw_translate_active_locked(dev)) {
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
        uintptr_t cd_phys = smmu_domain_cd_phys(dev, domain_id);
        if (smmu_write_ste_s1_locked(dev, stream_id, cd_phys) < 0) {
            smmu_write_ste_simple_locked(
                dev, stream_id,
                smmu_default_ste_cfg(dev->default_unmatched_mode));
            st = NEVA_STATUS_IO;
        } else {
            dev->stream_owner[stream_id] = domain_id;
            dom->attached_streams++;
        }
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
        smmu_write_ste_simple_locked(
            dev, stream_id, smmu_default_ste_cfg(dev->default_unmatched_mode));
        if (smmu_cmd_cfgi_ste_locked(dev, stream_id, 1) < 0) {
            st = NEVA_STATUS_IO;
        }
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
        || iova >= SMMU_IOVA_MAX_48BIT
        || size > SMMU_IOVA_MAX_48BIT - iova
        || paddr > UINTPTR_MAX - size) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    Smmuv3Device* dev = (Smmuv3Device*)self;
    uint64_t flags = spinlock_acquire_irqsave(&dev->lock);
    if (!smmu_hw_translate_active_locked(dev)) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    uint64_t oas_limit = (dev->status.oas_bits >= 64U)
        ? UINT64_MAX : (1ULL << dev->status.oas_bits);
    if ((uint64_t)paddr >= oas_limit
        || (uint64_t)size > oas_limit - (uint64_t)paddr) {
        spinlock_release(&dev->lock);
        spinlock_irq_restore(flags);
        return NEVA_STATUS_INVALID_ARGUMENT;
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
            uint64_t pages = size / SMMU_PAGE_SIZE;
            uint64_t mapped = 0ULL;
            for (; mapped < pages; mapped++) {
                uint64_t off = mapped * SMMU_PAGE_SIZE;
                if (smmu_pt_map_page_locked(dev, dom, iova + off,
                                            paddr + (uintptr_t)off,
                                            prot) < 0) {
                    break;
                }
            }
            if (mapped != pages) {
                for (uint64_t r = 0ULL; r < mapped; r++) {
                    smmu_pt_unmap_page_locked(dev, dom,
                                              iova + r * SMMU_PAGE_SIZE);
                }
                (void)smmu_cmd_tlbi_asid_locked(dev, dom->id);
                st = NEVA_STATUS_NO_MEMORY;
            } else if (smmu_cmd_tlbi_asid_locked(dev, dom->id) < 0) {
                for (uint64_t r = 0ULL; r < pages; r++) {
                    smmu_pt_unmap_page_locked(dev, dom,
                                              iova + r * SMMU_PAGE_SIZE);
                }
                st = NEVA_STATUS_IO;
            } else {
                dom->mappings[free_slot] = (Smmuv3Mapping){
                    .iova = iova,
                    .paddr = paddr,
                    .size = size,
                    .prot = prot,
                    .used = 1U,
                };
                dev->status.mapped_pages += pages;
                st = NEVA_STATUS_OK;
            }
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
                uint64_t pages = size / SMMU_PAGE_SIZE;
                for (uint64_t p = 0ULL; p < pages; p++) {
                    smmu_pt_unmap_page_locked(dev, dom,
                                              iova + p * SMMU_PAGE_SIZE);
                }
                int tlbi_rc = smmu_cmd_tlbi_asid_locked(dev, dom->id);
                dom->mappings[i].used = 0U;
                if (dev->status.mapped_pages >= pages) {
                    dev->status.mapped_pages -= pages;
                }
                st = (tlbi_rc == 0) ? NEVA_STATUS_OK : NEVA_STATUS_IO;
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
// Core Hardware Probe, Queue Setup & Stream Table Activation
// ============================================================================

static void smmu_reset_struct(Smmuv3Device* dev) {
    uint8_t* raw = (uint8_t*)dev;
    for (size_t i = 0; i < sizeof(*dev); i++) raw[i] = 0;
    spinlock_init(&dev->lock);
    object_init(&dev->interface.base,
                (const INevaObjectVTable*)&g_smmuv3_vtable);
    dev->status.mode = IOMMU_MODE_ABSENT;
    dev->default_unmatched_mode = IOMMU_MODE_ABSENT;
}

static int smmu_probe_with_ops(Smmuv3Device* dev, uintptr_t mmio_base,
                               size_t mmio_size, Smmuv3BusOps bus,
                               Smmuv3MemOps mem,
                               uint64_t* strtab, uintptr_t strtab_phys,
                               uint64_t* cmdq, uintptr_t cmdq_phys,
                               uint64_t* eventq, uintptr_t eventq_phys,
                               uint64_t* cd_table, uintptr_t cd_table_phys) {
    smmu_reset_struct(dev);
    dev->bus = bus;
    dev->mem = mem;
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
    int aarch64_ttf = (idr0 & SMMU_IDR0_TTF_AARCH64) != 0U;
    dev->coherent_walk = (idr0 & SMMU_IDR0_COHACC) != 0U ? 1U : 0U;
    dev->status.granule_4k = (idr5 & SMMU_IDR5_GRAN4K) != 0U ? 1U : 0U;
    dev->status.sid_bits = idr1 & SMMU_IDR1_SIDSIZE_MASK;
    dev->oas_field = idr5 & SMMU_IDR5_OAS_MASK;
    dev->status.oas_bits = smmu_decode_oas_bits(dev->oas_field);

    // Disable SMMU cleanly before programming tables, queues, and GBPA.
    uint32_t cr0 = smmu_read32(dev, SMMU_REG_CR0);
    if ((cr0 & SMMU_CR0_MASK) != 0U) {
        smmu_write32(dev, SMMU_REG_CR0, 0U);
        if (smmu_wait_cr0_ack(dev, 0U) < 0) {
            return -1;
        }
    }

    smmu_write32(dev, SMMU_REG_CR1, SMMU_CR1_DEFAULT);
    smmu_write32(dev, SMMU_REG_CR2, SMMU_CR2_PTM | SMMU_CR2_RECINVSID);

    // Default to BYPASS for unmatched streams during bootstrap so unattached
    // platform DMA continues functioning; callers can switch unmatched streams
    // to IOMMU_MODE_ABORT via set_default_mode().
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
    dev->cd_table = cd_table;
    dev->cd_table_phys = cd_table_phys;

    if (strtab && strtab_phys != 0U) {
        for (uint32_t sid = 0; sid < dev->stream_count; sid++) {
            smmu_write_ste_simple_locked(dev, sid, SMMU_STE0_CFG_BYPASS);
        }
        smmu_write64(dev, SMMU_REG_STRTAB_BASE,
                     ((uint64_t)strtab_phys & SMMU_ADDR_MASK_64B)
                         | SMMU_STRTAB_BASE_RA);
        smmu_write32(dev, SMMU_REG_STRTAB_BASE_CFG,
                     SMMU_STRTAB_CFG_FMT_LIN | log2size);
    }

    if (cmdq && cmdq_phys != 0U) {
        uint32_t max_cmdqs = (idr1 >> SMMU_IDR1_CMDQS_SHIFT) & SMMU_IDR1_QS_MASK;
        uint32_t cmdq_log2 = SMMU_CMDQ_LOG2SIZE_MAX;
        if (max_cmdqs != 0U && max_cmdqs < cmdq_log2) cmdq_log2 = max_cmdqs;
        if (cmdq_log2 >= 2U) {
            dev->cmdq = cmdq;
            dev->cmdq_phys = cmdq_phys;
            dev->cmdq_log2size = cmdq_log2;
            dev->cmdq_prod = 0U;
            smmu_mem_clean(dev, cmdq, (size_t)SMMU_PAGE_SIZE);
            smmu_write64(dev, SMMU_REG_CMDQ_BASE,
                         ((uint64_t)cmdq_phys & SMMU_ADDR_MASK_4K)
                             | SMMU_Q_BASE_RWA | cmdq_log2);
            smmu_write32(dev, SMMU_REG_CMDQ_PROD, 0U);
            smmu_write32(dev, SMMU_REG_CMDQ_CONS, 0U);
        }
    }

    if (eventq && eventq_phys != 0U) {
        uint32_t max_evqs =
            (idr1 >> SMMU_IDR1_EVENTQS_SHIFT) & SMMU_IDR1_QS_MASK;
        uint32_t evq_log2 = SMMU_EVENTQ_LOG2SIZE_MAX;
        if (max_evqs != 0U && max_evqs < evq_log2) evq_log2 = max_evqs;
        dev->eventq = eventq;
        dev->eventq_phys = eventq_phys;
        dev->eventq_log2size = evq_log2;
        smmu_mem_clean(dev, eventq, (size_t)SMMU_PAGE_SIZE);
        smmu_write64(dev, SMMU_REG_EVENTQ_BASE,
                     ((uint64_t)eventq_phys & SMMU_ADDR_MASK_4K)
                         | SMMU_Q_BASE_RWA | evq_log2);
        smmu_write32(dev, SMMU_REG_EVENTQ_PROD, 0U);
        smmu_write32(dev, SMMU_REG_EVENTQ_CONS, 0U);
    }

    int can_translate = dev->status.stage1_supported && aarch64_ttf
        && dev->status.granule_4k
        && strtab != NULL && strtab_phys != 0U
        && cmdq != NULL && cmdq_phys != 0U
        && cd_table != NULL && cd_table_phys != 0U
        && mem.alloc_page != NULL && mem.free_page != NULL
        && mem.phys_to_va != NULL;

    if (dev->cmdq && dev->cmdq_phys != 0U) {
        uint32_t queue_cr0 = SMMU_CR0_CMDQEN
            | ((dev->eventq && dev->eventq_phys != 0U)
                   ? SMMU_CR0_EVENTQEN : 0U);
        smmu_write32(dev, SMMU_REG_CR0, queue_cr0);
        if (smmu_wait_cr0_ack(dev, queue_cr0) == 0) {
            dev->cmdq_enabled = 1U;
            int flushed = (smmu_cmd_cfgi_all_locked(dev) == 0
                           && smmu_cmd_tlbi_all_locked(dev) == 0);
            if (flushed && can_translate) {
                uint32_t enable_cr0 = queue_cr0 | SMMU_CR0_SMMUEN;
                smmu_write32(dev, SMMU_REG_CR0, enable_cr0);
                if (smmu_wait_cr0_ack(dev, enable_cr0) == 0
                    && (smmu_read32(dev, SMMU_REG_CR0ACK)
                        & SMMU_CR0_SMMUEN) != 0U) {
                    dev->hw_translate_enabled = 1U;
                } else {
                    // Hardware refused SMMUEN; stay honestly in bypass mode.
                    smmu_write32(dev, SMMU_REG_CR0, queue_cr0);
                    (void)smmu_wait_cr0_ack(dev, queue_cr0);
                }
            }
        }
    }

    dev->status.present = 1U;
    dev->default_unmatched_mode = IOMMU_MODE_BYPASS;
    dev->status.mode = dev->hw_translate_enabled
        ? IOMMU_MODE_TRANSLATE : IOMMU_MODE_BYPASS;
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
    Smmuv3MemOps mem = { 0 };
    g_smmuv3_initialized = 1;
    if (mmio_base == 0U || mmio_size == 0U || !read32) {
        smmu_reset_struct(&g_smmuv3);
        return &g_smmuv3.interface;
    }
    if (smmu_probe_with_ops(&g_smmuv3, mmio_base, mmio_size, ops, mem,
                            strtab, strtab_phys, NULL, 0U, NULL, 0U,
                            NULL, 0U) < 0) {
        smmu_reset_struct(&g_smmuv3);
    }
    return &g_smmuv3.interface;
}

IIommu* smmuv3_host_probe_full(
        uintptr_t mmio_base, size_t mmio_size,
        uint32_t (*read32)(void*, uint32_t),
        void (*write32)(void*, uint32_t, uint32_t),
        void (*write64)(void*, uint32_t, uint64_t),
        void* bus_ctx,
        uintptr_t (*alloc_page)(void*, void**),
        void (*free_page)(void*, uintptr_t, void*),
        void* (*phys_to_va)(void*, uintptr_t),
        void* mem_ctx,
        uint64_t* strtab, uintptr_t strtab_phys,
        uint64_t* cmdq, uintptr_t cmdq_phys,
        uint64_t* eventq, uintptr_t eventq_phys,
        uint64_t* cd_table, uintptr_t cd_table_phys) {
    Smmuv3BusOps ops = {
        .read32 = read32,
        .write32 = write32,
        .write64 = write64,
        .ctx = bus_ctx,
    };
    Smmuv3MemOps mem = {
        .alloc_page = alloc_page,
        .free_page = free_page,
        .phys_to_va = phys_to_va,
        .clean_range = NULL,
        .ctx = mem_ctx,
    };
    g_smmuv3_initialized = 1;
    if (mmio_base == 0U || mmio_size == 0U || !read32) {
        smmu_reset_struct(&g_smmuv3);
        return &g_smmuv3.interface;
    }
    if (smmu_probe_with_ops(&g_smmuv3, mmio_base, mmio_size, ops, mem,
                            strtab, strtab_phys, cmdq, cmdq_phys,
                            eventq, eventq_phys, cd_table, cd_table_phys) < 0) {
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
    if (!dtb || !dtb->has_smmu || dtb->smmu_base == 0U
        || dtb->smmu_size < 0x20000U) {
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
    uint64_t* strtab = strtab_phys
        ? (uint64_t*)physical_to_kernel(strtab_phys) : NULL;
    void* cmdq_va = NULL;
    void* eventq_va = NULL;
    void* cd_table_va = NULL;
    uintptr_t cmdq_phys = smmu_pmm_alloc_page(NULL, &cmdq_va);
    uintptr_t eventq_phys = smmu_pmm_alloc_page(NULL, &eventq_va);
    uintptr_t cd_table_phys = smmu_pmm_alloc_page(NULL, &cd_table_va);
    if (strtab) {
        for (size_t i = 0; i < (4U * SMMU_PAGE_SIZE) / sizeof(uint64_t); i++) {
            strtab[i] = 0ULL;
        }
    }
    Smmuv3BusOps ops = {
        .read32 = smmu_mmio_read32,
        .write32 = smmu_mmio_write32,
        .write64 = smmu_mmio_write64,
        .ctx = (void*)mmio_va,
    };
    Smmuv3MemOps mem = {
        .alloc_page = smmu_pmm_alloc_page,
        .free_page = smmu_pmm_free_page,
        .phys_to_va = smmu_pmm_phys_to_va,
        .clean_range = smmu_pmm_clean_range,
        .ctx = &g_smmuv3,
    };
    if (smmu_probe_with_ops(&g_smmuv3, dtb->smmu_base, dtb->smmu_size,
                            ops, mem, strtab, strtab_phys,
                            (uint64_t*)cmdq_va, cmdq_phys,
                            (uint64_t*)eventq_va, eventq_phys,
                            (uint64_t*)cd_table_va, cd_table_phys) < 0) {
        if (strtab_phys) pmm_free_pages(strtab_phys, 2);
        if (cmdq_phys) pmm_free_page(cmdq_phys);
        if (eventq_phys) pmm_free_page(eventq_phys);
        if (cd_table_phys) pmm_free_page(cd_table_phys);
        smmu_reset_struct(&g_smmuv3);
        LOG_WARN0("SMMUv3: hardware probe failed; falling back to absent mode\n");
        return 0;
    }
    g_smmuv3.mmio_va = mmio_va;
    LOG_INFO_X("SMMUv3: probed base=", dtb->smmu_base);
    LOG_INFO_U("SMMUv3: sid_bits=", g_smmuv3.status.sid_bits);
    LOG_INFO_U("SMMUv3: oas_bits=", g_smmuv3.status.oas_bits);
    if (g_smmuv3.hw_translate_enabled) {
        LOG_INFO0("SMMUv3: Stage-1 translation active (SMMUEN=1)\n");
    } else {
        LOG_WARN0("SMMUv3: Stage-1 unavailable; running in explicit bypass mode (SMMUEN=0)\n");
    }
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
