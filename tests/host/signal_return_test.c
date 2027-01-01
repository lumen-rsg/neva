#include "arch_trap.h"
#include "signal_runtime.h"
#include "../../adapters/arch/arm64/fault.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static NevaThread* g_current_thread;
static jmp_buf g_fatal_return;
static jmp_buf g_eret_return;
static int g_fatal_exit_code;
static int g_safe_points;
static int g_handoffs;
static int g_eret_pivots;
static uint64_t g_eret_result;
static int g_recv_resumes;
static neva_handle_t g_last_recv_handle;
static int g_waitset_resumes;
static neva_handle_t g_last_waitset_handle;
static int g_switch_count;
static NevaThread* g_switch_threads[4];
static TrapFrame* g_switch_frames[4];
static int g_switch_queue_len;
static int g_switch_queue_pos;
static int g_signal_thread_calls;
static int g_last_signal_thread_sig;
static NevaThread* g_lookup_threads[4];
static int g_lookup_thread_count;
static int g_tgkill_calls;
static NevaThread* g_last_tgkill_target;
static int g_last_tgkill_sig;
static int g_request_kill_calls;
static uint32_t g_last_request_kill_pid;
static int g_last_request_kill_sig;
static int g_may_signal_override = -1;
static int g_copy_user_fail_read;
static int g_copy_user_fail_write;

void service_process_refresh_job_control(NevaThread* thread) { (void)thread; }
void service_syscall_recv_resume(TrapFrame* frame, NevaThread* server) {
    g_recv_resumes++;
    g_last_recv_handle = server->service_recv_resume_handle;
    server->service_recv_resume_handle = NEVA_INVALID_HANDLE;
    if (frame) {
        frame->x[0] = 0;
        frame->x[1] = 0xCAFEBABEULL;
    }
}
void waitset_syscall_wait_resume(TrapFrame* frame, NevaThread* thread) {
    g_waitset_resumes++;
    g_last_waitset_handle = thread->waitset_resume_handle;
    thread->waitset_resume_handle = NEVA_INVALID_HANDLE;
    if (frame) {
        frame->x[7] = 0x7777ULL;
    }
}

uint64_t scheduler_signal_state_lock(void) { return 0; }
void scheduler_signal_state_unlock(uint64_t flags) { (void)flags; }
uint64_t scheduler_switch(uint64_t frame) {
    g_switch_count++;
    if (g_switch_queue_pos < g_switch_queue_len) {
        int idx = g_switch_queue_pos++;
        g_current_thread = g_switch_threads[idx];
        return (uint64_t)(uintptr_t)g_switch_frames[idx];
    }
    return frame;
}
int scheduler_signal_thread(NevaThread* thread, int signal_number) {
    g_signal_thread_calls++;
    g_last_signal_thread_sig = signal_number;
    if (thread && signal_number > 0 && signal_number < NSIG) {
        thread->signals.pending &= ~(1ULL << (unsigned int)signal_number);
        thread->state = THREAD_STOPPED;
    }
    return 0;
}
int scheduler_signal_specific_thread(NevaThread* thread, int signal_number) {
    g_tgkill_calls++;
    g_last_tgkill_target = thread;
    g_last_tgkill_sig = signal_number;
    if (thread && signal_number > 0 && signal_number < NSIG) {
        thread->signals.pending |= (1ULL << (unsigned int)signal_number);
        return 0;
    }
    return (int)NEVA_STATUS_INVALID_ARGUMENT;
}
int scheduler_request_signal_kill(uint32_t pid, int signal_number) {
    g_request_kill_calls++;
    g_last_request_kill_pid = pid;
    g_last_request_kill_sig = signal_number;
    return 0;
}
uint64_t scheduler_signal_pending(NevaThread* thread) {
    if (!thread) return 0ULL;
    NevaThread* leader = thread_process_leader(thread);
    return (thread->signals.pending | leader->signals.process_pending) & ~1ULL;
}
void scheduler_signal_action(NevaThread* thread, int sig, sighandler_t handler,
                             uint64_t mask, int update, TrapFrame* frame) {
    NevaThread* leader = thread_process_leader(thread);
    frame->x[0] = (uint64_t)(uintptr_t)leader->signals.handlers[sig];
    frame->x[1] = leader->signals.handler_masks[sig];
    if (update) {
        leader->signals.handlers[sig] = handler;
        leader->signals.handler_masks[sig] = mask & NEVA_SIGNAL_MASK_ALL;
    }
}
uint64_t scheduler_signal_mask(NevaThread* thread, int operation, uint64_t mask) {
    uint64_t old = thread->signals.blocked;
    uint64_t next = old;
    mask &= NEVA_SIGNAL_MASK_ALL;
    if (operation == 0) next |= mask;
    if (operation == 1) next &= ~mask;
    if (operation == 2) next = mask;
    thread->signals.blocked = next;
    return old;
}
int scheduler_signal_suspend(NevaThread* thread, uint64_t mask, TrapFrame* frame) {
    (void)thread;
    (void)mask;
    (void)frame;
    return 0;
}
NevaThread* scheduler_find_by_pid(uint32_t pid) {
    for (int i = 0; i < g_lookup_thread_count; i++) {
        if (g_lookup_threads[i] && g_lookup_threads[i]->id == pid) {
            return g_lookup_threads[i];
        }
    }
    return NULL;
}
void scheduler_thread_release(NevaThread* thread) { (void)thread; }
int process_may_signal(const NevaThread* caller, const NevaThread* target) {
    if (g_may_signal_override >= 0) return g_may_signal_override;
    if (!caller || !target || !target->address_space) return 0;
    return thread_process_leader_const(caller)->id
        == thread_process_leader_const(target)->id;
}
int vm_address_executable(VmAddressState* state, uintptr_t address) {
    (void)state;
    return address != 0U;
}
int copy_from_user(AddressSpace* as, void* dst, uintptr_t src, size_t len) {
    (void)as;
    if (g_copy_user_fail_read || !src) return -1;
    memcpy(dst, (const void*)src, len);
    return 0;
}
int copy_to_user(AddressSpace* as, uintptr_t dst, const void* src, size_t len) {
    (void)as;
    if (g_copy_user_fail_write || !dst) return -1;
    memcpy((void*)dst, src, len);
    return 0;
}

[[noreturn]] void restore_context_and_eret(uint64_t sp) {
    g_eret_pivots++;
    g_eret_result = signal_prepare_user_return((TrapFrame*)(uintptr_t)sp);
    longjmp(g_eret_return, 1);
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
    g_handoffs++;
}

[[noreturn]] void scheduler_kill_current(int exit_code) {
    g_fatal_exit_code = exit_code;
    longjmp(g_fatal_return, 1);
}

#include "../../core/trap/signal.c"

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
    thread->signals.pending = 1ULL << (unsigned int)sig;
    thread->signals.synchronous = 1ULL << (unsigned int)sig;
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

    // Regression: when a THREAD_STOPPED thread switches via scheduler_switch(),
    // signal_prepare_user_return() must loop and run full user-return hooks
    // (staged IPC reply, service recv resume, waitset resume) on the incoming
    // thread instead of returning its TrapFrame directly to eret.
    NevaThread stopped_thread = { .address_space = &address_space, .state = THREAD_STOPPED };
    NevaThread incoming_thread = { .address_space = &address_space, .state = THREAD_RUNNING };
    TrapFrame stopped_frame;
    TrapFrame incoming_frame;
    reset_signal(&stopped_thread, &stopped_frame, 0, SIG_DFL);
    stopped_thread.signals.pending = 0;
    reset_signal(&incoming_thread, &incoming_frame, 0, SIG_DFL);
    incoming_thread.signals.pending = 0;
    incoming_thread.ipc_reply_x[0] = 0ULL;
    incoming_thread.ipc_reply_x[1] = 0xBEEF0001ULL;
    incoming_thread.ipc_reply_x[2] = 0xBEEF0002ULL;
    incoming_thread.ipc_reply_staged = 3U;
    incoming_thread.service_recv_resume_handle = 524U;
    incoming_thread.waitset_resume_handle = 611U;

    g_current_thread = &stopped_thread;
    g_switch_threads[0] = &incoming_thread;
    g_switch_frames[0] = &incoming_frame;
    g_switch_queue_len = 1;
    g_switch_queue_pos = 0;
    g_switch_count = 0;
    g_recv_resumes = 0;
    g_last_recv_handle = 0;
    g_waitset_resumes = 0;
    g_last_waitset_handle = 0;
    g_eret_pivots = 0;

    uint64_t ret_sp = signal_prepare_user_return(&stopped_frame);
    failed += expect(ret_sp == (uint64_t)(uintptr_t)&incoming_frame
                     && g_switch_count == 1
                     && g_eret_pivots == 0
                     && incoming_thread.ipc_reply_staged == 0U
                     && incoming_thread.service_recv_resume_handle == NEVA_INVALID_HANDLE
                     && incoming_thread.waitset_resume_handle == NEVA_INVALID_HANDLE
                     && g_recv_resumes == 1 && g_last_recv_handle == 524U
                     && g_waitset_resumes == 1 && g_last_waitset_handle == 611U
                     && incoming_frame.x[0] == 0ULL
                     && incoming_frame.x[1] == 0xCAFEBABEULL
                     && incoming_frame.x[2] == 0xBEEF0002ULL
                     && incoming_frame.x[7] == 0x7777ULL,
                     "THREAD_STOPPED switch runs full signal_prepare_user_return on incoming thread");

    // Regression: pending default stop (fatal_signal < 0, e.g. SIGTSTP) also
    // loops to run full user-return hooks for the incoming thread.
    NevaThread tstp_thread = { .address_space = &address_space, .state = THREAD_RUNNING };
    TrapFrame tstp_frame;
    reset_signal(&tstp_thread, &tstp_frame, SIGTSTP, SIG_DFL);
    tstp_thread.signals.synchronous = 0;
    reset_signal(&incoming_thread, &incoming_frame, 0, SIG_DFL);
    incoming_thread.signals.pending = 0;
    incoming_thread.state = THREAD_RUNNING;
    incoming_thread.ipc_reply_x[0] = 0x1010ULL;
    incoming_thread.ipc_reply_x[1] = 0x2020ULL;
    incoming_thread.ipc_reply_x[2] = 0x3030ULL;
    incoming_thread.ipc_reply_staged = 3U;
    incoming_thread.service_recv_resume_handle = 700U;
    incoming_thread.waitset_resume_handle = NEVA_INVALID_HANDLE;

    g_current_thread = &tstp_thread;
    g_switch_threads[0] = &incoming_thread;
    g_switch_frames[0] = &incoming_frame;
    g_switch_queue_len = 1;
    g_switch_queue_pos = 0;
    g_switch_count = 0;
    g_recv_resumes = 0;
    g_last_recv_handle = 0;
    g_signal_thread_calls = 0;
    g_last_signal_thread_sig = 0;
    g_eret_pivots = 0;

    ret_sp = signal_prepare_user_return(&tstp_frame);
    failed += expect(ret_sp == (uint64_t)(uintptr_t)&incoming_frame
                     && g_signal_thread_calls == 1
                     && g_last_signal_thread_sig == SIGTSTP
                     && g_switch_count == 1
                     && g_eret_pivots == 0
                     && incoming_thread.ipc_reply_staged == 0U
                     && incoming_thread.service_recv_resume_handle == NEVA_INVALID_HANDLE
                     && g_recv_resumes == 1 && g_last_recv_handle == 700U
                     && incoming_frame.x[1] == 0xCAFEBABEULL
                     && incoming_frame.x[2] == 0x3030ULL,
                     "pending SIGTSTP switch runs full signal_prepare_user_return on incoming thread");

    // Regression: chained stops (A stopped -> B stopped -> C running) pivot
    // onto B's stack via restore_context_and_eret before B calls handoff/switch,
    // and then run full user-return hooks for C.
    NevaThread chain_a = { .address_space = &address_space, .state = THREAD_STOPPED };
    NevaThread chain_b = { .address_space = &address_space, .state = THREAD_STOPPED };
    NevaThread chain_c = { .address_space = &address_space, .state = THREAD_RUNNING };
    TrapFrame frame_a, frame_b, frame_c;
    reset_signal(&chain_a, &frame_a, 0, SIG_DFL);
    chain_a.signals.pending = 0;
    reset_signal(&chain_b, &frame_b, 0, SIG_DFL);
    chain_b.signals.pending = 0;
    reset_signal(&chain_c, &frame_c, 0, SIG_DFL);
    chain_c.signals.pending = 0;
    chain_c.ipc_reply_x[0] = 0x5555ULL;
    chain_c.ipc_reply_x[1] = 0x6666ULL;
    chain_c.ipc_reply_staged = 2U;
    chain_c.waitset_resume_handle = 808U;

    g_current_thread = &chain_a;
    g_switch_threads[0] = &chain_b;
    g_switch_frames[0] = &frame_b;
    g_switch_threads[1] = &chain_c;
    g_switch_frames[1] = &frame_c;
    g_switch_queue_len = 2;
    g_switch_queue_pos = 0;
    g_switch_count = 0;
    g_handoffs = 0;
    g_eret_pivots = 0;
    g_eret_result = 0;
    g_waitset_resumes = 0;
    g_last_waitset_handle = 0;

    if (setjmp(g_eret_return) == 0) {
        (void)signal_prepare_user_return(&frame_a);
        failed += expect(0, "chained stop must pivot onto incoming stack before second handoff");
    } else {
        failed += expect(g_eret_pivots == 1
                         && g_switch_count == 2
                         && g_handoffs == 2
                         && g_eret_result == (uint64_t)(uintptr_t)&frame_c
                         && chain_c.ipc_reply_staged == 0U
                         && chain_c.waitset_resume_handle == NEVA_INVALID_HANDLE
                         && g_waitset_resumes == 1 && g_last_waitset_handle == 808U
                         && frame_c.x[0] == 0x5555ULL
                         && frame_c.x[1] == 0x6666ULL
                         && frame_c.x[7] == 0x7777ULL,
                         "chained stop pivots stacks safely and commits final thread hooks");
    }

    // Regression: stop-switch into a thread with a fatal signal pivots onto
    // that thread's stack before invoking scheduler_kill_current().
    NevaThread fatal_b = { .address_space = &address_space, .state = THREAD_RUNNING };
    TrapFrame fatal_b_frame;
    reset_signal(&chain_a, &frame_a, 0, SIG_DFL);
    chain_a.signals.pending = 0;
    chain_a.state = THREAD_STOPPED;
    reset_signal(&fatal_b, &fatal_b_frame, SIGBUS, SIG_DFL);

    g_current_thread = &chain_a;
    g_switch_threads[0] = &fatal_b;
    g_switch_frames[0] = &fatal_b_frame;
    g_switch_queue_len = 1;
    g_switch_queue_pos = 0;
    g_switch_count = 0;
    g_eret_pivots = 0;
    g_fatal_exit_code = 0;
    g_safe_points = 0;

    if (setjmp(g_fatal_return) == 0) {
        if (setjmp(g_eret_return) == 0) {
            (void)signal_prepare_user_return(&frame_a);
        }
        failed += expect(0, "stop-switch into fatal signal must kill incoming thread");
    } else {
        failed += expect(g_eret_pivots == 1
                         && g_switch_count == 1
                         && g_fatal_exit_code == 128 + SIGBUS
                         && fatal_b.exit_signal == SIGBUS,
                         "stop-switch into fatal signal pivots stacks before killing incoming thread");
    }

    // =========================================================================
    // 64-bit RT signals (33/34/63), SIGWINCH(28), tgkill, pending & altstack
    // =========================================================================
    // 1. SIGWINCH(28): ignored by default, delivered when caught.
    reset_signal(&thread, &frame, SIGWINCH, SIG_DFL);
    thread.signals.synchronous = 0;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && thread.signals.pending == 0ULL
                     && !thread.signals.in_signal,
                     "SIGWINCH(28) is ignored by default");
    reset_signal(&thread, &frame, SIGWINCH, test_handler);
    thread.signals.synchronous = 0;
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && frame.x[0] == SIGWINCH
                     && thread.signals.in_signal
                     && (thread.signals.blocked & (1ULL << SIGWINCH)) != 0ULL,
                     "SIGWINCH(28) delivers to caught handler");

    // 2. 64-bit RT signals 33 (SIGCANCEL), 34 (SIGSYNCCALL), and 63 (SIGRTMAX).
    const int rt_sigs[] = { 33, 34, SIGRTMAX };
    for (unsigned i = 0; i < sizeof(rt_sigs) / sizeof(rt_sigs[0]); i++) {
        int rtsig = rt_sigs[i];
        reset_signal(&thread, &frame, rtsig, test_handler);
        thread.signals.synchronous = 0;
        thread.signals.handler_masks[rtsig] = (1ULL << 34) | (1ULL << 63);
        failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                         && frame.x[0] == (uint64_t)rtsig
                         && frame.elr_el1 == (uintptr_t)test_handler
                         && thread.signals.in_signal
                         && thread.signals.pending == 0ULL
                         && (thread.signals.blocked
                             == (((1ULL << (unsigned int)rtsig)
                                  | (1ULL << 34) | (1ULL << 63))
                                 & NEVA_SIGNAL_MASK_ALL)),
                         "64-bit RT signal (33/34/63) delivers with 64-bit handler mask");
    }

    // 3. Process-directed pending RT signal delivered to unblocked sibling thread.
    NevaThread mt_leader = {
        .id = 100U,
        .tgid = 100U,
        .address_space = &address_space,
        .state = THREAD_RUNNING,
        .tg_live_threads = 2U,
    };
    NevaThread mt_sibling = {
        .id = 101U,
        .tgid = 100U,
        .thread_group_leader = &mt_leader,
        .address_space = &address_space,
        .state = THREAD_RUNNING,
    };
    mt_leader.signals.handlers[33] = test_handler;
    mt_leader.signals.handlers[34] = test_handler;
    mt_leader.signals.blocked = (1ULL << 34);
    mt_leader.signals.process_pending = (1ULL << 34);
    mt_sibling.signals.pending = (1ULL << 33);
    frame = (TrapFrame){ .sp_el0 = 0x9000, .elr_el1 = 0x4000, .spsr_el1 = 0x340 };
    // SYS_SIGNAL_PENDING returns union of thread | process pending masks.
    g_current_thread = &mt_sibling;
    TrapFrame pend_frame = { .x = { 0ULL } };
    trap_sys_signal_pending(&pend_frame);
    failed += expect(pend_frame.x[0] == ((1ULL << 33) | (1ULL << 34)),
                     "SYS_SIGNAL_PENDING returns thread | process 64-bit mask");
    pend_frame.x[0] = 1ULL;
    trap_sys_signal_pending(&pend_frame);
    failed += expect((NevaStatus)(int64_t)pend_frame.x[0] == NEVA_STATUS_INVALID_ARGUMENT,
                     "SYS_SIGNAL_PENDING rejects nonzero arg0");
    // Delivery on sibling takes 33 (from thread pending) first, leaving 34 in process_pending.
    failed += expect(signal_prepare_user_frame(&frame, &mt_sibling) == 0
                     && frame.x[0] == 33ULL
                     && mt_sibling.signals.pending == 0ULL
                     && mt_leader.signals.process_pending == (1ULL << 34),
                     "thread-directed RT signal 33 consumed before process-directed 34");
    // Sigreturn then deliver process-directed 34 on sibling.
    trap_sys_sigreturn(&frame);
    failed += expect(!mt_sibling.signals.in_signal
                     && signal_prepare_user_frame(&frame, &mt_sibling) == 0
                     && frame.x[0] == 34ULL
                     && mt_leader.signals.process_pending == 0ULL,
                     "process-directed RT signal 34 delivered to unblocked sibling");

    // 4. SYS_TGKILL validation, targeting, cross-group rejection, early-leader check.
    g_lookup_threads[0] = &mt_leader;
    g_lookup_threads[1] = &mt_sibling;
    g_lookup_thread_count = 2;
    g_current_thread = &mt_leader;
    g_tgkill_calls = 0;
    g_last_tgkill_target = NULL;
    g_last_tgkill_sig = 0;
    g_may_signal_override = -1;
    mt_sibling.signals.pending = 0ULL;
    TrapFrame tg_frame = { .x = { 0ULL, 101ULL, 33ULL } }; // tgid=0 -> current->tgid
    trap_sys_tgkill(&tg_frame);
    failed += expect((NevaStatus)(int64_t)tg_frame.x[0] == NEVA_STATUS_OK
                     && g_tgkill_calls == 1
                     && g_last_tgkill_target == &mt_sibling
                     && g_last_tgkill_sig == 33
                     && (mt_sibling.signals.pending & (1ULL << 33)) != 0ULL,
                     "SYS_TGKILL delivers RT signal 33 to sibling with tgid=0");
    // Mismatched tgid returns NOT_FOUND.
    tg_frame = (TrapFrame){ .x = { 999ULL, 101ULL, 33ULL } };
    trap_sys_tgkill(&tg_frame);
    failed += expect((NevaStatus)(int64_t)tg_frame.x[0] == NEVA_STATUS_NOT_FOUND,
                     "SYS_TGKILL rejects mismatched tgid");
    // Out-of-range signal 64 returns INVALID_ARGUMENT.
    tg_frame = (TrapFrame){ .x = { 100ULL, 101ULL, 64ULL } };
    trap_sys_tgkill(&tg_frame);
    failed += expect((NevaStatus)(int64_t)tg_frame.x[0] == NEVA_STATUS_INVALID_ARGUMENT,
                     "SYS_TGKILL rejects signal >= NSIG(64)");
    // Exited leader thread cannot be targeted by tgkill, but CAN be killed by kill(tgid, SIGKILL).
    mt_leader.state = THREAD_ZOMBIE;
    mt_leader.tg_leader_exited_early = 1U;
    mt_leader.tg_live_threads = 1U;
    g_current_thread = &mt_sibling;
    tg_frame = (TrapFrame){ .x = { 100ULL, 100ULL, 33ULL } };
    trap_sys_tgkill(&tg_frame);
    failed += expect((NevaStatus)(int64_t)tg_frame.x[0] == NEVA_STATUS_NOT_FOUND,
                     "SYS_TGKILL returns NOT_FOUND for early-exited leader thread");
    g_request_kill_calls = 0;
    TrapFrame kill_frame = { .x = { 100ULL, SIGKILL } };
    trap_sys_kill(&kill_frame);
    failed += expect(kill_frame.x[0] == 0ULL
                     && g_request_kill_calls == 1
                     && g_last_request_kill_pid == 100U
                     && g_last_request_kill_sig == SIGKILL,
                     "SYS_KILL(tgid, SIGKILL) reaches live group after early leader exit");

    // 5. SYS_SIGNAL_ALTSTACK configure, query, delivery onto altstack, EPERM while on stack, disable.
    reset_signal(&thread, &frame, 0, SIG_DFL);
    thread.signals.pending = 0ULL;
    thread.signals.synchronous = 0ULL;
    g_current_thread = &thread;
    g_copy_user_fail_read = 0;
    g_copy_user_fail_write = 0;
    NevaSignalAltStackV1 alt_old = { 0 };
    NevaSignalAltStackV1 alt_new = {
        .magic = NEVA_SIGALTSTACK_MAGIC,
        .version = NEVA_SIGALTSTACK_VERSION,
        .size = sizeof(alt_new),
        .sp = 0x200000ULL,
        .size_bytes = 8192ULL,
        .flags = 0U,
    };
    TrapFrame alt_frame = {
        .x = { (uint64_t)(uintptr_t)&alt_new, (uint64_t)(uintptr_t)&alt_old },
        .sp_el0 = 0x9000,
        .spsr_el1 = 0x340,
    };
    trap_sys_signal_altstack(&alt_frame);
    failed += expect((NevaStatus)(int64_t)alt_frame.x[0] == NEVA_STATUS_OK
                     && alt_old.magic == NEVA_SIGALTSTACK_MAGIC
                     && (alt_old.flags & NEVA_SS_DISABLE) != 0U
                     && (alt_old.flags & NEVA_SS_ONSTACK) == 0U
                     && thread.signals.altstack_sp == 0x200000ULL
                     && thread.signals.altstack_size == 8192ULL,
                     "SYS_SIGNAL_ALTSTACK installs altstack and returns previous disabled state");
    // Size below NEVA_MINSIGSTKSZ fails with NO_MEMORY.
    NevaSignalAltStackV1 alt_small = alt_new;
    alt_small.size_bytes = NEVA_MINSIGSTKSZ - 1U;
    alt_frame.x[0] = (uint64_t)(uintptr_t)&alt_small;
    alt_frame.x[1] = 0ULL;
    trap_sys_signal_altstack(&alt_frame);
    failed += expect((NevaStatus)(int64_t)alt_frame.x[0] == NEVA_STATUS_NO_MEMORY,
                     "SYS_SIGNAL_ALTSTACK rejects size < NEVA_MINSIGSTKSZ");
    // Deliver RT signal 33 onto configured altstack.
    thread.signals.handlers[33] = test_handler;
    thread.signals.pending = 1ULL << 33;
    frame = (TrapFrame){ .sp_el0 = 0x9000, .elr_el1 = 0x4000, .spsr_el1 = 0x340 };
    failed += expect(signal_prepare_user_frame(&frame, &thread) == 0
                     && frame.x[0] == 33ULL
                     && frame.sp_el0 == (0x200000ULL + 8192ULL)
                     && thread.signals.on_altstack == 1
                     && thread.signals.saved_frame.sp_el0 == 0x9000,
                     "signal delivery switches user SP to configured altstack top");
    // Modifying altstack while executing on it fails with ACCESS_DENIED (EPERM).
    alt_frame.x[0] = (uint64_t)(uintptr_t)&alt_new;
    alt_frame.x[1] = (uint64_t)(uintptr_t)&alt_old;
    alt_frame.sp_el0 = 0x201FF0ULL;
    trap_sys_signal_altstack(&alt_frame);
    failed += expect((NevaStatus)(int64_t)alt_frame.x[0] == NEVA_STATUS_ACCESS_DENIED,
                     "SYS_SIGNAL_ALTSTACK rejects modification while on altstack");
    // Querying while on altstack succeeds and reports NEVA_SS_ONSTACK.
    alt_frame.x[0] = 0ULL;
    alt_frame.x[1] = (uint64_t)(uintptr_t)&alt_old;
    trap_sys_signal_altstack(&alt_frame);
    failed += expect((NevaStatus)(int64_t)alt_frame.x[0] == NEVA_STATUS_OK
                     && (alt_old.flags & NEVA_SS_ONSTACK) != 0U
                     && alt_old.sp == 0x200000ULL
                     && alt_old.size_bytes == 8192ULL,
                     "SYS_SIGNAL_ALTSTACK query reports NEVA_SS_ONSTACK inside handler");
    // Sigreturn clears on_altstack and restores main SP, then disable succeeds.
    trap_sys_sigreturn(&frame);
    failed += expect(!thread.signals.in_signal
                     && !thread.signals.on_altstack
                     && frame.sp_el0 == 0x9000,
                     "SYS_SIGRETURN clears on_altstack and restores main user SP");
    NevaSignalAltStackV1 alt_dis = {
        .magic = NEVA_SIGALTSTACK_MAGIC,
        .version = NEVA_SIGALTSTACK_VERSION,
        .size = sizeof(alt_dis),
        .flags = NEVA_SS_DISABLE,
    };
    alt_frame.x[0] = (uint64_t)(uintptr_t)&alt_dis;
    alt_frame.x[1] = (uint64_t)(uintptr_t)&alt_old;
    alt_frame.sp_el0 = 0x9000;
    trap_sys_signal_altstack(&alt_frame);
    failed += expect((NevaStatus)(int64_t)alt_frame.x[0] == NEVA_STATUS_OK
                     && !signal_altstack_enabled(&thread.signals)
                     && alt_old.sp == 0x200000ULL,
                     "SYS_SIGNAL_ALTSTACK disables altstack cleanly");

    if (failed) return 1;
    puts("signal_return_test: PASS");
    return 0;
}
