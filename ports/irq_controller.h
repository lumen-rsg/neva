#pragma once
#include <stdint.h>

int irq_controller_init(void);
int irq_controller_init_cpu(void);
uint32_t irq_controller_acknowledge(void);
void irq_controller_eoi(uint32_t intid);
void irq_controller_enable_line(uint32_t intid, uint8_t priority,
                                int level_triggered);
void irq_controller_disable_line(uint32_t intid);
void irq_controller_unmask_line(uint32_t intid);
void irq_controller_send_reschedule(void);
void irq_controller_wake_cpu(uint32_t cpu_id);
