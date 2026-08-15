#include "signal_runtime.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>

static NevaThread* g_current_thread;
static jmp_buf g_fatal_return;
static int g_fatal_exit_code;
static int g_safe_points;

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
    g_current_thread = &thread;
    g_fatal_exit_code = 0;
    g_safe_points = 0;
    if (setjmp(g_fatal_return) == 0) {
        (void)signal_prepare_user_return(&frame);
        failed += expect(0, "fatal return must not resume EL0");
    } else {
        failed += expect(g_fatal_exit_code == 128 + SIGBUS
                         && g_safe_points == 1
                         && thread.signals.pending == 0
                         && thread.signals.synchronous == 0,
                         "fatal return retires the prior stack before exit");
    }

    if (failed) return 1;
    puts("signal_return_test: PASS");
    return 0;
}
