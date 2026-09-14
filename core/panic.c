#include "kernel_address.h"
#include "panic.h"
#include "cpulocal.h"
#include "mmu.h"
#include <stddef.h>
#include <stdint.h>

#define UART0_DR ((volatile uint32_t*)mmio_to_kernel(0x09000000UL))
#define UART0_FR ((volatile uint32_t*)mmio_to_kernel(0x09000018UL))
#define THREAD_KERNEL_STACK_SIZE 16384U

extern char __text_start[];
extern char __text_end[];
extern char __cpu_stacks_start[];

static PanicRecord g_panic_records[MAX_CPUS];
static uint64_t g_panic_sequences[MAX_CPUS];

static void emergency_putc(char c) {
    while (*UART0_FR & (1U << 5));
    *UART0_DR = (uint32_t)(uint8_t)c;
}

static void emergency_write(const char* text) {
    if (!text) return;
    while (*text) emergency_putc(*text++);
}

static void emergency_u64(uint64_t value) {
    char digits[20];
    size_t count = 0;
    if (value == 0) {
        emergency_putc('0');
        return;
    }
    while (value != 0) {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    }
    while (count != 0) emergency_putc(digits[--count]);
}

static void emergency_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    emergency_write("0x");
    for (int shift = 60; shift >= 0; shift -= 4) {
        emergency_putc(digits[(value >> shift) & 0xFU]);
    }
}

static uint32_t panic_cpu_id(void) {
    CpuLocal* cpu = cpulocal_get();
    return cpu && cpu->cpu_id < MAX_CPUS ? cpu->cpu_id : 0;
}

static int text_address(uintptr_t address) {
    return address >= (uintptr_t)__text_start && address < (uintptr_t)__text_end;
}

static void stack_bounds(uint32_t cpu_id, uintptr_t* low, uintptr_t* high) {
    CpuLocal* cpu = cpulocal_get();
    NevaThread* thread = cpu ? cpu->current_thread : NULL;
    if (thread && thread->k_stack) {
        *low = (uintptr_t)thread->k_stack;
        *high = *low + THREAD_KERNEL_STACK_SIZE;
        return;
    }

    *low = (uintptr_t)__cpu_stacks_start + (uintptr_t)cpu_id * CPU_BOOT_STACK_STRIDE;
    *high = *low + CPU_BOOT_STACK_BYTES;
}

static void capture_backtrace(PanicRecord* record, uintptr_t pc, uintptr_t lr,
                              uintptr_t frame_pointer) {
    uintptr_t stack_low;
    uintptr_t stack_high;
    stack_bounds(record->cpu_id, &stack_low, &stack_high);

    if (text_address(pc)) record->backtrace[record->backtrace_count++] = pc;
    if (record->backtrace_count < PANIC_BACKTRACE_MAX && text_address(lr)
        && (record->backtrace_count == 0
            || record->backtrace[record->backtrace_count - 1] != lr)) {
        record->backtrace[record->backtrace_count++] = lr;
    }

    uintptr_t fp = frame_pointer;
    while (record->backtrace_count < PANIC_BACKTRACE_MAX) {
        if ((fp & 0xFU) != 0 || fp < stack_low
            || fp > stack_high - 2U * sizeof(uintptr_t)) {
            break;
        }
        const uintptr_t* frame = (const uintptr_t*)fp;
        uintptr_t previous = frame[0];
        uintptr_t saved_lr = frame[1];
        if (text_address(saved_lr)
            && (record->backtrace_count == 0
                || record->backtrace[record->backtrace_count - 1] != saved_lr)) {
            record->backtrace[record->backtrace_count++] = saved_lr;
        }
        if (previous <= fp) break;
        fp = previous;
    }
}

static const char* fault_address_kind(uint64_t far) {
    if (far < 0x08000000ULL) return "user";
    if (far < 0x40000000ULL) return "device-or-unmapped";
    if (far >= KERNEL_MMIO_BASE) return "kernel-mmio";
    if (far >= KERNEL_IMAGE_BASE) return "kernel-image";
    if (far >= KERNEL_DIRECT_BASE) return "kernel-ram";
    return "unmapped";
}

static void emit_record(const PanicRecord* record) {
    emergency_write("\nPANIC_RECORD version=");
    emergency_u64(record->version);
    emergency_write(" sequence=");
    emergency_u64(record->sequence);
    emergency_write(" cpu=");
    emergency_u64(record->cpu_id);
    emergency_write(" reason=");
    emergency_write(record->reason);
    emergency_write("\nPANIC_SYNDROME esr=");
    emergency_hex(record->esr);
    emergency_write(" ec=");
    emergency_u64((record->esr >> 26) & 0x3FU);
    emergency_write(" far=");
    emergency_hex(record->far);
    emergency_write(" far_kind=");
    emergency_write(fault_address_kind(record->far));
    emergency_write(" x0=");
    emergency_hex(record->x[0]);
    emergency_write(" x1=");
    emergency_hex(record->x[1]);
    emergency_write("\nPANIC_CONTEXT registers=");
    emergency_u64(record->register_count);
    emergency_write(" backtrace=");
    emergency_u64(record->backtrace_count);
    emergency_write("\n");

    for (uint32_t i = 0; i < record->backtrace_count; i++) {
        emergency_write("PANIC_BT index=");
        emergency_u64(i);
        emergency_write(" text_offset=");
        emergency_hex(record->backtrace[i] - (uintptr_t)__text_start);
        emergency_write("\n");
    }
    emergency_write("PANIC_RECORD complete=1\n");
}

static void copy_reason(char destination[PANIC_REASON_MAX], const char* reason) {
    size_t i = 0;
    if (reason) {
        while (reason[i] && i + 1 < PANIC_REASON_MAX) {
            destination[i] = reason[i];
            i++;
        }
    }
    destination[i] = '\0';
}

static void initialize_record(PanicRecord* record, const char* reason) {
    __atomic_store_n(&record->complete, 0U, __ATOMIC_RELEASE);
    uint8_t* bytes = (uint8_t*)record;
    for (size_t i = 0; i < offsetof(PanicRecord, complete); i++) bytes[i] = 0;
    record->magic = PANIC_RECORD_MAGIC;
    record->version = PANIC_RECORD_VERSION;
    record->size = sizeof(*record);
    record->cpu_id = panic_cpu_id();
    record->sequence = ++g_panic_sequences[record->cpu_id];
    copy_reason(record->reason, reason);
}

static void halt_with_record(PanicRecord* record)
    __attribute__((noreturn, no_stack_protector));

static void halt_with_record(PanicRecord* record) {
    __asm__ volatile("msr daifset, #0xf" ::: "memory");
    __atomic_store_n(&record->complete, 1U, __ATOMIC_RELEASE);
    emit_record(record);
    while (1) __asm__ volatile("wfe");
}

const PanicRecord* panic_record_get(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS
        || __atomic_load_n(&g_panic_records[cpu_id].complete, __ATOMIC_ACQUIRE) == 0) {
        return NULL;
    }
    return &g_panic_records[cpu_id];
}

[[noreturn]] __attribute__((no_stack_protector)) void panic_from_trap(
    const char* reason, const TrapFrame* frame, uint64_t esr, uint64_t far) {
    uint32_t cpu_id = panic_cpu_id();
    PanicRecord* record = &g_panic_records[cpu_id];
    initialize_record(record, reason);
    record->esr = esr;
    record->far = far;
    record->kernel_sp = (uintptr_t)frame + sizeof(*frame);
    for (size_t i = 0; i < 30; i++) record->x[i] = frame->x[i];
    record->lr = frame->lr;
    record->sp_el0 = frame->sp_el0;
    record->elr_el1 = frame->elr_el1;
    record->spsr_el1 = frame->spsr_el1;
    record->register_count = 31;
    capture_backtrace(record, frame->elr_el1, frame->lr, frame->x[29]);
    halt_with_record(record);
}

[[noreturn]] __attribute__((no_stack_protector)) void panic_now(const char* reason) {
    uintptr_t sp;
    uintptr_t fp;
    uintptr_t lr;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    __asm__ volatile("mov %0, x29" : "=r"(fp));
    __asm__ volatile("mov %0, x30" : "=r"(lr));

    uint32_t cpu_id = panic_cpu_id();
    PanicRecord* record = &g_panic_records[cpu_id];
    initialize_record(record, reason);
    record->kernel_sp = sp;
    record->x[29] = fp;
    record->lr = lr;
    record->elr_el1 = lr;
    record->register_count = 3;
    capture_backtrace(record, lr, lr, fp);
    halt_with_record(record);
}

[[noreturn]] __attribute__((no_stack_protector)) void panic_assert(
    const char* expression, const char* file, uint32_t line, const char* message) {
    (void)expression;
    (void)file;
    (void)line;
    panic_now(message ? message : "assertion-failed");
}
