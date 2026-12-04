#include "arch_cpu.h"

void arch_cpu_send_event(void) {
    __asm__ volatile("sev" ::: "memory");
}

void arch_cpu_wait_event(void) {
    __asm__ volatile("wfe" ::: "memory");
}

void arch_cpu_wait_interrupt(void) {
    __asm__ volatile("dsb ish\nwfi" ::: "memory");
}

void arch_memory_barrier_system(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

uintptr_t arch_read_stack_pointer(void) {
    uintptr_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp;
}
