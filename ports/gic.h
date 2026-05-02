#pragma once
#include <stdint.h>

// GICv3 driver API
void     gic_init(void);
void     gic_init_cpu(uint32_t cpu_id);
uint32_t gic_acknowledge(void);
void     gic_end_of_interrupt(uint32_t intid);
void     gic_enable_spi(uint32_t spi_id, uint8_t priority);
