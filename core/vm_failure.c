#include "vm_failure.h"

#ifdef NEVA_VM_FAILURE_TEST

#include "spinlock.h"
#include "thread.h"

typedef struct {
    SpinLock lock;
    uint32_t pid;
    uint32_t remaining;
    VmFailureKind kind;
} VmFailureState;

static VmFailureState g_vm_failure;

int vm_failure_test_arm(uint32_t pid, VmFailureKind kind,
                        uint32_t fail_on_match) {
    if (pid == 0 || kind < VM_FAILURE_METADATA
        || kind > VM_FAILURE_FRAME_REFERENCE || fail_on_match == 0
        || fail_on_match > 1024) {
        return -1;
    }

    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_failure.lock);
    g_vm_failure.pid = pid;
    g_vm_failure.kind = kind;
    g_vm_failure.remaining = fail_on_match;
    spinlock_release(&g_vm_failure.lock);
    spinlock_irq_restore(irq_state);
    return 0;
}

uint32_t vm_failure_test_remaining(uint32_t pid) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_failure.lock);
    uint32_t remaining = g_vm_failure.pid == pid
        ? g_vm_failure.remaining : 0;
    spinlock_release(&g_vm_failure.lock);
    spinlock_irq_restore(irq_state);
    return remaining;
}

int vm_failure_test_should_fail(VmFailureKind kind) {
    NevaThread* current = scheduler_current_thread();
    if (!current) return 0;

    int fail = 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_failure.lock);
    if (g_vm_failure.pid == current->id && g_vm_failure.kind == kind
        && g_vm_failure.remaining > 0) {
        g_vm_failure.remaining--;
        if (g_vm_failure.remaining == 0) {
            g_vm_failure.pid = 0;
            fail = 1;
        }
    }
    spinlock_release(&g_vm_failure.lock);
    spinlock_irq_restore(irq_state);
    return fail;
}

#endif
