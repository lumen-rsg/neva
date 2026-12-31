#include "irq_controller.h"
#include "debug.h"
#include "arch/arm64/gic.h"

int irq_controller_init(void) {
    if (gic_init() < 0) return -1;
    LOG_INFO0("GICv3 initialized.\n");
    return 0;
}

int irq_controller_init_cpu(void) {
    return gic_init_cpu();
}

uint32_t irq_controller_acknowledge(void) {
    uint64_t intid;
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(intid));
    return (uint32_t)intid;
}

void irq_controller_eoi(uint32_t intid) {
    if (intid >= 1020U) return;
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\nisb"
                     : : "r"((uint64_t)intid) : "memory");
}

void irq_controller_enable_line(uint32_t intid, uint8_t priority,
                                int level_triggered) {
    if (level_triggered) {
        gic_enable_spi_level(intid, priority);
    } else {
        gic_enable_spi(intid, priority);
    }
}

void irq_controller_disable_line(uint32_t intid) {
    gic_disable_spi(intid);
}

void irq_controller_unmask_line(uint32_t intid) {
    gic_unmask_spi(intid);
}

void irq_controller_send_reschedule(void) {
    gic_send_reschedule();
}

void irq_controller_wake_cpu(uint32_t cpu_id) {
    gic_send_reschedule_cpu(cpu_id);
}

int irq_controller_is_spurious(uint32_t intid) {
    return intid >= 1020U;
}

int irq_controller_is_reschedule(uint32_t intid) {
    return intid == 1U;
}
