#include "arch_mmu.h"
#include "asid.h"

// Attribute encoding for MAIR_EL1 (each attribute is 8 bits):
//   attr[0] = 0x00 -> Device-nGnRnE
//   attr[1] = 0xFF -> Normal Write-Back Read-Allocate Write-Allocate
//   attr[2] = 0x44 -> Normal Non-Cacheable
//   attr[3] = 0xFF -> Normal WB (alias for future use)
#define MAIR_EL1_VALUE \
    ((0x00ULL << 0)  | \
     (0xFFULL << 8)  | \
     (0x44ULL << 16) | \
     (0xFFULL << 24))

// 48-bit VA, 4 KB granule, Inner Shareable, Write-Back cacheable walks
// T0SZ=16 (2^48 user VA), T1SZ=16 (kernel VA)
// TG0=4KB, TG1=4KB, IPS=48-bit physical addresses
#define TCR_EL1_VALUE \
    ((16ULL)          | /* T0SZ */       \
     (16ULL << 16)    | /* T1SZ */       \
     (1ULL << 8)      | /* IRGN0: WB */  \
     (1ULL << 10)     | /* ORGN0: WB */  \
     (3ULL << 12)     | /* SH0: Inner */ \
     (1ULL << 24)     | /* IRGN1: WB */  \
     (1ULL << 26)     | /* ORGN1: WB */  \
     (3ULL << 28)     | /* SH1: Inner */ \
     (0ULL << 14)     | /* TG0: 4KB */   \
     (2ULL << 30)     | /* TG1: 4KB */   \
     (5ULL << 32))      /* IPS: 48-bit PA */

#define ID_AA64MMFR0_ASIDBITS_SHIFT 4U
#define ID_AA64MMFR0_ASIDBITS_MASK  0xFULL
#define ID_AA64MMFR0_ASIDBITS_16    2ULL
#define TCR_EL1_AS_16BIT            (1ULL << 36)

#define ID_AA64MMFR1_PAN_SHIFT 20U
#define ID_AA64MMFR1_PAN_MASK  0xFULL
#define SCTLR_EL1_SPAN         (1ULL << 23)
#define SCTLR_EL1_WXN_BIT      (1ULL << 19)

static uintptr_t g_dcache_line_bytes = 0;
static uintptr_t g_icache_line_bytes = 0;
static int g_ctr_need_dcache = 1;
static int g_ctr_need_icache = 1;
static int g_ctr_cached = 0;

static void cache_ctr_info(void) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    g_dcache_line_bytes = 4ULL << ((ctr >> 16) & 0xFULL);
    g_icache_line_bytes = 4ULL << (ctr & 0xFULL);
    g_ctr_need_dcache = (ctr & (1ULL << 28)) == 0; // CTR_EL0.IDC
    g_ctr_need_icache = (ctr & (1ULL << 29)) == 0; // CTR_EL0.DIC
    __atomic_store_n(&g_ctr_cached, 1, __ATOMIC_RELEASE);
}

static int enable_pan_if_supported(void) {
    uint64_t mmfr1;
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    if (((mmfr1 >> ID_AA64MMFR1_PAN_SHIFT) & ID_AA64MMFR1_PAN_MASK) == 0) {
        return 0;
    }

    // SPAN=0 makes exceptions from EL0 enter EL1 with PSTATE.PAN set. Set PAN
    // for the current EL1 context as well. The raw encoding keeps the baseline
    // compiler target at ARMv8-A while execution remains feature-gated.
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr &= ~SCTLR_EL1_SPAN;
    __asm__ volatile(
        "msr sctlr_el1, %0\n"
        "isb\n"
        ".inst 0xd500419f\n" // msr pan, #1
        "isb\n"
        : : "r"(sctlr) : "memory");
    return 1;
}

void arch_mmu_publish_pte(void) {
    __asm__ volatile("dsb ishst\nisb" ::: "memory");
}

void arch_mmu_sync_instruction_page(uintptr_t kernel_page_va, size_t page_size) {
    if (__builtin_expect(!__atomic_load_n(&g_ctr_cached, __ATOMIC_ACQUIRE), 0)) {
        cache_ctr_info();
    }
    uintptr_t end = kernel_page_va + page_size;
    if (g_ctr_need_dcache) {
        uintptr_t data_line_bytes = g_dcache_line_bytes;
        uintptr_t line = kernel_page_va & ~(data_line_bytes - 1U);
        for (; line < end; line += data_line_bytes) {
            __asm__ volatile("dc cvau, %0" : : "r"(line) : "memory");
        }
        __asm__ volatile("dsb ish" ::: "memory");
    }
    if (g_ctr_need_icache) {
        uintptr_t instruction_line_bytes = g_icache_line_bytes;
        uintptr_t line = kernel_page_va & ~(instruction_line_bytes - 1U);
        for (; line < end; line += instruction_line_bytes) {
            __asm__ volatile("ic ivau, %0" : : "r"(line) : "memory");
        }
        __asm__ volatile("dsb ish" ::: "memory");
    }
    __asm__ volatile("isb" ::: "memory");
}

static inline uintptr_t dma_dcache_line_bytes(void) {
    if (__builtin_expect(!__atomic_load_n(&g_ctr_cached, __ATOMIC_ACQUIRE), 0)) {
        cache_ctr_info();
    }
    return g_dcache_line_bytes;
}

void arch_dma_clean_range(uintptr_t kernel_va, size_t byte_length) {
    if (byte_length == 0) return;
    uintptr_t line_bytes = dma_dcache_line_bytes();
    uintptr_t line = kernel_va & ~(line_bytes - 1U);
    uintptr_t end = kernel_va + byte_length;
    for (; line < end; line += line_bytes) {
        __asm__ volatile("dc cvac, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb oshst" ::: "memory");
}

void arch_dma_invalidate_range(uintptr_t kernel_va, size_t byte_length) {
    if (byte_length == 0) return;
    uintptr_t line_bytes = dma_dcache_line_bytes();
    uintptr_t line = kernel_va & ~(line_bytes - 1U);
    uintptr_t end = kernel_va + byte_length;
    for (; line < end; line += line_bytes) {
        __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
    }
    __asm__ volatile("dsb osh" ::: "memory");
}

int arch_mmu_enable(uint16_t lower_asid, uintptr_t lower_root_physical,
                    uintptr_t upper_root_physical) {
    uint64_t mair = MAIR_EL1_VALUE;
    uint64_t features;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(features));
    uint64_t ips = features & 15U;
    if (ips > 5) ips = 5;
    uint64_t asid_bits = (features >> ID_AA64MMFR0_ASIDBITS_SHIFT)
        & ID_AA64MMFR0_ASIDBITS_MASK;
    int asid_16bit = (asid_bits == ID_AA64MMFR0_ASIDBITS_16);
    uint64_t tcr = (TCR_EL1_VALUE & ~(7UL << 32)) | (ips << 32)
        | (asid_16bit ? TCR_EL1_AS_16BIT : 0ULL);
    uint64_t ttbr0 = ((uint64_t)lower_asid << 48) | lower_root_physical;
    uint64_t ttbr1 = upper_root_physical;

    // All MMU configuration in a single asm block to prevent the compiler
    // from inserting memory accesses between system register writes.
    uint64_t sctlr;
    __asm__ volatile(
        "dsb ishst\n"
        "msr mair_el1, %[mair]\n"
        "isb\n"
        "msr tcr_el1, %[tcr]\n"
        "isb\n"
        "msr ttbr0_el1, %[ttbr0]\n"
        "isb\n"
        "msr ttbr1_el1, %[ttbr1]\n"
        "isb\n"
        "tlbi vmalle1is\n"
        "dsb ish\n"
        "isb\n"
        "mrs %[sctlr], sctlr_el1\n"
        "orr %[sctlr], %[sctlr], %[mmu_bits]\n"
        "msr sctlr_el1, %[sctlr]\n"
        "isb\n"
        : [sctlr] "=&r"(sctlr)
        : [mair] "r"(mair), [tcr] "r"(tcr),
          [ttbr0] "r"(ttbr0), [ttbr1] "r"(ttbr1),
          [mmu_bits] "r"((uint64_t)((1ULL << 0) | (1ULL << 2) | (1ULL << 3)
                                    | (1ULL << 4) | (1ULL << 12)
                                    | (1ULL << 14) | (1ULL << 15)
                                    | (1ULL << 19) | (1ULL << 26)))
        : "memory"
    );
    cache_ctr_info();
    (void)asid_pool_set_hardware_limit(asid_16bit ? 65535U : 255U);
    return enable_pan_if_supported();
}

void arch_mmu_read_layout(ArchMmuLayoutSnapshot* out) {
    if (!out) return;
    uint64_t lower, upper, stack, vectors, sctlr;
    __asm__ volatile(
        "mrs %0, ttbr0_el1\n"
        "mrs %1, ttbr1_el1\n"
        "mov %2, sp\n"
        "mrs %3, vbar_el1\n"
        "mrs %4, sctlr_el1"
        : "=r"(lower), "=r"(upper), "=r"(stack), "=r"(vectors), "=r"(sctlr));
    out->lower_root_physical = (uintptr_t)lower;
    out->upper_root_physical = (uintptr_t)upper;
    out->stack_pointer = (uintptr_t)stack;
    out->vector_base = (uintptr_t)vectors;
    out->wxn_enabled = (sctlr & SCTLR_EL1_WXN_BIT) != 0;
}
