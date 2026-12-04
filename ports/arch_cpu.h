#pragma once
#include <stdint.h>

// Architecture-neutral CPU synchronization and stack inspection primitives.
void arch_cpu_send_event(void);
void arch_cpu_wait_event(void);
void arch_cpu_wait_interrupt(void);
void arch_memory_barrier_system(void);
uintptr_t arch_read_stack_pointer(void);
