#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uintptr_t distributor;
    size_t distributor_size;
    uintptr_t redistributors;
    size_t redistributors_size;
    uint32_t timer_intid;
} BootIrqResources;

int boot_irq_init(const BootIrqResources* resources);
void boot_irq_dispatch(void);
void boot_timer_start(void);
void boot_timer_stop(void);
uint64_t boot_timer_count(void);
uint64_t boot_irq_unexpected_count(void);
uintptr_t boot_irq_redistributor(void);
