#include "trap_internal.h"
#include "cpulocal.h"
#include "irq.h"
#include "irq_controller.h"

// ============================================================================
// IRQ Handler — called from irq_handler in vectors.S
// Dispatches interrupts via registered handlers.
// Returns the new stack pointer (same mechanism as scheduler_switch).
// ============================================================================
// Debug: count unhandled IRQs and last unknown INTID
volatile uint32_t g_unhandled_irq_count;
volatile uint32_t g_last_unknown_intid;

__attribute__((used)) uint64_t handle_irq(TrapFrame* frame) {
    uint32_t intid = irq_controller_acknowledge();
    if (irq_controller_is_spurious(intid)) {
        return (uint64_t)frame;
    }

    CpuLocal* cl = cpulocal_get();

    if (irq_controller_is_reschedule(intid)) {
        cl->preempt_requested = 1;
        irq_controller_eoi(intid);
        extern volatile int g_scheduler_active;
        if (g_scheduler_active && cl->current_thread && cl->syscall_depth == 0U) {
            cl->preempt_requested = 0;
            return scheduler_switch((uint64_t)frame);
        }
        return (uint64_t)frame;
    }

    // Check if handler exists before dispatch
    extern int irq_has_handler(uint32_t intid);
    if (!irq_has_handler(intid)) {
        __atomic_fetch_add(&g_unhandled_irq_count, 1U, __ATOMIC_RELAXED);
        __atomic_store_n(&g_last_unknown_intid, intid, __ATOMIC_RELAXED);
    }

    irq_dispatch(intid);
    irq_controller_eoi(intid);

    if (cl->preempt_requested && cl->syscall_depth == 0U) {
        cl->preempt_requested = 0;
        // Don't switch threads before the scheduler is formally started.
        // During kernel init, virtio-blk enables IRQs, so the timer can
        // fire before scheduler_start() — prevent premature context switch.
        extern volatile int g_scheduler_active;
        if (g_scheduler_active && cl->current_thread) {
            return scheduler_switch((uint64_t)frame);
        }
    }

    return (uint64_t)frame;
}
