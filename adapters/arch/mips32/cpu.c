#include "arch_cpu.h"
#include <stddef.h>

#define BCM7231_CP0_COUNT_HZ 371000000ULL
#define BCM7231_TICKS_PER_MS 371000U

static int g_in_trap;
static uint32_t g_trap_cause;
static uintptr_t g_trap_badvaddr;

void mips32_set_saved_trap(int active, uint32_t cause, uintptr_t badvaddr) {
    g_in_trap = active;
    g_trap_cause = cause;
    g_trap_badvaddr = badvaddr;
}

static void* g_cpu_local_ptr;
static uint64_t g_counter_high;
static uint32_t g_counter_last;

static inline uint32_t read_cp0_status(void) {
    uint32_t v;
    __asm__ volatile("mfc0 %0, $12" : "=r"(v));
    return v;
}

static inline void write_cp0_status(uint32_t v) {
    __asm__ volatile(
        "mtc0 %0, $12\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        "sll $zero, $zero, 1\n"
        :: "r"(v) : "memory"
    );
}

void arch_cpu_send_event(void) {
    __asm__ volatile("sync" ::: "memory");
}

void arch_cpu_wait_event(void) {
    if ((read_cp0_status() & 1U) == 0U) {
        __asm__ volatile(
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            "sll $zero, $zero, 1\n"
            ::: "memory");
        return;
    }
    __asm__ volatile("wait" ::: "memory");
}

void arch_cpu_wait_interrupt(void) {
    if ((read_cp0_status() & 1U) == 0U) {
        for (int i = 0; i < 32; i++) {
            uint32_t cause;
            __asm__ volatile("mfc0 %0, $13" : "=r"(cause));
            if ((cause & (1U << 15)) != 0U) {
                break;
            }
            __asm__ volatile(
                "sll $zero, $zero, 1\n"
                "sll $zero, $zero, 1\n"
                "sll $zero, $zero, 1\n"
                "sll $zero, $zero, 1\n"
                ::: "memory");
        }
        return;
    }
    __asm__ volatile("wait" ::: "memory");
}

void arch_memory_barrier_system(void) {
    __asm__ volatile("sync" ::: "memory");
}

void arch_memory_barrier_store(void) {
    __asm__ volatile("sync" ::: "memory");
}

uintptr_t arch_read_stack_pointer(void) {
    uintptr_t sp;
    __asm__ volatile("move %0, $sp" : "=r"(sp));
    return sp;
}

uint64_t arch_cpu_read_id(void) {
    return 0ULL;
}

uint64_t arch_cpu_affinity_id(void) {
    return 0ULL;
}

void* arch_cpu_get_local(void) {
    return g_cpu_local_ptr;
}

void arch_cpu_set_local(void* ptr) {
    g_cpu_local_ptr = ptr;
}

void arch_irq_disable(void) {
    write_cp0_status(read_cp0_status() & ~1U);
}

void arch_irq_enable(void) {
    write_cp0_status(read_cp0_status() | 1U);
}

void arch_irq_disable_all(void) {
    write_cp0_status(read_cp0_status() & ~1U);
}

uint64_t arch_counter_read(void) {
    uint32_t status = read_cp0_status();
    if (status & 1U) write_cp0_status(status & ~1U);

    uint32_t now;
    __asm__ volatile("mfc0 %0, $9" : "=r"(now));
    if (now < g_counter_last) {
        g_counter_high += (1ULL << 32);
    }
    g_counter_last = now;
    uint64_t val = g_counter_high | (uint64_t)now;

    if (status & 1U) write_cp0_status(status);
    return val;
}

uint64_t arch_virtual_counter_read(void) {
    return arch_counter_read();
}

uint64_t arch_counter_frequency(void) {
    return BCM7231_CP0_COUNT_HZ;
}

void arch_capture_call_context(uintptr_t* sp, uintptr_t* fp, uintptr_t* lr) {
    uintptr_t cur_sp, cur_fp, cur_ra;
    __asm__ volatile("move %0, $sp" : "=r"(cur_sp));
    __asm__ volatile("move %0, $fp" : "=r"(cur_fp));
    __asm__ volatile("move %0, $ra" : "=r"(cur_ra));
    if (sp) *sp = cur_sp;
    if (fp) *fp = cur_fp;
    if (lr) *lr = cur_ra;
}

uint64_t arch_trap_read_syndrome(void) {
    if (g_in_trap) return (uint64_t)g_trap_cause;
    uint32_t cause;
    __asm__ volatile("mfc0 %0, $13" : "=r"(cause));
    return (uint64_t)cause;
}

uintptr_t arch_trap_read_fault_address(void) {
    if (g_in_trap) return g_trap_badvaddr;
    uintptr_t badvaddr;
    __asm__ volatile("mfc0 %0, $8" : "=r"(badvaddr));
    return badvaddr;
}

void arch_kernel_sleep_ms(uint64_t milliseconds) {
    for (uint64_t m = 0; m < milliseconds; m++) {
        uint32_t start;
        __asm__ volatile("mfc0 %0, $9" : "=r"(start));
        for (;;) {
            uint32_t now;
            __asm__ volatile("mfc0 %0, $9" : "=r"(now));
            if ((uint32_t)(now - start) >= BCM7231_TICKS_PER_MS) {
                break;
            }
        }
    }
}

uint64_t __atomic_load_8(const volatile void* ptr, int memorder) {
    (void)memorder;
    uint32_t status = read_cp0_status();
    if (status & 1U) write_cp0_status(status & ~1U);
    uint64_t v = *(const volatile uint64_t*)ptr;
    if (status & 1U) write_cp0_status(status);
    return v;
}

void __atomic_store_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t status = read_cp0_status();
    if (status & 1U) write_cp0_status(status & ~1U);
    *(volatile uint64_t*)ptr = val;
    if (status & 1U) write_cp0_status(status);
}

uint64_t __atomic_fetch_add_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t status = read_cp0_status();
    if (status & 1U) write_cp0_status(status & ~1U);
    uint64_t old = *(volatile uint64_t*)ptr;
    *(volatile uint64_t*)ptr = old + val;
    if (status & 1U) write_cp0_status(status);
    return old;
}

uint64_t __atomic_fetch_sub_8(volatile void* ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t status = read_cp0_status();
    if (status & 1U) write_cp0_status(status & ~1U);
    uint64_t old = *(volatile uint64_t*)ptr;
    *(volatile uint64_t*)ptr = old - val;
    if (status & 1U) write_cp0_status(status);
    return old;
}
