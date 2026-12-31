#include "arch_trap.h"
#include "signal_runtime.h"
#include "../../adapters/arch/arm64/fault.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>

static NevaThread* g_current_thread;
static jmp_buf g_fatal_return;
static int g_fatal_exit_code;
static int g_safe_points;

void service_process_refresh_job_control(NevaThread* thread) { (void)thread; }
void service_syscall_recv_resume(TrapFrame* frame, NevaThread* server) {
    (void)frame;
    (void)server;
}
void waitset_syscall_wait_resume(TrapFrame* frame, NevaThread* thread) {
    (void)frame;
    (void)thread;
}

uint64_t scheduler_signal_state_lock(void) { return 0; }
void scheduler_signal_state_unlock(uint64_t flags) { (void)flags; }
uint64_t scheduler_switch(uint64_t frame) { return frame; }
int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    (void)thread;
    (void)signal_number;
    return 0;
}
int scheduler_signal_suspend(NevaThread* thread, uint32_t mask, TrapFrame* frame) {
    (void)thread;
    (void)mask;
    (void)frame;
    return 0;
}

void fp_context_save(NevaFpState* state) {
    *state = (NevaFpState){
        .registers = { 0xF00DFACE },
        .fpsr = 0x10,
        .fpcr = 0x400000,
    };
}

void fp_context_restore(const NevaFpState* state) {
    (void)state;
}

NevaThread* scheduler_current_thread(void) {
    return g_current_thread;
}

void scheduler_return_safe_point(void) {
    g_safe_points++;
}

void scheduler_complete_handoff(void) {
    g_safe_points++;
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    g_fatal_exit_code = exit_code;
    longjmp(g_fatal_return, 1);
}

static void test_handler(int signal_number) {
    (void)signal_number;
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static void reset_signal(NevaThread* thread, TrapFrame* frame, int sig,
                         sighandler_t handler) {
    thread->signals = (SignalState){ 0 };
    thread->signals.handlers[sig] = handler;
    thread->signals.pending = 1U << sig;
    thread->signals.synchronous = 1U << sig;
    *frame = (TrapFrame){
        .x = { 0x1234 },
        .lr = 0x5678,
        .sp_el0 = 0x9000,
        .elr_el1 = 0x4000,
        .spsr_el1 = 0x340,
    };
}

int main(void) {
    int failed = 0;
    AddressSpace address_space = { 0 };
    NevaThread thread = { .address_space = &address_space };
    TrapFrame frame;

    failed += expect(arm64_fault_signal(0) == SIGILL
        && arm64_fault_signal(0x18ULL << 26) == SIGILL
        && arm64_fault_signal((0x24ULL << 26) | 0x07) == SIGSEGV
        && arm64_fault_signal((0x20ULL << 26) | 0x0f) == SIGSEGV
        && arm64_fault_signal((0x24ULL << 26) | 0x21) == SIGBUS
        && arm64_fault_signal(0x22ULL << 26) == SIGBUS
        && arm64_fault_signal(0x26ULL << 26) == SIGBUS
        && arm64_fault_signal((0x20ULL << 26) | 0x10) == SIGBUS
        && arm64_fault_signal((0x24ULL << 26) | 0x17) == SIGBUS
        && arm64_fault_signal((0x20ULL << 26) | 0x18) == SIGBUS
        && arm64_fault_signal((0x24ULL << 26) | 0x1f) == SIGBUS,
        "A64 instruction, memory, alignment and external fault classification");

    reset_signal(&thread, &frame, SIGSEGV, test_handler);
    thread.signals.pending |= 1U << SIGINT;
    thread.signals.handlers[SIGINT] = test_handler;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
        && frame.x[0] == SIGSEGV && thread.signals.pending == (1U << SIGINT)
        && thread.signals.saved_frame.elr_el1 == 0x4004,
        "synchronous fault takes priority over an unrelated lower-numbered signal");

    SignalState generation = { 0 };
    failed += expect(!signal_generation_suppressed(&generation, SIGTTOU), "default generation");
    generation.handlers[SIGTTOU] = SIG_IGN;
    failed += expect(signal_generation_suppressed(&generation, SIGTTOU), "ignored generation");
    generation.handlers[SIGTTOU] = test_handler;
    failed += expect(!signal_generation_suppressed(&generation, SIGTTOU), "caught generation");
    generation.blocked = 1U << SIGTTOU;
    failed += expect(signal_generation_suppressed(&generation, SIGTTOU)
                     && generation.pending == 0, "blocked generation has no pending effect");

    reset_signal(&thread, &frame, SIGBUS, test_handler);
    frame.spsr_el1 = 0x345;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && frame.elr_el1 == 0x4000
                     && thread.signals.pending == (1U << SIGBUS)
                     && thread.signals.synchronous == (1U << SIGBUS)
                     && !thread.signals.in_signal,
                     "EL1 return does not consume an EL0 signal");

    frame.spsr_el1 = 0x340;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && frame.elr_el1 == (uintptr_t)test_handler
                     && frame.x[0] == SIGBUS
                     && frame.lr == USER_SIGTRAMP_BASE
                     && frame.sp_el0 == 0x9000
                     && thread.signals.pending == 0
                     && thread.signals.synchronous == 0
                     && thread.signals.in_signal
                     && thread.signals.delivery_epoch == 1
                     && thread.signals.saved_frame.x[0] == 0x1234
                     && thread.signals.saved_fp_state.registers[0]
                            == 0xF00DFACE
                     && thread.signals.saved_fp_state.fpsr == 0x10
                     && thread.signals.saved_fp_state.fpcr == 0x400000
                     && thread.signals.saved_frame.elr_el1 == 0x4004,
                     "handled pager failure skips the fault after sigreturn");

    reset_signal(&thread, &frame, SIGUSR1, test_handler);
    thread.signals.synchronous = 0;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && thread.signals.saved_frame.elr_el1 == 0x4000
                     && thread.signals.pending == 0
                     && thread.signals.in_signal,
                     "ordinary pending signal preserves the interrupted PC");

    reset_signal(&thread, &frame, SIGBUS, test_handler);
    thread.signals.blocked = 1U << SIGBUS;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == SIGBUS
                     && thread.signals.pending == 0
                     && thread.signals.synchronous == 0
                     && !thread.signals.in_signal,
                     "blocked synchronous signal is fatal before return");

    reset_signal(&thread, &frame, SIGBUS, SIG_IGN);
    failed += expect(signal_prepare_user_frame(&frame, &thread) == SIGBUS
                     && thread.signals.pending == 0
                     && thread.signals.synchronous == 0,
                     "ignored synchronous signal cannot recreate the fault");

    reset_signal(&thread, &frame, SIGBUS, test_handler);
    thread.signals.in_signal = 1;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == SIGBUS
                     && thread.signals.pending == 0
                     && thread.signals.synchronous == 0,
                     "nested synchronous signal is fatal before return");

    reset_signal(&thread, &frame, SIGBUS, SIG_DFL);
    thread.signals.synchronous = 0;
    thread.signals.handlers[SIGBUS] = test_handler;
    thread.signals.blocked = 1U << SIGUSR1;
    thread.signals.handler_masks[SIGBUS] = 1U << SIGUSR2;
    thread.signals.suspended_mask = 1;
    thread.signals.suspend_mask = 1U << SIGTERM;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
        && thread.signals.saved_mask == (1U << SIGTERM)
        && thread.signals.blocked == ((1U << SIGUSR1) | (1U << SIGUSR2) | (1U << SIGBUS))
        && !thread.signals.suspended_mask,
        "suspend restores the pre-suspend mask after applying the handler mask");

    reset_signal(&thread, &frame, SIGTSTP, SIG_DFL);
    thread.signals.synchronous = 0;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == -SIGTSTP
        && thread.signals.pending == (1U << SIGTSTP),
        "unmasked pending stop is scheduled rather than made fatal");

    thread.service_group_orphaned = 1;
    const int stops[] = { SIGTSTP, SIGTTIN, SIGTTOU };
    for (unsigned i = 0; i < sizeof(stops) / sizeof(stops[0]); i++) {
        reset_signal(&thread, &frame, stops[i], SIG_DFL);
        thread.signals.synchronous = 0;
        failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
            && !thread.signals.pending, "orphan discards a default terminal stop");
        reset_signal(&thread, &frame, stops[i], test_handler);
        thread.signals.synchronous = 0;
        failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
            && thread.signals.in_signal && frame.x[0] == (uint64_t)stops[i],
            "orphan still delivers caught terminal signals");
    }
    reset_signal(&thread, &frame, SIGSTOP, SIG_DFL);
    thread.signals.synchronous = 0;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == -SIGSTOP,
        "orphan still honors unconditional SIGSTOP");
    thread.service_group_orphaned = 0;

    reset_signal(&thread, &frame, SIGBUS, SIG_DFL);
    g_current_thread = &thread;
    g_fatal_exit_code = 0;
    g_safe_points = 0;
    if (setjmp(g_fatal_return) == 0) {
        (void)signal_prepare_user_return(&frame);
        failed += expect(0, "fatal return must not resume EL0");
    } else {
        failed += expect(g_fatal_exit_code == 128 + SIGBUS
                         && thread.exit_signal == SIGBUS
                         && g_safe_points == 1
                         && thread.signals.pending == 0
                         && thread.signals.synchronous == 0,
                         "fatal return retires the prior stack before exit");
    }

    ArchUserFaultInfo fault_info;
    arch_trap_classify_user_fault(0x92000147ULL, &fault_info);
    failed += expect(fault_info.is_memory_fault == 1
                     && fault_info.is_data_abort == 1
                     && fault_info.is_write == 0
                     && fault_info.is_execute == 0,
                     "cache-maintenance data abort (CM=1) classifies as read fault");
    arch_trap_classify_user_fault(0x92000047ULL, &fault_info);
    failed += expect(fault_info.is_memory_fault == 1
                     && fault_info.is_data_abort == 1
                     && fault_info.is_write == 1
                     && fault_info.is_execute == 0,
                     "normal write data abort (CM=0, WnR=1) classifies as write fault");
    arch_trap_classify_user_fault(0x82000007ULL, &fault_info);
    failed += expect(fault_info.is_memory_fault == 1
                     && fault_info.is_data_abort == 0
                     && fault_info.is_write == 0
                     && fault_info.is_execute == 1,
                     "instruction abort classifies as execute fault");

    // Verify NV-C02 staged IPC reply/recv registers (3-reg and 6-reg) commit
    // cleanly on return to EL0 and are ignored on EL1 frames.
    reset_signal(&thread, &frame, 0, SIG_DFL);
    thread.signals.pending = 0;
    thread.ipc_reply_x[0] = 0x11223344ULL;
    thread.ipc_reply_x[1] = 0x55667788ULL;
    thread.ipc_reply_x[2] = 0x99AABBCCULL;
    thread.ipc_reply_staged = 3U;
    g_current_thread = &thread;
    (void)signal_prepare_user_return(&frame);
    failed += expect(thread.ipc_reply_staged == 0U
                     && frame.x[0] == 0x11223344ULL
                     && frame.x[1] == 0x55667788ULL
                     && frame.x[2] == 0x99AABBCCULL,
                     "staged 3-reg IPC reply commits to TrapFrame on user return");

    reset_signal(&thread, &frame, 0, SIG_DFL);
    thread.signals.pending = 0;
    for (uint64_t i = 0; i < 6U; i++) thread.ipc_reply_x[i] = 0xA000ULL + i;
    thread.ipc_reply_staged = 6U;
    frame.spsr_el1 = 0x345; // EL1 frame must NOT consume staged EL0 regs
    (void)signal_prepare_user_return(&frame);
    failed += expect(thread.ipc_reply_staged == 6U && frame.x[0] == 0x1234,
                     "EL1 return preserves staged EL0 IPC registers");
    frame.spsr_el1 = 0x340;
    (void)signal_prepare_user_return(&frame);
    failed += expect(thread.ipc_reply_staged == 0U
                     && frame.x[0] == 0xA000ULL && frame.x[1] == 0xA001ULL
                     && frame.x[2] == 0xA002ULL && frame.x[3] == 0xA003ULL
                     && frame.x[4] == 0xA004ULL && frame.x[5] == 0xA005ULL,
                     "staged 6-reg IPC_RECEIVE commits x0..x5 on user return");

    if (failed) return 1;
    puts("signal_return_test: PASS");
    return 0;
}
