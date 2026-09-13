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

#define BOOT_IRQ_CPUS 8U
// Logical index is established in TPIDR_EL1 by the diagnostic entry.
uint32_t boot_irq_cpu_index(void);
uint64_t boot_irq_cpu_ticks(uint32_t cpu);
uint64_t boot_irq_cpu_unexpected(uint32_t cpu);
uint64_t boot_irq_cpu_sgis(uint32_t cpu);
int boot_irq_send_sgi(uint64_t mpidr);
