//
// Created by cv2 on 27.03.2026.
//

#include <stddef.h>

#include "object.h"
#include "thread.h"
#include "cpulocal.h"
#include "debug.h"
#include "system.h"
#include "user_access.h"
#include "process_authority.h"
#include "input.h"
#include "vm_failure.h"
#include "mmu.h"
#include "timekeeping.h"
#include "audit_metrics.h"
#include "prng.h"
#include <stdint.h>

// Process info entry: 24 bytes
typedef struct {
    uint32_t pid;
    uint32_t state;
    uint32_t parent_pid;
    uint32_t uid;
    uint32_t gid;
    uint32_t _pad;
} ProcInfoEntry;

static int system_copy_to_caller(const NevaMessage* msg, uintptr_t destination,
                                 const void* source, size_t size) {
    return copy_to_rpc(msg, destination, source, size);
}

static uint64_t system_rpc(NevaObject* self, const NevaMessage* msg) {
    (void)self;
#ifdef NEVA_VM_FAILURE_TEST
    if (msg->method == SYSTEM_RPC_VM_FAILURE_ARM) {
        if (!msg->caller) return (uint64_t)-1;
        return (uint64_t)(int64_t)vm_failure_test_arm(
            msg->caller->id, (VmFailureKind)msg->arg0,
            (uint32_t)msg->arg1);
    }
    if (msg->method == SYSTEM_RPC_VM_FAILURE_STATE) {
        if (!msg->caller) return (uint64_t)-1;
        return vm_failure_test_remaining(msg->caller->id);
    }
    if (msg->method == SYSTEM_RPC_VM_PAGE_STATE) {
        if (!msg->caller || !msg->caller->address_space) return 0;
        return mmu_user_page_state(msg->caller->address_space,
                                   (uintptr_t)msg->arg0);
    }
#endif
    if (msg->method == SYSTEM_RPC_GET_CPU_ID) {
        return cpulocal_get()->cpu_id;
    }
    if (msg->method == SYSTEM_RPC_UPTIME) {
        extern uint64_t scheduler_uptime_ms(void);
        return scheduler_uptime_ms();
    }
    if (msg->method == SYSTEM_RPC_PROC_LIST) {
        NevaThread* caller = msg->caller;
        if (!caller) return (uint64_t)-1;
        uintptr_t user_buf = (uintptr_t)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        if (buf_size < sizeof(ProcInfoEntry)) return 0;

        ProcInfoEntry entries[32];
        size_t max_entries = buf_size / sizeof(ProcInfoEntry);
        size_t total_count = 0;
        size_t batch_count = 0;
        extern NevaThread* scheduler_get_thread(int idx);
        for (uint32_t i = 0;
             i < NEVA_MAX_THREADS && total_count < max_entries; i++) {
            NevaThread* t = scheduler_get_thread(i);
            if (!t) continue;
            if (!process_may_inspect(caller, t)) {
                scheduler_thread_release(t);
                continue;
            }

            ProcInfoEntry* entry = &entries[batch_count];
            entry->pid = t->id;
            entry->state = (uint32_t)t->state;
            entry->parent_pid = t->parent_pid;
            entry->uid = (uint32_t)t->euid;
            entry->gid = (uint32_t)t->egid;
            entry->_pad = 0;
            batch_count++;
            total_count++;
            scheduler_thread_release(t);
            if (batch_count == 32) {
                uintptr_t dst = user_buf + (total_count - batch_count) * sizeof(ProcInfoEntry);
                if (system_copy_to_caller(msg, dst, entries,
                                          batch_count * sizeof(ProcInfoEntry)) < 0) {
                    return (uint64_t)-1;
                }
                batch_count = 0;
            }
        }
        if (batch_count > 0) {
            uintptr_t dst = user_buf + (total_count - batch_count) * sizeof(ProcInfoEntry);
            if (system_copy_to_caller(msg, dst, entries,
                                      batch_count * sizeof(ProcInfoEntry)) < 0) {
                return (uint64_t)-1;
            }
        }
        return (uint64_t)total_count;
    }
    if (msg->method == SYSTEM_RPC_MEM_INFO) {
        extern size_t kmalloc_get_used(void);
        extern size_t kmalloc_get_size(void);
        extern size_t pmm_free_count(void);
        extern size_t pmm_total_count(void);

        uint64_t info[4];
        info[0] = (uint64_t)kmalloc_get_used();
        info[1] = (uint64_t)kmalloc_get_size();
        info[2] = (uint64_t)pmm_free_count();
        info[3] = (uint64_t)pmm_total_count();

        if (system_copy_to_caller(msg, (uintptr_t)msg->arg0,
                                  info, sizeof(info)) < 0) {
            return (uint64_t)-1;
        }
        return 4;
    }
    if (msg->method == SYSTEM_RPC_INPUT_STATS) {
        // B7 moved normal-runtime input accounting into the EL0 compositor
        // driver. Retain the legacy pointer-free shape without reaching into a
        // kernel input implementation that is no longer in the boot image.
        InputDiagnostics diagnostics = { 0 };
        if (system_copy_to_caller(msg, (uintptr_t)msg->arg0,
                                  &diagnostics, sizeof(diagnostics)) < 0) {
            return (uint64_t)-1;
        }
        return INPUT_DIAGNOSTICS_WORDS;
    }
    if (msg->method == SYSTEM_RPC_RANDOM) {
        extern uint64_t prng_next(void);
        return prng_next();
    }
    if (msg->method == SYSTEM_RPC_COUNTER_FREQUENCY) {
        return timekeeping_frequency();
    }
    if (msg->method == SYSTEM_RPC_COUNTER_TICKS) {
        return timekeeping_monotonic_ticks();
    }
    if (msg->method == SYSTEM_RPC_ITEM_C_DIAGNOSTICS) {
        if (msg->arg1 != sizeof(NevaItemCDiagnosticsV1) || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaItemCDiagnosticsV1 diagnostics;
        audit_metrics_snapshot(&diagnostics);
        return system_copy_to_caller(
                   msg, (uintptr_t)msg->arg0,
                   &diagnostics, sizeof(diagnostics)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (msg->method == SYSTEM_RPC_ENTROPY) {
        if (msg->arg2 != 0 || msg->arg1 > NEVA_SYSTEM_ENTROPY_MAX) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        size_t len = (size_t)msg->arg1;
        if (len == 0) return 0;
        uint8_t buf[NEVA_SYSTEM_ENTROPY_MAX];
        if (prng_fill_bytes(buf, len) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_IO;
        }
        int copied = system_copy_to_caller(msg, (uintptr_t)msg->arg0, buf, len);
        for (volatile size_t i = 0; i < len; i++) {
            ((volatile uint8_t*)buf)[i] = 0;
        }
        return copied == 0 ? (uint64_t)len : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }
    if (msg->method == SYSTEM_RPC_ENTROPY_STATUS) {
        if (msg->arg0 != 0 || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        return (uint64_t)prng_entropy_status();
    }

    if (msg->method == SYSTEM_RPC_REALTIME_NS) {
        if (msg->arg0 != 0 || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        return timekeeping_realtime_ns();
    }

    if (msg->method == SYSTEM_RPC_RTC_STATUS) {
        if (msg->arg0 != 0 || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint64_t flags = 0;
        if (timekeeping_realtime_valid()) {
            flags |= NEVA_RTC_STATUS_READY | NEVA_RTC_STATUS_HW_RTC;
        }
        return flags;
    }
    return (uint64_t)-1;
}

static const INevaObjectVTable system_vtable = {
    .rpc = system_rpc,
    .get_type = NULL, .destroy = NULL
};

static NevaObject global_system_obj;

NevaObject* system_init(void) {
    object_init_typed(&global_system_obj, &system_vtable,
                      NEVA_OBJECT_SYSTEM);
    return &global_system_obj;
}
