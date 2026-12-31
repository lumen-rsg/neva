#include "arch_trap.h"
#include "kernel_address.h"
#include "neva_abi.h"
#include "signal.h"

#define ARM64_EC_SHIFT 26U
#define ARM64_EC_MASK 0x3FU
#define ARM64_EC_SVC 0x15U
#define ARM64_EC_IABT_EL0 0x20U
#define ARM64_EC_DABT_EL0 0x24U
#define ARM64_EC_DABT_EL1 0x25U
#define ARM64_SPSR_EL_MASK 0xFULL
#define ARM64_SPSR_EL0T 0ULL
#define ARM64_SPSR_EL1T 4ULL
#define ARM64_SPSR_EL1H 5ULL
#define ARM64_SPSR_EL0T_IRQ_UNMASKED 0x340ULL
#define ARM64_SPSR_EL1H_IRQ_UNMASKED 0x345ULL
#define ARM64_ESR_DFSC_MASK 0x3FU
#define ARM64_ESR_WNR_BIT (1ULL << 6)
#define ARM64_ESR_CM_BIT (1ULL << 8)
#define ARM64_INSN_SIZE_BYTES 4U

uint32_t arch_trap_syndrome_class(uint64_t syndrome) {
    return (uint32_t)((syndrome >> ARM64_EC_SHIFT) & ARM64_EC_MASK);
}

int arch_trap_is_syscall(uint64_t syndrome) {
    return arch_trap_syndrome_class(syndrome) == ARM64_EC_SVC;
}

int arch_trap_is_kernel_data_abort(uint64_t syndrome) {
    return arch_trap_syndrome_class(syndrome) == ARM64_EC_DABT_EL1;
}

int arch_trap_frame_is_user(const TrapFrame* frame) {
    return frame && (frame->spsr_el1 & ARM64_SPSR_EL_MASK) == ARM64_SPSR_EL0T;
}

int arch_trap_frame_is_kernel(const TrapFrame* frame) {
    if (!frame) return 0;
    uint64_t el = frame->spsr_el1 & ARM64_SPSR_EL_MASK;
    return el == ARM64_SPSR_EL1T || el == ARM64_SPSR_EL1H;
}

const char* arch_fault_address_kind(uintptr_t fault_address) {
    if (fault_address < USER_STACK_TOP) return "user";
    if (fault_address >= KERNEL_MMIO_BASE) return "kernel-mmio";
    if (fault_address >= KERNEL_IMAGE_BASE) return "kernel-image";
    if (fault_address >= KERNEL_DIRECT_BASE) return "kernel-ram";
    return "unmapped";
}

int arch_trap_fault_signal(uint64_t syndrome) {
    uint32_t exception_class = arch_trap_syndrome_class(syndrome);
    if (exception_class == 0x00U || exception_class == 0x18U) return SIGILL;
    if (exception_class == 0x22U || exception_class == 0x26U) return SIGBUS;
    if (exception_class == ARM64_EC_IABT_EL0 || exception_class == ARM64_EC_DABT_EL0) {
        uint32_t status = (uint32_t)syndrome & ARM64_ESR_DFSC_MASK;
        if (status == 0x21U || status == 0x10U || status == 0x18U
            || (status >= 0x14U && status <= 0x17U)
            || (status >= 0x1cU && status <= 0x1fU)) {
            return SIGBUS;
        }
    }
    return SIGSEGV;
}

void arch_trap_classify_user_fault(uint64_t syndrome, ArchUserFaultInfo* out) {
    if (!out) return;
    uint32_t ec = arch_trap_syndrome_class(syndrome);
    uint32_t fault_status = (uint32_t)(syndrome & ARM64_ESR_DFSC_MASK);
    int translation_access_or_permission =
        (fault_status >= 0x04U && fault_status <= 0x0FU);
    if ((ec != ARM64_EC_IABT_EL0 && ec != ARM64_EC_DABT_EL0)
        || !translation_access_or_permission) {
        *out = (ArchUserFaultInfo){ 0 };
        return;
    }
    *out = (ArchUserFaultInfo){
        .is_memory_fault = 1,
        .is_data_abort = (ec == ARM64_EC_DABT_EL0),
        // ARMv8 sets WnR=1 alongside CM=1 for cache maintenance instructions
        // (e.g. DC CVAU / IC IVAU). Treat CM=1 aborts as read faults so
        // demand-paging read/exec JIT slabs succeeds without write permission.
        .is_write = (ec == ARM64_EC_DABT_EL0)
            && ((syndrome & ARM64_ESR_WNR_BIT) != 0)
            && ((syndrome & ARM64_ESR_CM_BIT) == 0),
        .is_execute = (ec == ARM64_EC_IABT_EL0),
    };
}

uintptr_t arch_trap_frame_pc(const TrapFrame* frame) {
    return frame ? (uintptr_t)frame->elr_el1 : 0;
}

void arch_trap_frame_set_pc(TrapFrame* frame, uintptr_t pc) {
    if (frame) frame->elr_el1 = pc;
}

void arch_trap_frame_advance_pc(TrapFrame* frame) {
    if (frame && frame->elr_el1 <= UINT64_MAX - ARM64_INSN_SIZE_BYTES) {
        frame->elr_el1 += ARM64_INSN_SIZE_BYTES;
    }
}

uintptr_t arch_trap_frame_user_sp(const TrapFrame* frame) {
    return frame ? (uintptr_t)frame->sp_el0 : 0;
}

void arch_trap_frame_unwind_info(const TrapFrame* frame, uintptr_t* pc,
                                 uintptr_t* lr, uintptr_t* fp) {
    if (!frame) return;
    if (pc) *pc = (uintptr_t)frame->elr_el1;
    if (lr) *lr = (uintptr_t)frame->lr;
    if (fp) *fp = (uintptr_t)frame->x[29];
}

static void zero_trap_frame(TrapFrame* frame) {
    uint64_t* words = (uint64_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame) / sizeof(uint64_t); i++) {
        words[i] = 0ULL;
    }
}

void arch_trap_frame_init_user(TrapFrame* frame, uintptr_t entry,
                               uintptr_t user_sp, uintptr_t lr,
                               uint64_t arg0, uint64_t arg1, uint64_t arg2) {
    if (!frame) return;
    zero_trap_frame(frame);
    frame->elr_el1 = entry;
    frame->sp_el0 = user_sp;
    frame->spsr_el1 = ARM64_SPSR_EL0T_IRQ_UNMASKED;
    frame->lr = lr;
    frame->x[0] = arg0;
    frame->x[1] = arg1;
    frame->x[2] = arg2;
}

void arch_trap_frame_init_signal(TrapFrame* frame, uintptr_t handler,
                                 int sig, uintptr_t trampoline,
                                 uintptr_t user_sp) {
    if (!frame) return;
    zero_trap_frame(frame);
    frame->elr_el1 = handler;
    frame->x[0] = (uint64_t)sig;
    frame->lr = trampoline;
    frame->sp_el0 = user_sp;
    frame->spsr_el1 = ARM64_SPSR_EL0T_IRQ_UNMASKED;
}

void arch_trap_frame_init_kernel(TrapFrame* frame, uintptr_t entry,
                                 uint64_t arg0) {
    if (!frame) return;
    frame->elr_el1 = entry;
    frame->spsr_el1 = ARM64_SPSR_EL1H_IRQ_UNMASKED;
    frame->x[0] = arg0;
}

const uint8_t* arch_user_exit_trampoline(size_t* out_size) {
    // mov x8, #4; svc #0 (SYS_EXIT)
    static const uint8_t trampoline[] = {
        0x48, 0x00, 0x80, 0xd2,
        0x01, 0x00, 0x00, 0xd4,
    };
    if (out_size) *out_size = sizeof(trampoline);
    return trampoline;
}

const uint8_t* arch_user_signal_trampoline(size_t* out_size) {
    // mov x8, #15; svc #0 (SYS_SIGRETURN)
    static const uint8_t trampoline[] = {
        0xE8, 0x01, 0x80, 0xD2,
        0x01, 0x00, 0x00, 0xD4,
    };
    if (out_size) *out_size = sizeof(trampoline);
    return trampoline;
}

void arch_panic_capture_trap(PanicRecord* record, const TrapFrame* frame) {
    if (!record || !frame) return;
    record->kernel_sp = (uintptr_t)frame + sizeof(*frame);
    for (size_t i = 0; i < 30; i++) record->regs[i] = frame->x[i];
    record->return_address = frame->lr;
    record->user_sp = frame->sp_el0;
    record->fault_pc = frame->elr_el1;
    record->cpu_status = frame->spsr_el1;
    record->register_count = 31;
}

void arch_panic_capture_current(PanicRecord* record, uintptr_t sp,
                                uintptr_t fp, uintptr_t lr) {
    if (!record) return;
    record->kernel_sp = sp;
    record->regs[29] = fp;
    record->return_address = lr;
    record->fault_pc = lr;
    record->register_count = 3;
}

int arch_trap_supports_irq_unmasked_syscall(void) {
    return 1;
}
