#include "kernel_address.h"
#include "kernel_platform.h"
#include "panic.h"
#include "arch_cpu.h"
#include "arch_trap.h"
#include "cpulocal.h"
#include "mmu.h"
#include <stddef.h>
#include <stdint.h>

#define THREAD_KERNEL_STACK_SIZE 16384U

extern char __text_start[];
extern char __text_end[];
extern char __cpu_stacks_start[];

static PanicRecord g_panic_records[MAX_CPUS];
static uint64_t g_panic_sequences[MAX_CPUS];

static void emergency_putc(char c) {
    kernel_console_emergency_putc(c);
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

static void emit_kv_str(const char* key, const char* value) {
    emergency_write(key);
    emergency_write(value);
}

static void emit_kv_u64(const char* key, uint64_t value) {
    emergency_write(key);
    emergency_u64(value);
}

static void emit_kv_hex(const char* key, uint64_t value) {
    emergency_write(key);
    emergency_hex(value);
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

static void emit_panic_header(const PanicRecord* record) {
    emit_kv_u64("\nPANIC_RECORD version=", record->version);
    emit_kv_u64(" sequence=", record->sequence);
    emit_kv_u64(" cpu=", record->cpu_id);
    emit_kv_str(" reason=", record->reason);
}

static void emit_panic_syndrome(const PanicRecord* record) {
    emit_kv_hex("\nPANIC_SYNDROME syndrome=", record->fault_syndrome);
    emit_kv_u64(" class=", arch_trap_syndrome_class(record->fault_syndrome));
    emit_kv_hex(" addr=", record->fault_address);
    emit_kv_str(" addr_kind=", arch_fault_address_kind((uintptr_t)record->fault_address));
    emit_kv_hex(" arg0=", record->regs[0]);
    emit_kv_hex(" arg1=", record->regs[1]);
}

static void emit_panic_context(const PanicRecord* record) {
    emit_kv_u64("\nPANIC_CONTEXT registers=", record->register_count);
    emit_kv_u64(" backtrace=", record->backtrace_count);
    emergency_write("\n");
}

static void emit_panic_backtrace(const PanicRecord* record) {
    for (uint32_t i = 0; i < record->backtrace_count; i++) {
        emit_kv_u64("PANIC_BT index=", i);
        emit_kv_hex(" text_offset=", record->backtrace[i] - (uintptr_t)__text_start);
        emergency_write("\n");
    }
    emergency_write("PANIC_RECORD complete=1\n");
}

static void emit_record(const PanicRecord* record) {
    emit_panic_header(record);
    emit_panic_syndrome(record);
    emit_panic_context(record);
    emit_panic_backtrace(record);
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
    arch_irq_disable_all();
    __atomic_store_n(&record->complete, 1U, __ATOMIC_RELEASE);
    emit_record(record);
    while (1) arch_cpu_wait_event();
}

const PanicRecord* panic_record_get(uint32_t cpu_id) {
    if (cpu_id >= MAX_CPUS
        || __atomic_load_n(&g_panic_records[cpu_id].complete, __ATOMIC_ACQUIRE) == 0) {
        return NULL;
    }
    return &g_panic_records[cpu_id];
}

[[noreturn]] __attribute__((no_stack_protector)) void panic_from_trap(
    const char* reason, const TrapFrame* frame, uint64_t syndrome,
    uintptr_t fault_address) {
    uint32_t cpu_id = panic_cpu_id();
    PanicRecord* record = &g_panic_records[cpu_id];
    initialize_record(record, reason);
    record->fault_syndrome = syndrome;
    record->fault_address = fault_address;
    arch_panic_capture_trap(record, frame);
    uintptr_t pc = 0;
    uintptr_t lr = 0;
    uintptr_t fp = 0;
    arch_trap_frame_unwind_info(frame, &pc, &lr, &fp);
    capture_backtrace(record, pc, lr, fp);
    halt_with_record(record);
}

[[noreturn]] __attribute__((no_stack_protector)) void panic_now(const char* reason) {
    uintptr_t sp = 0;
    uintptr_t fp = 0;
    uintptr_t lr = 0;
    arch_capture_call_context(&sp, &fp, &lr);

    uint32_t cpu_id = panic_cpu_id();
    PanicRecord* record = &g_panic_records[cpu_id];
    initialize_record(record, reason);
    arch_panic_capture_current(record, sp, fp, lr);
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
