#pragma once
#include <stdint.h>

// GICv3 driver API
int      gic_init(void);
int      gic_init_cpu(void);
uint32_t gic_acknowledge(void);
void     gic_end_of_interrupt(uint32_t intid);
void     gic_enable_spi(uint32_t spi_id, uint8_t priority);
void     gic_enable_spi_level(uint32_t spi_id, uint8_t priority);
void     gic_disable_spi(uint32_t spi_id);
void     gic_unmask_spi(uint32_t spi_id);
void     gic_send_reschedule(void);
void     gic_send_reschedule_cpu(uint32_t cpu_id);
