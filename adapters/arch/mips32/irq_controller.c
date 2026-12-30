#include "irq_controller.h"
#include "debug.h"
#include "timer.h"

#define HIF_CPU_INTR1_MASK_W0_SET 0xB0411418UL
#define HIF_CPU_INTR1_MASK_W1_SET 0xB041141CUL
#define HIF_CPU_INTR1_MASK_W2_SET 0xB0411420UL

#define CP0_STATUS_IM2 (1U << 10)
#define CP0_STATUS_IM7 (1U << 15)

static inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t*)addr = val;
}

int irq_controller_init(void) {
    mmio_write32(HIF_CPU_INTR1_MASK_W0_SET, 0xFFFFFFFFU);
    mmio_write32(HIF_CPU_INTR1_MASK_W1_SET, 0xFFFFFFFFU);
    mmio_write32(HIF_CPU_INTR1_MASK_W2_SET, 0xFFFFFFFFU);
    __asm__ volatile("sync" ::: "memory");

    int rc = irq_controller_init_cpu();
    if (rc == 0) LOG_INFO0("BCM7231 CP0/HIF_INTR1 initialized.\n");
    return rc;
}

int irq_controller_init_cpu(void) {
    uint32_t status;
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    status &= ~0x0000FF00U;
    status |= CP0_STATUS_IM7 | CP0_STATUS_IM2;
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(status) : "memory");
    return 0;
}

uint32_t irq_controller_acknowledge(void) {
    uint32_t cause, status;
    __asm__ volatile("mfc0 %0, $13" : "=r"(cause));
    __asm__ volatile("mfc0 %0, $12" : "=r"(status));
    if ((cause & status & CP0_STATUS_IM7) != 0U) {
        return TIMER_PPI_ID;
    }
    return 1023U;
}

void irq_controller_eoi(uint32_t intid) {
    (void)intid;
}

void irq_controller_enable_line(uint32_t intid, uint8_t priority,
                                int level_triggered) {
    (void)intid;
    (void)priority;
    (void)level_triggered;
}

void irq_controller_disable_line(uint32_t intid) {
    (void)intid;
}

void irq_controller_unmask_line(uint32_t intid) {
    (void)intid;
}

void irq_controller_send_reschedule(void) {
}

void irq_controller_wake_cpu(uint32_t cpu_id) {
    (void)cpu_id;
}

int irq_controller_is_spurious(uint32_t intid) {
    return intid >= 1020U;
}

int irq_controller_is_reschedule(uint32_t intid) {
    (void)intid;
    return 0;
}
