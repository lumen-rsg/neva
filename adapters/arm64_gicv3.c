//
// Created by cv2 on 21.04.2026.
//
// GICv3 driver for the QEMU virt machine.
// Supports per-CPU redistributor initialization for SMP.
//

#include "gic.h"
#include "cpulocal.h"
#include <stdint.h>

// QEMU virt GICv3 memory map
#define GICD_BASE       0x08000000UL
#define GICR_BASE       0x080A0000UL

// Each CPU's redistributor occupies two 64KB frames (RD + SGI)
#define GICR_STRIDE     0x20000UL

// Distributor registers
#define GICD_CTLR       ((volatile uint32_t*)(GICD_BASE + 0x0000))
#define GICD_ISENABLER(n)  ((volatile uint32_t*)(GICD_BASE + 0x0100 + (n) * 4))
#define GICD_IPRIORITYR(n) ((volatile uint8_t*)(GICD_BASE + 0x0400 + (n)))
#define GICD_ITARGETSR(n)  ((volatile uint32_t*)(GICD_BASE + 0x0800 + ((n) / 4) * 4))
#define GICD_IROUTER(n)    ((volatile uint64_t*)(GICD_BASE + 0x6000 + (uint64_t)(n) * 8))

// Non-secure physical timer PPI
#define TIMER_PPI_ID    30

// Compute per-CPU redistributor base addresses
static uintptr_t gicr_rd_base(uint32_t cpu_id) {
    return GICR_BASE + (uintptr_t)cpu_id * GICR_STRIDE;
}

static uintptr_t gicr_sgi_base(uint32_t cpu_id) {
    return gicr_rd_base(cpu_id) + 0x10000UL;
}

void gic_init(void) {
    // 1. Enable the Distributor (Group 0 + Group 1 + ARE)
    *GICD_CTLR = 0x1F;  // bits 0-2: enable groups, bit 4: ARE (may be ignored in NS)
    while (*GICD_CTLR & (1U << 31)) {}  // Wait for RWP to clear

    // 2. Initialize CPU 0's redistributor and CPU interface
    gic_init_cpu(0);
}

void gic_init_cpu(uint32_t cpu_id) {
    uintptr_t rd_base = gicr_rd_base(cpu_id);
    uintptr_t sgi_base = gicr_sgi_base(cpu_id);

    // Wake up this CPU's redistributor (clear ProcessorSleep, wait for ChildrenAsleep to clear)
    volatile uint32_t* waker = (volatile uint32_t*)(rd_base + 0x0014);
    *waker &= ~0x2U;  // Clear ProcessorSleep
    while ((*waker & 0x4U) != 0) {
        // Wait for ChildrenAsleep to clear
    }

    // Assign timer PPI to Group 1 (non-secure)
    volatile uint32_t* group0 = (volatile uint32_t*)(sgi_base + 0x0080);
    *group0 |= (1U << TIMER_PPI_ID);

    // Set timer PPI priority (byte-accessible, indexed by INTID)
    volatile uint8_t* prio_base = (volatile uint8_t*)(sgi_base + 0x0400);
    prio_base[TIMER_PPI_ID] = 0xA0;

    // Clear any pending timer interrupt
    volatile uint32_t* icpendr0 = (volatile uint32_t*)(sgi_base + 0x0280);
    *icpendr0 = (1U << TIMER_PPI_ID);

    // Enable the timer PPI in this CPU's redistributor
    volatile uint32_t* isenabler0 = (volatile uint32_t*)(sgi_base + 0x0100);
    *isenabler0 |= (1U << TIMER_PPI_ID);

    // Enable CPU interface via system registers
    __asm__ volatile("msr ICC_SRE_EL1, %0" : : "r"((uint64_t)0x7));
    __asm__ volatile("isb" ::: "memory");

    __asm__ volatile("msr ICC_PMR_EL1, %0" : : "r"((uint64_t)0xF0));
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0" : : "r"((uint64_t)0x1));
    __asm__ volatile("isb" ::: "memory");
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
    uint32_t reg_idx = spi_id / 32;
    uint32_t bit = spi_id % 32;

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
    *GICD_IROUTER(spi_id) = 0;  // affinity 0.0.0.0 = CPU 0 (only if ARE=1)

    // Set priority
    *GICD_IPRIORITYR(spi_id) = priority;

    // Clear pending
    volatile uint32_t* pend_reg = (volatile uint32_t*)(GICD_BASE + 0x0280 + reg_idx * 4);
    *pend_reg = (1U << bit);

    // Enable
    *GICD_ISENABLER(reg_idx) = (1U << bit);
}
