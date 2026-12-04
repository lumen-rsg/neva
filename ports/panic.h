#pragma once

#include "thread.h"
#include <stddef.h>
#include <stdint.h>

#define PANIC_RECORD_MAGIC     0x4E45564150414E49ULL
#define PANIC_RECORD_VERSION   1U
#define PANIC_REASON_MAX       32U
#define PANIC_BACKTRACE_MAX    16U

typedef struct {
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    uint64_t sequence;
    uint32_t cpu_id;
    uint32_t register_count;
    char reason[PANIC_REASON_MAX];
    uint64_t fault_syndrome;
    uint64_t fault_address;
    uint64_t kernel_sp;
    uint64_t regs[30];
    uint64_t return_address;
    uint64_t user_sp;
    uint64_t fault_pc;
    uint64_t cpu_status;
    uint64_t backtrace[PANIC_BACKTRACE_MAX];
    uint32_t backtrace_count;
    uint32_t complete;
} PanicRecord;

// Records are retained independently for every logical CPU. A complete record
// remains available to a debugger or crash-dump transport after the CPU halts.
const PanicRecord* panic_record_get(uint32_t cpu_id);

[[noreturn]] void panic_from_trap(const char* reason, const TrapFrame* frame,
                                  uint64_t syndrome, uintptr_t fault_address);
[[noreturn]] void panic_now(const char* reason);
[[noreturn]] void panic_assert(const char* expression, const char* file,
                               uint32_t line, const char* message);
