#include "kernel_address.h"
#include "kernel_platform.h"
//
// Created by cv2 on 21.04.2026.
//
// GICv3 driver for the QEMU virt machine.
// Supports per-CPU redistributor initialization for SMP.
//

#include "arch/arm64/gic.h"
#include "cpulocal.h"
#include "dtb.h"
#include "spinlock.h"
#include <stdint.h>

// QEMU virt GICv3 memory map
#define GICD_BASE       ((uintptr_t)mmio_to_kernel(kernel_platform()->gicd))
#define GICR_BASE       ((uintptr_t)mmio_to_kernel(kernel_platform()->gicr))

// Each CPU's redistributor occupies two 64KB frames (RD + SGI)
#define GICR_STRIDE     0x20000UL

// Distributor registers
#define GICD_CTLR       ((volatile uint32_t*)(GICD_BASE + 0x0000))
#define GICD_ISENABLER(n)  ((volatile uint32_t*)(GICD_BASE + 0x0100 + (n) * 4))
#define GICD_IPRIORITYR(n) ((volatile uint8_t*)(GICD_BASE + 0x0400 + (n)))
#define GICD_ITARGETSR(n)  ((volatile uint32_t*)(GICD_BASE + 0x0800 + ((n) / 4) * 4))
#define GICD_IROUTER(n)    ((volatile uint64_t*)(GICD_BASE + 0x6000 + (uint64_t)(n) * 8))
#define GICD_ICFGR(n)      ((volatile uint32_t*)(GICD_BASE + 0x0C00 + (n) * 4))

// Different SPIs share group/configuration words. All read-modify-write
// programming must be serialized across independent EL0 device providers.
static _Alignas(64) SpinLock g_distributor_lock;

// Non-secure physical timer PPI
#define TIMER_PPI_ID    30
#define RESCHEDULE_SGI_ID 1

// GIC redistributor frames are described by affinity, not Neva's logical CPU
// index. Scan the bounded frame sequence and honor GICR_TYPER.Last.
static uintptr_t gicr_find_current(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    uint32_t affinity = (uint32_t)(mpidr & 0xFFFFFFU)
        | (uint32_t)((mpidr >> 8) & 0xFF000000U);

    for (size_t offset = 0; offset + GICR_STRIDE <= kernel_platform()->gicr_size;) {
        uintptr_t base = GICR_BASE + offset;
        uint64_t typer = *(volatile uint64_t*)(base + 0x0008);
        if ((uint32_t)(typer >> 32) == affinity) return base;
        if ((typer & (1ULL << 4)) != 0) break;
        offset += (typer & (1ULL << 1)) ? 0x40000 : GICR_STRIDE;
    }
    return 0;
}

static int wait_clear(volatile uint32_t* address, uint32_t bits) {
    for (uint32_t attempt = 0; attempt < 1000000; attempt++) {
        if (!(*address & bits)) return 0;
        __asm__ volatile("yield");
    }
    return -1;
}

int gic_init(void) {
    // Retire firmware interrupt ownership before enabling affinity routing.
    *GICD_CTLR = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear(GICD_CTLR, 1U << 31) < 0) return -1;
    uint32_t lines = ((*(volatile uint32_t*)(GICD_BASE + 4) & 31U) + 1) * 32;
    if (lines > 1020) lines = 1020;
    for (uint32_t id = 32; id < lines; id += 32)
        *(volatile uint32_t*)(GICD_BASE + 0x180 + (id / 32) * 4) = UINT32_MAX;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear(GICD_CTLR, 1U << 31) < 0) return -1;
    *GICD_CTLR = 1U << 4;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear(GICD_CTLR, 1U << 31) < 0) return -1;
    *GICD_CTLR = (1U << 4) | 3U; // Non-secure Group 1 delivery.
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear(GICD_CTLR, 1U << 31) < 0) return -1;
    return gic_init_cpu();
}

int gic_init_cpu(void) {
    uintptr_t rd_base = gicr_find_current();
    if (rd_base == 0) return -1;
    uintptr_t sgi_base = rd_base + 0x10000UL;

    // Wake up this CPU's redistributor (clear ProcessorSleep, wait for ChildrenAsleep to clear)
    volatile uint32_t* waker = (volatile uint32_t*)(rd_base + 0x0014);
    *waker &= ~0x2U;  // Clear ProcessorSleep
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear(waker, 4U) < 0) return -1;
    *(volatile uint32_t*)(sgi_base + 0x180) = UINT32_MAX;
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear((volatile uint32_t*)rd_base, 1U << 3) < 0) return -1;

    // Assign timer PPI to Group 1 (non-secure)
    volatile uint32_t* group0 = (volatile uint32_t*)(sgi_base + 0x0080);
    *group0 |= (1U << TIMER_PPI_ID) | (1U << RESCHEDULE_SGI_ID);

    // Set timer PPI priority (byte-accessible, indexed by INTID)
    volatile uint8_t* prio_base = (volatile uint8_t*)(sgi_base + 0x0400);
    prio_base[TIMER_PPI_ID] = 0xA0;
    prio_base[RESCHEDULE_SGI_ID] = 0x80;

    // Clear any pending timer interrupt
    volatile uint32_t* icpendr0 = (volatile uint32_t*)(sgi_base + 0x0280);
    *icpendr0 = (1U << TIMER_PPI_ID) | (1U << RESCHEDULE_SGI_ID);

    // Enable the timer PPI in this CPU's redistributor
    volatile uint32_t* isenabler0 = (volatile uint32_t*)(sgi_base + 0x0100);
    *isenabler0 |= (1U << TIMER_PPI_ID) | (1U << RESCHEDULE_SGI_ID);

    *(volatile uint32_t*)(sgi_base + 0x380) = (1U << TIMER_PPI_ID) | (1U << RESCHEDULE_SGI_ID);
    *(volatile uint32_t*)(sgi_base + 0xc04) &= ~(3U << ((TIMER_PPI_ID - 16U) * 2));
    __asm__ volatile("dsb sy" ::: "memory");
    if (wait_clear((volatile uint32_t*)rd_base, 1U << 3) < 0) return -1;
    __asm__ volatile("msr ICC_CTLR_EL1, xzr\nmsr ICC_BPR1_EL1, xzr" ::: "memory");

    // Enable CPU interface via system registers
    __asm__ volatile("msr ICC_SRE_EL1, %0" : : "r"((uint64_t)0x7));
    __asm__ volatile("isb" ::: "memory");

    __asm__ volatile("msr ICC_PMR_EL1, %0" : : "r"((uint64_t)0xF0));
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0" : : "r"((uint64_t)0x1));
    __asm__ volatile("isb" ::: "memory");
    return 0;
}

void gic_send_reschedule(void) {
    // IRM=1 broadcasts SGI 1 to every PE except the caller. The target CPU
    // observes THREAD_DYING at its IRQ scheduling boundary.
    uint64_t sgi = (1ULL << 40) | ((uint64_t)RESCHEDULE_SGI_ID << 24);
    __asm__ volatile("dsb ishst\nmsr ICC_SGI1R_EL1, %0\nisb"
                     : : "r"(sgi) : "memory");
}

void gic_send_reschedule_cpu(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS || (cpu_id != 0U && !g_cpu_locals[cpu_id].online)) {
        gic_send_reschedule();
        return;
    }
    uint64_t mpidr = g_cpu_locals[cpu_id].mpidr;
    uint64_t aff0 = mpidr & 0xFFULL;
    if (aff0 >= 16ULL) {
        gic_send_reschedule();
        return;
    }
    uint64_t aff1 = (mpidr >> 8) & 0xFFULL;
    uint64_t aff2 = (mpidr >> 16) & 0xFFULL;
    uint64_t aff3 = (mpidr >> 32) & 0xFFULL;
    uint64_t sgi = (aff3 << 48)
        | (aff2 << 32)
        | ((uint64_t)RESCHEDULE_SGI_ID << 24)
        | (aff1 << 16)
        | (1ULL << aff0);
    __asm__ volatile("dsb ishst\nmsr ICC_SGI1R_EL1, %0\nisb"
                     : : "r"(sgi) : "memory");
}

uint32_t gic_acknowledge(void) {
    uint64_t intid;
    // IRQs remain masked across handle_irq, so ICC_IAR1_EL1 does not need a
    // trailing context-synchronizing isb.
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(intid));
    return (uint32_t)intid;
}

void gic_end_of_interrupt(uint32_t intid) {
    if (intid >= 1020U) return;
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" : : "r"((uint64_t)intid));
    __asm__ volatile("isb" ::: "memory");
}

static void enable_spi(uint32_t spi_id, uint8_t priority, int edge) {
    if (spi_id < 32U || spi_id >= 1020U) return;
    uint64_t flags = spinlock_acquire_irqsave(&g_distributor_lock);
    uint32_t reg_idx = spi_id / 32;
    uint32_t bit = spi_id % 32;

    // Program the source trigger before unmasking: level for UART RX, edge
    // for the existing QEMU virtio transport contract.
    uint32_t config_index = spi_id / 16U;
    uint32_t config_shift = (spi_id % 16U) * 2U;
    volatile uint32_t* config = GICD_ICFGR(config_index);
    *config = (*config & ~(3U << config_shift)) | ((edge ? 2U : 0U) << config_shift);

    // Assign to Group 1 (non-secure)
    volatile uint32_t* group_reg = (volatile uint32_t*)(GICD_BASE + 0x0080 + reg_idx * 4);
    *group_reg |= (1U << bit);

    // Route to CPU 0 — set both legacy (ITARGETSR) and affinity (IROUTER) targeting
    // so it works regardless of ARE state
    {
        uint32_t shift = (spi_id % 4) * 8;
        volatile uint32_t* tgt = GICD_ITARGETSR(spi_id);
        *tgt = (*tgt & ~(0xFFU << shift)) | (0x01U << shift);  // bit0 = CPU 0
    }
    // Route to any participating PE. This avoids baking CPU 0's physical
    // affinity into delegated-device policy and remains valid on UP systems.
    *GICD_IROUTER(spi_id) = 1ULL << 31;

    // Set priority
    *GICD_IPRIORITYR(spi_id) = priority;

    // Clear pending
    volatile uint32_t* pend_reg = (volatile uint32_t*)(GICD_BASE + 0x0280 + reg_idx * 4);
    *pend_reg = (1U << bit);

    // Enable
    *GICD_ISENABLER(reg_idx) = (1U << bit);
    __asm__ volatile("dsb sy" ::: "memory");
    spinlock_release(&g_distributor_lock);
    spinlock_irq_restore(flags);
}

void gic_enable_spi(uint32_t spi_id, uint8_t priority) {
    enable_spi(spi_id, priority, 1);
}

void gic_enable_spi_level(uint32_t spi_id, uint8_t priority) {
    enable_spi(spi_id, priority, 0);
}

void gic_unmask_spi(uint32_t spi_id) {
    if (spi_id < 32U || spi_id >= 1020U) return;
    // Rearm an already configured interrupt without clearing an edge that
    // arrived while masked, or rewriting another provider's shared fields.
    *GICD_ISENABLER(spi_id / 32U) = 1U << (spi_id % 32U);
    __asm__ volatile("dsb sy" ::: "memory");
}

void gic_disable_spi(uint32_t spi_id) {
    if (spi_id < 32U || spi_id >= 1020U) return;
    uint32_t reg_idx = spi_id / 32U;
    uint32_t bit = spi_id % 32U;
    volatile uint32_t* disable =
        (volatile uint32_t*)(GICD_BASE + 0x0180 + reg_idx * 4U);
    *disable = 1U << bit;
    __asm__ volatile("dsb sy" ::: "memory");
}
