#pragma once

#include "driver.h"
#include <stdint.h>

#define TIMER_PPI_ID 30U

void timer_init(void);
int timer_init_cpu(void);
void timer_rearm(void);
void timer_disarm(void);
void timer_arm_after_ns(uint64_t delta_ns);
uint64_t timer_get_frequency(void);
uint64_t timer_get_quantum_ticks(void);
IDriver* timer_get_driver(void);
