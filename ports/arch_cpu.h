#pragma once
#include <stdint.h>

// Architecture-neutral CPU synchronization, register, counter, and trap helpers.
void arch_cpu_send_event(void);
void arch_cpu_wait_event(void);
void arch_cpu_wait_interrupt(void);
void arch_memory_barrier_system(void);
void arch_memory_barrier_store(void);
uintptr_t arch_read_stack_pointer(void);

uint64_t arch_cpu_read_id(void);
uint64_t arch_cpu_affinity_id(void);
void* arch_cpu_get_local(void);
void arch_cpu_set_local(void* ptr);

void arch_irq_disable(void);
void arch_irq_enable(void);
void arch_irq_disable_all(void);

uint64_t arch_counter_read(void);
uint64_t arch_virtual_counter_read(void);
uint64_t arch_counter_frequency(void);

void arch_capture_call_context(uintptr_t* sp, uintptr_t* fp, uintptr_t* lr);
uint64_t arch_trap_read_syndrome(void);
uintptr_t arch_trap_read_fault_address(void);
void arch_kernel_sleep_ms(uint64_t milliseconds);
