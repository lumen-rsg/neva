#include "arch_cpu.h"
#include "cpulocal.h"
#include "neva_abi.h"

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

void arch_memory_barrier_store(void) {
    __asm__ volatile("dsb ishst" ::: "memory");
}

uintptr_t arch_read_stack_pointer(void) {
    uintptr_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

uint64_t arch_cpu_read_id(void) {
    uintptr_t local = 0;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(local));
    if (local == 0U) return 0ULL;
    return (uint64_t)((const CpuLocal*)local)->cpu_id;
}

uint64_t arch_cpu_affinity_id(void) {
    uint64_t mpidr;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    return mpidr & 0x000000FF00FFFFFFULL;
}

void* arch_cpu_get_local(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(val));
    return (void*)val;
}

void arch_cpu_set_local(void* ptr) {
    __asm__ volatile("msr tpidr_el1, %0" : : "r"((uint64_t)ptr) : "memory");
}

void arch_irq_disable(void) {
    __asm__ volatile("msr daifset, #2" ::: "memory");
}

void arch_irq_enable(void) {
    __asm__ volatile("msr daifclr, #2" ::: "memory");
}

void arch_irq_disable_all(void) {
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
}

uint64_t arch_counter_read(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(val));
    return val;
}

uint64_t arch_virtual_counter_read(void) {
    uint64_t val;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(val));
    return val;
}

uint64_t arch_counter_frequency(void) {
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    return freq;
}

void arch_capture_call_context(uintptr_t* sp, uintptr_t* fp, uintptr_t* lr) {
    uintptr_t sp_val;
    uintptr_t fp_val;
    uintptr_t lr_val;
    __asm__ volatile("mov %0, sp" : "=r"(sp_val));
    __asm__ volatile("mov %0, x29" : "=r"(fp_val));
    __asm__ volatile("mov %0, x30" : "=r"(lr_val));
    if (sp) *sp = sp_val;
    if (fp) *fp = fp_val;
    if (lr) *lr = lr_val;
}

uint64_t arch_trap_read_syndrome(void) {
    uint64_t esr;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    return esr;
}

uintptr_t arch_trap_read_fault_address(void) {
    uint64_t far;
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    return (uintptr_t)far;
}

void arch_kernel_sleep_ms(uint64_t milliseconds) {
    register uint64_t arg0 __asm__("x0") = milliseconds;
    register uint64_t syscall __asm__("x8") = SYS_SLEEP;
    __asm__ volatile("svc #0" : "+r"(arg0) : "r"(syscall) : "memory");
}
