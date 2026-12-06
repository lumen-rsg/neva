#include "hw_rtc.h"
#include "arch_cpu.h"
#include "dtb.h"
#include "kernel_address.h"
#include "kernel_platform.h"

#define PL031_RTCDR        0x000U
#define PL031_RTCCR        0x00CU
#define PL031_PERIPHID0    0xFE0U
#define PL031_PERIPHID1    0xFE4U
#define PL031_PCELLID0     0xFF0U
#define PL031_PCELLID1     0xFF4U
#define PL031_PCELLID2     0xFF8U
#define PL031_PCELLID3     0xFFCU

#define PL031_CR_START     (1U << 0)
#define PL031_PART_NUMBER  0x031U
#define PL031_PCELL_ID     0xB105F00DU

static uintptr_t g_rtc_phys = 0;
static int g_rtc_ready = 0;

static inline uint32_t pl031_read32(uintptr_t phys, uint32_t offset) {
    return *(volatile uint32_t*)mmio_to_kernel(phys + offset);
}

static inline void pl031_write32(uintptr_t phys, uint32_t offset, uint32_t val) {
    *(volatile uint32_t*)mmio_to_kernel(phys + offset) = val;
}

static int pl031_probe(uintptr_t phys) {
    uint32_t cid = (pl031_read32(phys, PL031_PCELLID0) & 0xFFU)
                 | ((pl031_read32(phys, PL031_PCELLID1) & 0xFFU) << 8)
                 | ((pl031_read32(phys, PL031_PCELLID2) & 0xFFU) << 16)
                 | ((pl031_read32(phys, PL031_PCELLID3) & 0xFFU) << 24);
    if (cid != PL031_PCELL_ID) {
        return -1;
    }

    uint32_t pid0 = pl031_read32(phys, PL031_PERIPHID0) & 0xFFU;
    uint32_t pid1 = pl031_read32(phys, PL031_PERIPHID1) & 0x0FU;
    uint32_t part = pid0 | (pid1 << 8);
    if (part != PL031_PART_NUMBER) {
        return -1;
    }

    return 0;
}

int platform_hw_rtc_init(const DeviceInfo* info) {
    uintptr_t phys = kernel_platform()->rtc;
    if (info && info->platform_handle) {
        const DtbInfo* dtb = (const DtbInfo*)info->platform_handle;
        if (dtb->rtc_base != 0) {
            phys = dtb->rtc_base;
        }
    }

    if (phys == 0) {
        g_rtc_phys = 0;
        g_rtc_ready = 0;
        return -1;
    }

    if (pl031_probe(phys) != 0) {
        g_rtc_phys = 0;
        g_rtc_ready = 0;
        return -1;
    }

    uint32_t cr = pl031_read32(phys, PL031_RTCCR);
    if ((cr & PL031_CR_START) == 0) {
        pl031_write32(phys, PL031_RTCCR, cr | PL031_CR_START);
        arch_memory_barrier_system();
    }

    g_rtc_phys = phys;
    g_rtc_ready = 1;
    return 0;
}

int platform_hw_rtc_read_epoch(uint64_t* epoch_seconds) {
    if (!epoch_seconds || !g_rtc_ready || g_rtc_phys == 0) {
        return -1;
    }

    *epoch_seconds = (uint64_t)pl031_read32(g_rtc_phys, PL031_RTCDR);
    return 0;
}
