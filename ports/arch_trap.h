#pragma once

#include "thread.h"
#include "panic.h"
#include <stddef.h>
#include <stdint.h>

typedef struct ArchUserFaultInfo {
    int is_memory_fault;
    int is_data_abort;
    int is_write;
    int is_execute;
} ArchUserFaultInfo;

int arch_trap_is_syscall(uint64_t syndrome);
int arch_trap_supports_irq_unmasked_syscall(void);
int arch_trap_is_kernel_data_abort(uint64_t syndrome);
int arch_trap_frame_is_user(const TrapFrame* frame);
int arch_trap_frame_is_kernel(const TrapFrame* frame);
int arch_trap_fault_signal(uint64_t syndrome);
uint32_t arch_trap_syndrome_class(uint64_t syndrome);
const char* arch_fault_address_kind(uintptr_t fault_address);
void arch_trap_classify_user_fault(uint64_t syndrome, ArchUserFaultInfo* out);

uintptr_t arch_trap_frame_pc(const TrapFrame* frame);
void arch_trap_frame_set_pc(TrapFrame* frame, uintptr_t pc);
void arch_trap_frame_advance_pc(TrapFrame* frame);
uintptr_t arch_trap_frame_user_sp(const TrapFrame* frame);
void arch_trap_frame_unwind_info(const TrapFrame* frame, uintptr_t* pc,
                                 uintptr_t* lr, uintptr_t* fp);

void arch_trap_frame_init_user(TrapFrame* frame, uintptr_t entry,
                               uintptr_t user_sp, uintptr_t lr,
                               uint64_t arg0, uint64_t arg1, uint64_t arg2);
void arch_trap_frame_init_signal(TrapFrame* frame, uintptr_t handler,
                                 int sig, uintptr_t trampoline,
                                 uintptr_t user_sp);
void arch_trap_frame_init_kernel(TrapFrame* frame, uintptr_t entry,
                                 uint64_t arg0);

const uint8_t* arch_user_exit_trampoline(size_t* out_size);
const uint8_t* arch_user_signal_trampoline(size_t* out_size);

void arch_panic_capture_trap(PanicRecord* record, const TrapFrame* frame);
void arch_panic_capture_current(PanicRecord* record, uintptr_t sp,
                                uintptr_t fp, uintptr_t lr);
