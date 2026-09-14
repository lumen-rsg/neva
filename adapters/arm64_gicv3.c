#include "kernel_address.h"
//
// Created by cv2 on 21.04.2026.
//
// GICv3 driver for the QEMU virt machine.
// Supports per-CPU redistributor initialization for SMP.
//

#include "gic.h"
#include "cpulocal.h"
#include "dtb.h"
#include "spinlock.h"
#include <stdint.h>

// QEMU virt GICv3 memory map
#define GICD_BASE       ((uintptr_t)mmio_to_kernel(0x08000000UL))
#define GICR_BASE       ((uintptr_t)mmio_to_kernel(0x080A0000UL))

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
static SpinLock g_distributor_lock;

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

    for (uint32_t frame = 0; frame < DTB_MAX_CPUS; frame++) {
        uintptr_t base = GICR_BASE + (uintptr_t)frame * GICR_STRIDE;
        uint64_t typer = *(volatile uint64_t*)(base + 0x0008);
        if ((uint32_t)(typer >> 32) == affinity) return base;
        if ((typer & (1ULL << 4)) != 0) break;
    }
    return 0;
}

void gic_init(void) {
    // 1. Enable the Distributor (Group 0 + Group 1 + ARE)
    *GICD_CTLR = 0x1F;  // bits 0-2: enable groups, bit 4: ARE (may be ignored in NS)
    while (*GICD_CTLR & (1U << 31)) {}  // Wait for RWP to clear

    // 2. Initialize CPU 0's redistributor and CPU interface
    (void)gic_init_cpu();
}

int gic_init_cpu(void) {
    uintptr_t rd_base = gicr_find_current();
    if (rd_base == 0) return -1;
    uintptr_t sgi_base = rd_base + 0x10000UL;

    // Wake up this CPU's redistributor (clear ProcessorSleep, wait for ChildrenAsleep to clear)
    volatile uint32_t* waker = (volatile uint32_t*)(rd_base + 0x0014);
    *waker &= ~0x2U;  // Clear ProcessorSleep
    while ((*waker & 0x4U) != 0) {
        // Wait for ChildrenAsleep to clear
    }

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

uint32_t gic_acknowledge(void) {
    uint64_t intid;
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(intid));
    __asm__ volatile("isb" ::: "memory");
    return (uint32_t)intid;
}

void gic_end_of_interrupt(uint32_t intid) {
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" : : "r"((uint64_t)intid));
    __asm__ volatile("isb" ::: "memory");
}

void gic_enable_spi(uint32_t spi_id, uint8_t priority) {
    uint64_t flags = spinlock_acquire_irqsave(&g_distributor_lock);
    uint32_t reg_idx = spi_id / 32;
    uint32_t bit = spi_id % 32;

    // QEMU virt describes virtio-mmio SPIs as edge-triggered, active-high.
    // Program the trigger before enabling so a short assertion cannot be lost
    // behind the distributor's reset-default level configuration.
    uint32_t config_index = spi_id / 16U;
    uint32_t config_shift = (spi_id % 16U) * 2U;
    volatile uint32_t* config = GICD_ICFGR(config_index);
    *config = (*config & ~(3U << config_shift)) | (2U << config_shift);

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

void gic_unmask_spi(uint32_t spi_id) {
    // Rearm an already configured interrupt without clearing an edge that
    // arrived while masked, or rewriting another provider's shared fields.
    *GICD_ISENABLER(spi_id / 32U) = 1U << (spi_id % 32U);
    __asm__ volatile("dsb sy" ::: "memory");
}

void gic_disable_spi(uint32_t spi_id) {
    uint32_t reg_idx = spi_id / 32U;
    uint32_t bit = spi_id % 32U;
    volatile uint32_t* disable =
        (volatile uint32_t*)(GICD_BASE + 0x0180 + reg_idx * 4U);
    *disable = 1U << bit;
    __asm__ volatile("dsb sy" ::: "memory");
}
