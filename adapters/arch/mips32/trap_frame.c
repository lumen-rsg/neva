#include "arch_trap.h"
#include "kernel_address.h"
#include "mmu.h"
#include "neva_abi.h"
#include "signal.h"
#include "signal_runtime.h"
#include "thread.h"
#include "user_access.h"

#define MIPS32_EXC_INT   0U
#define MIPS32_EXC_TLBM  1U
#define MIPS32_EXC_TLBL  2U
#define MIPS32_EXC_TLBS  3U
#define MIPS32_EXC_ADEL  4U
#define MIPS32_EXC_ADES  5U
#define MIPS32_EXC_IBE   6U
#define MIPS32_EXC_DBE   7U
#define MIPS32_EXC_SYS   8U
#define MIPS32_EXC_RI    10U
#define MIPS32_EXC_CPU   11U
#define MIPS32_EXC_OV    12U
#define MIPS32_EXC_TR    13U

#define MIPS32_CAUSE_EXC_SHIFT 2U
#define MIPS32_CAUSE_EXC_MASK  0x1FU
#define MIPS32_STATUS_KSU_MASK 0x18U
#define MIPS32_STATUS_KSU_USER 0x10U
#define MIPS32_STATUS_CU1      (1U << 29)
#define MIPS32_STATUS_EL0_IRQ  0x00008411U // IM7 | IM2 | KSU=2 | IE=1 (CU1=0)
#define MIPS32_STATUS_EL1_IRQ  0x00008401U // IM7 | IM2 | KSU=0 | IE=1 (CU1=0)
#define MIPS32_INSN_SIZE_BYTES 4U

_Static_assert((MIPS32_STATUS_EL0_IRQ & MIPS32_STATUS_CU1) == 0U
               && (MIPS32_STATUS_EL1_IRQ & MIPS32_STATUS_CU1) == 0U,
               "CP1 must remain disabled until FPU context save is implemented");

extern uint64_t handle_sync_trap(TrapFrame* frame);
extern uint64_t handle_irq(TrapFrame* frame);
[[noreturn]] extern void restore_context_and_eret(uint64_t sp);
extern int mips32_try_fast_tlb_refill(uintptr_t badvaddr, int is_write,
                                       int is_exec);
extern void mips32_evict_if_nx_exec_pc(AddressSpace* as, uintptr_t pc);
extern void mips32_set_saved_trap(int active, uint32_t cause,
                                  uintptr_t badvaddr);
extern void mips32_dcache_wbinv_all(void);

uint32_t g_mips32_kernel_sp_top = 0;

static int g_in_trap = 0;
static uint32_t g_trap_cause = 0;
static uintptr_t g_trap_badvaddr = 0;
static uintptr_t g_trap_epc = 0;

uint32_t arch_trap_syndrome_class(uint64_t syndrome) {
    return (uint32_t)((syndrome >> MIPS32_CAUSE_EXC_SHIFT)
                      & MIPS32_CAUSE_EXC_MASK);
}

int arch_trap_is_syscall(uint64_t syndrome) {
    return arch_trap_syndrome_class(syndrome) == MIPS32_EXC_SYS;
}

int arch_trap_supports_irq_unmasked_syscall(void) {
    return 0;
}

int arch_trap_is_kernel_data_abort(uint64_t syndrome) {
    uint32_t exc = arch_trap_syndrome_class(syndrome);
    return exc == MIPS32_EXC_TLBM || exc == MIPS32_EXC_TLBL
        || exc == MIPS32_EXC_TLBS || exc == MIPS32_EXC_ADEL
        || exc == MIPS32_EXC_ADES || exc == MIPS32_EXC_DBE;
}

int arch_trap_frame_is_user(const TrapFrame* frame) {
    return frame && (frame->cp0_status & MIPS32_STATUS_KSU_MASK)
        == MIPS32_STATUS_KSU_USER;
}

int arch_trap_frame_is_kernel(const TrapFrame* frame) {
    return frame && (frame->cp0_status & MIPS32_STATUS_KSU_MASK) == 0U;
}

const char* arch_fault_address_kind(uintptr_t fault_address) {
    if (fault_address < USER_STACK_TOP) return "user";
    if (fault_address >= KERNEL_MMIO_BASE) return "kernel-mmio";
    if (fault_address >= KERNEL_IMAGE_BASE) return "kernel-ram";
    return "unmapped";
}

int arch_trap_fault_signal(uint64_t syndrome) {
    uint32_t exc = arch_trap_syndrome_class(syndrome);
    if (exc == MIPS32_EXC_RI || exc == MIPS32_EXC_CPU) return SIGILL;
    if (exc == MIPS32_EXC_ADEL || exc == MIPS32_EXC_ADES
        || exc == MIPS32_EXC_IBE || exc == MIPS32_EXC_DBE) {
        return SIGBUS;
    }
    if (exc == MIPS32_EXC_OV || exc == MIPS32_EXC_TR) return SIGILL;
    return SIGSEGV;
}

void arch_trap_classify_user_fault(uint64_t syndrome, ArchUserFaultInfo* out) {
    if (!out) return;
    uint32_t exc = arch_trap_syndrome_class(syndrome);
    if (exc == MIPS32_EXC_TLBL) {
        uintptr_t exec_pc = ((syndrome & 0x80000000ULL) != 0ULL)
            ? (g_trap_epc + 4U) : g_trap_epc;
        int is_exec = (g_trap_badvaddr & ~3U) == (exec_pc & ~3U);
        *out = (ArchUserFaultInfo){
            .is_memory_fault = 1,
            .is_data_abort = !is_exec,
            .is_write = 0,
            .is_execute = is_exec,
        };
        return;
    }
    if (exc == MIPS32_EXC_TLBS || exc == MIPS32_EXC_TLBM) {
        *out = (ArchUserFaultInfo){
            .is_memory_fault = 1,
            .is_data_abort = 1,
            .is_write = 1,
            .is_execute = 0,
        };
        return;
    }
    *out = (ArchUserFaultInfo){ 0 };
}

uintptr_t arch_trap_frame_pc(const TrapFrame* frame) {
    return frame ? (uintptr_t)frame->cp0_epc : 0;
}

void arch_trap_frame_set_pc(TrapFrame* frame, uintptr_t pc) {
    if (frame) frame->cp0_epc = (uint32_t)pc;
}

void arch_trap_frame_advance_pc(TrapFrame* frame) {
    if (frame) frame->cp0_epc += MIPS32_INSN_SIZE_BYTES;
}

uintptr_t arch_trap_frame_user_sp(const TrapFrame* frame) {
    return frame ? (uintptr_t)frame->regs[29] : 0;
}

void arch_trap_frame_unwind_info(const TrapFrame* frame, uintptr_t* pc,
                                 uintptr_t* lr, uintptr_t* fp) {
    if (!frame) return;
    if (pc) *pc = (uintptr_t)frame->cp0_epc;
    if (lr) *lr = (uintptr_t)frame->regs[31];
    if (fp) *fp = (uintptr_t)frame->regs[30];
}

static void zero_trap_frame(TrapFrame* frame) {
    uint32_t* words = (uint32_t*)frame;
    for (size_t i = 0; i < sizeof(TrapFrame) / sizeof(uint32_t); i++) {
        words[i] = 0U;
    }
}

void arch_trap_frame_init_user(TrapFrame* frame, uintptr_t entry,
                               uintptr_t user_sp, uintptr_t lr,
                               uint64_t arg0, uint64_t arg1, uint64_t arg2) {
    if (!frame) return;
    zero_trap_frame(frame);
    frame->cp0_epc = (uint32_t)entry;
    frame->regs[29] = (uint32_t)user_sp;
    frame->regs[31] = (uint32_t)lr;
    frame->cp0_status = MIPS32_STATUS_EL0_IRQ;
    frame->regs[4] = (uint32_t)arg0;
    frame->regs[5] = (uint32_t)arg1;
    frame->regs[6] = (uint32_t)arg2;
    frame->x[0] = arg0;
    frame->x[1] = arg1;
    frame->x[2] = arg2;
}

void arch_trap_frame_init_signal(TrapFrame* frame, uintptr_t handler,
                                 int sig, uintptr_t trampoline,
                                 uintptr_t user_sp) {
    if (!frame) return;
    zero_trap_frame(frame);
    frame->cp0_epc = (uint32_t)handler;
    frame->regs[4] = (uint32_t)sig;
    frame->x[0] = (uint64_t)sig;
    frame->regs[31] = (uint32_t)trampoline;
    frame->regs[29] = (uint32_t)user_sp;
    frame->cp0_status = MIPS32_STATUS_EL0_IRQ;
}

void arch_trap_frame_init_kernel(TrapFrame* frame, uintptr_t entry,
                                 uint64_t arg0) {
    if (!frame) return;
    zero_trap_frame(frame);
    frame->cp0_epc = (uint32_t)entry;
    frame->cp0_status = MIPS32_STATUS_EL1_IRQ;
    frame->regs[4] = (uint32_t)arg0;
    frame->x[0] = arg0;
    frame->regs[29] = (uint32_t)((uintptr_t)frame + sizeof(TrapFrame));
}

const uint8_t* arch_user_exit_trampoline(size_t* out_size) {
    // addiu $v0,$zero,4; move $a0,$zero; move $a1,$zero; syscall; b .; nop
    static const uint8_t trampoline[] = {
        0x04, 0x00, 0x02, 0x24,
        0x21, 0x20, 0x00, 0x00,
        0x21, 0x28, 0x00, 0x00,
        0x0c, 0x00, 0x00, 0x00,
        0xff, 0xff, 0x00, 0x10,
        0x00, 0x00, 0x00, 0x00,
    };
    if (out_size) *out_size = sizeof(trampoline);
    return trampoline;
}

const uint8_t* arch_user_signal_trampoline(size_t* out_size) {
    // addiu $v0,$zero,15; move $a0,$zero; move $a1,$zero; syscall; b .; nop
    static const uint8_t trampoline[] = {
        0x0f, 0x00, 0x02, 0x24,
        0x21, 0x20, 0x00, 0x00,
        0x21, 0x28, 0x00, 0x00,
        0x0c, 0x00, 0x00, 0x00,
        0xff, 0xff, 0x00, 0x10,
        0x00, 0x00, 0x00, 0x00,
    };
    if (out_size) *out_size = sizeof(trampoline);
    return trampoline;
}

void arch_panic_capture_trap(PanicRecord* record, const TrapFrame* frame) {
    if (!record || !frame) return;
    record->kernel_sp = (uintptr_t)frame + sizeof(*frame);
    for (size_t i = 0; i < 30; i++) record->regs[i] = frame->regs[i];
    record->return_address = frame->regs[31];
    record->user_sp = frame->regs[29];
    record->fault_pc = frame->cp0_epc;
    record->cpu_status = frame->cp0_status;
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

static void mips32_queue_sync_signal(NevaThread* thread, int sig) {
    if (!thread || sig <= 0 || sig >= NSIG) return;
    uint64_t bit = 1ULL << (unsigned int)sig;
    uint64_t flags = scheduler_signal_state_lock();
    thread->signals.pending |= bit;
    thread->signals.synchronous |= bit;
    scheduler_signal_state_unlock(flags);
}

// Compute the architectural continuation PC when a user SYSCALL traps inside a
// branch delay slot (Cause.BD == 1, where CP0 EPC points to the branch itself
// and EPC + 4 is the SYSCALL). Returns 0 with *out_epc set on a recognized
// branch that does not loop onto EPC or EPC + 4, or -1 to deliver SIGILL.
static int mips32_compute_bd_return_epc(TrapFrame* frame, NevaThread* current,
                                        uint32_t* out_epc) {
    if (!frame || !current || !current->address_space || !out_epc) return -1;
    uint32_t epc = frame->cp0_epc;
    uint32_t delay_pc = epc + MIPS32_INSN_SIZE_BYTES;
    uint32_t fallthrough_pc = epc + 2U * MIPS32_INSN_SIZE_BYTES;
    uint32_t insn = 0U;
    if (copy_from_user(current->address_space, &insn, (uintptr_t)epc,
                       sizeof(insn)) < 0) {
        return -1;
    }

    uint32_t op = (insn >> 26) & 0x3FU;
    uint32_t rs = (insn >> 21) & 0x1FU;
    uint32_t rt = (insn >> 16) & 0x1FU;
    uint32_t rd = (insn >> 11) & 0x1FU;
    uint32_t funct = insn & 0x3FU;
    uint32_t rs_val = (rs == 0U) ? 0U : frame->regs[rs];
    uint32_t rt_val = (rt == 0U) ? 0U : frame->regs[rt];
    uint32_t branch_target = delay_pc
        + ((uint32_t)(int32_t)(int16_t)(insn & 0xFFFFU) << 2);
    uint32_t jump_target = (delay_pc & 0xF0000000U)
        | ((insn & 0x03FFFFFFU) << 2);

    uint32_t next_epc = fallthrough_pc;
    uint32_t link_reg = 0U;
    switch (op) {
        case 0x00U: // SPECIAL: JR / JALR
            if (funct == 0x08U) {
                next_epc = rs_val;
            } else if (funct == 0x09U) {
                link_reg = rd;
                next_epc = rs_val;
            } else {
                return -1;
            }
            break;
        case 0x01U: // REGIMM: BLTZ/BGEZ/BLTZL/BGEZL/BLTZAL/BGEZAL/BLTZALL/BGEZALL
            switch (rt) {
                case 0x00U: // BLTZ
                case 0x02U: // BLTZL
                    next_epc = ((int32_t)rs_val < 0) ? branch_target : fallthrough_pc;
                    break;
                case 0x01U: // BGEZ
                case 0x03U: // BGEZL
                    next_epc = ((int32_t)rs_val >= 0) ? branch_target : fallthrough_pc;
                    break;
                case 0x10U: // BLTZAL
                case 0x12U: // BLTZALL
                    link_reg = 31U;
                    next_epc = ((int32_t)rs_val < 0) ? branch_target : fallthrough_pc;
                    break;
                case 0x11U: // BGEZAL
                case 0x13U: // BGEZALL
                    link_reg = 31U;
                    next_epc = ((int32_t)rs_val >= 0) ? branch_target : fallthrough_pc;
                    break;
                default:
                    return -1;
            }
            break;
        case 0x02U: // J
            next_epc = jump_target;
            break;
        case 0x03U: // JAL
            link_reg = 31U;
            next_epc = jump_target;
            break;
        case 0x04U: // BEQ
        case 0x14U: // BEQL
            next_epc = (rs_val == rt_val) ? branch_target : fallthrough_pc;
            break;
        case 0x05U: // BNE
        case 0x15U: // BNEL
            next_epc = (rs_val != rt_val) ? branch_target : fallthrough_pc;
            break;
        case 0x06U: // BLEZ
        case 0x16U: // BLEZL
            next_epc = ((int32_t)rs_val <= 0) ? branch_target : fallthrough_pc;
            break;
        case 0x07U: // BGTZ
        case 0x17U: // BGTZL
            next_epc = ((int32_t)rs_val > 0) ? branch_target : fallthrough_pc;
            break;
        default:
            return -1;
    }

    // Refuse self-looping targets (b .; syscall) or targets landing back on
    // the delay-slot SYSCALL itself; caller will deliver synchronous SIGILL.
    if (next_epc == epc || next_epc == delay_pc) {
        return -1;
    }
    if (link_reg != 0U) {
        frame->regs[link_reg] = fallthrough_pc;
    }
    *out_epc = next_epc;
    return 0;
}

uint32_t mips32_handle_exception(TrapFrame* frame) {
    int prev_in_trap = g_in_trap;
    uint32_t prev_cause = g_trap_cause;
    uintptr_t prev_badvaddr = g_trap_badvaddr;
    uintptr_t prev_epc = g_trap_epc;

    g_in_trap = 1;
    g_trap_cause = frame->cp0_cause;
    g_trap_badvaddr = (uintptr_t)frame->cp0_badvaddr;
    g_trap_epc = (uintptr_t)frame->cp0_epc;
    mips32_set_saved_trap(1, g_trap_cause, g_trap_badvaddr);

    uint32_t exc = arch_trap_syndrome_class(frame->cp0_cause);
    uint64_t next_sp = (uint64_t)(uintptr_t)frame;

    if (exc == MIPS32_EXC_INT) {
        next_sp = handle_irq(frame);
        goto out;
    }

    if ((exc == MIPS32_EXC_TLBL || exc == MIPS32_EXC_TLBS
         || exc == MIPS32_EXC_TLBM)
        && frame->cp0_badvaddr < MMU_KERNEL_VA_BASE) {
        uintptr_t exec_pc = ((frame->cp0_cause & 0x80000000U) != 0U)
            ? ((uintptr_t)frame->cp0_epc + 4U)
            : (uintptr_t)frame->cp0_epc;
        int is_exec = (exc == MIPS32_EXC_TLBL)
            && ((frame->cp0_badvaddr & ~3U) == (exec_pc & ~3U));
        int is_write = (exc == MIPS32_EXC_TLBS || exc == MIPS32_EXC_TLBM);
        if (mips32_try_fast_tlb_refill((uintptr_t)frame->cp0_badvaddr,
                                       is_write, is_exec)) {
            goto out;
        }
    }

    if (exc == MIPS32_EXC_SYS) {
        if ((frame->cp0_cause & 0x80000000U) != 0U) {
            // SYSCALL in a branch delay slot is unsupported: CP0 EPC points to
            // the preceding branch and EPC + 4 is the SYSCALL itself. Never
            // return onto EPC + 4; advance to the branch continuation PC or
            // deliver synchronous SIGILL if the branch cannot be safely advanced.
            NevaThread* current = scheduler_current_thread();
            uint32_t next_epc = 0U;
            if (arch_trap_frame_is_user(frame)
                && mips32_compute_bd_return_epc(frame, current, &next_epc) == 0) {
                frame->cp0_epc = next_epc;
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
                frame->syscall_ret_buf = 0U;
                frame->syscall_ret_cnt = 1U;
            } else if (arch_trap_frame_is_user(frame) && current) {
                frame->cp0_epc += 2U * MIPS32_INSN_SIZE_BYTES;
                frame->syscall_ret_buf = 0U;
                frame->syscall_ret_cnt = 0U;
                mips32_queue_sync_signal(current, SIGILL);
            } else {
                frame->cp0_epc += 2U * MIPS32_INSN_SIZE_BYTES;
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
                frame->syscall_ret_buf = 0U;
                frame->syscall_ret_cnt = 1U;
            }
            goto out;
        }
        frame->cp0_epc += MIPS32_INSN_SIZE_BYTES;
        frame->syscall_ret_buf = frame->regs[4];
        frame->syscall_ret_cnt = (frame->regs[5] <= 13U) ? frame->regs[5] : 13U;
        if (arch_trap_frame_is_user(frame) && frame->syscall_ret_cnt >= 3U) {
            NevaThread* current = scheduler_current_thread();
            if (frame->syscall_ret_buf == 0U || !current
                || !current->address_space
                || !user_range_accessible(
                    current->address_space, (uintptr_t)frame->syscall_ret_buf,
                    frame->syscall_ret_cnt * sizeof(uint64_t), 1)) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
                frame->syscall_ret_buf = 0U;
                frame->syscall_ret_cnt = 1U;
                goto out;
            }
        }
        if (frame->syscall_ret_buf != 0 && arch_trap_frame_is_user(frame)) {
            NevaThread* current = scheduler_current_thread();
            if (!current || !current->address_space
                || copy_from_user(current->address_space, frame->x,
                                  (uintptr_t)frame->syscall_ret_buf,
                                  8U * sizeof(uint64_t)) < 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
                frame->syscall_ret_buf = 0U;
                frame->syscall_ret_cnt = 1U;
                goto out;
            }
            for (size_t i = 9; i < 13; i++) frame->x[i] = 0;
        } else {
            for (size_t i = 0; i < 13; i++) frame->x[i] = 0;
        }
        frame->x[8] = frame->regs[2];
    }

    next_sp = handle_sync_trap(frame);

out:
    g_in_trap = prev_in_trap;
    g_trap_cause = prev_cause;
    g_trap_badvaddr = prev_badvaddr;
    g_trap_epc = prev_epc;
    mips32_set_saved_trap(prev_in_trap, prev_cause, prev_badvaddr);
    return (uint32_t)next_sp;
}

void mips32_complete_trap_return(TrapFrame* frame) {
    if (!frame || !arch_trap_frame_is_user(frame)) return;
    // Keep CP1 disabled until FPU context save/restore is implemented.
    frame->cp0_status &= ~MIPS32_STATUS_CU1;
    g_mips32_kernel_sp_top = (uint32_t)((uintptr_t)frame + sizeof(TrapFrame));
    NevaThread* current_return = scheduler_current_thread();
    if (current_return && current_return->address_space) {
        mips32_evict_if_nx_exec_pc(current_return->address_space,
                                   (uintptr_t)frame->cp0_epc);
    }
    if (frame->syscall_ret_cnt != 0U) {
        uint32_t cnt = frame->syscall_ret_cnt;
        frame->syscall_ret_cnt = 0U;
        frame->regs[2] = (uint32_t)(frame->x[0] & 0xFFFFFFFFU);
        frame->regs[3] = (uint32_t)(frame->x[0] >> 32);
        if (cnt >= 2U) {
            frame->regs[6] = (uint32_t)(frame->x[1] & 0xFFFFFFFFU);
            frame->regs[7] = (uint32_t)(frame->x[1] >> 32);
        }
        if (cnt >= 3U) {
            NevaThread* current = scheduler_current_thread();
            if (frame->syscall_ret_buf == 0U || !current
                || !current->address_space
                || copy_to_user(current->address_space,
                                (uintptr_t)frame->syscall_ret_buf,
                                frame->x, cnt * sizeof(uint64_t)) < 0) {
                frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
                frame->regs[2] = (uint32_t)(frame->x[0] & 0xFFFFFFFFU);
                frame->regs[3] = (uint32_t)(frame->x[0] >> 32);
                frame->regs[6] = 0U;
                frame->regs[7] = 0U;
                if (current) {
                    mips32_queue_sync_signal(current, SIGSEGV);
                    restore_context_and_eret(signal_prepare_user_return(frame));
                }
            }
        }
    }
}
