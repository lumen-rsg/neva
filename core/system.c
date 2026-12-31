//
// Created by cv2 on 27.03.2026.
//

#include <stddef.h>

#include "object.h"
#include "thread.h"
#include "cpulocal.h"
#include "debug.h"
#include "device_info.h"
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

static uint32_t g_system_reset_method;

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

            NevaCredSnapshot cred = thread_cred_snapshot(t);
            ProcInfoEntry* entry = &entries[batch_count];
            entry->pid = t->id;
            entry->state = (uint32_t)t->state;
            entry->parent_pid = t->parent_pid;
            entry->uid = (uint32_t)cred.euid;
            entry->gid = (uint32_t)cred.egid;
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
        // Normal-runtime input accounting lives in the EL0 compositor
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
    if (msg->method == SYSTEM_RPC_COUNTER_EPOCH) {
        return timekeeping_epoch_ticks();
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

    if (msg->method == SYSTEM_RPC_CPU_STATS) {
        if (msg->arg1 != sizeof(NevaCpuStatsV1) || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaCpuStatsV1 stats;
        scheduler_get_cpu_stats(&stats);
        return system_copy_to_caller(msg, (uintptr_t)msg->arg0, &stats, sizeof(stats)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }

    if (msg->method == SYSTEM_RPC_PROC_LIST_EX) {
        NevaThread* caller = msg->caller;
        if (!caller) return (uint64_t)-1;
        uintptr_t user_buf = (uintptr_t)msg->arg0;
        size_t buf_size = (size_t)msg->arg1;
        if (buf_size < sizeof(NevaProcInfoExV1)) return 0;

        NevaProcInfoExV1 entries[32];
        size_t max_entries = buf_size / sizeof(NevaProcInfoExV1);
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
            NevaCredSnapshot cred = thread_cred_snapshot(t);
            NevaProcInfoExV1* e = &entries[batch_count];
            e->pid = t->id;
            e->tgid = t->tgid;
            e->parent_pid = t->parent_pid;
            e->uid = (uint32_t)cred.euid;
            e->gid = (uint32_t)cred.egid;
            e->state = (uint32_t)t->state;
            if (t->address_space) {
                uint64_t res = __atomic_load_n(
                    &t->address_space->vm.quota.resident_pages, __ATOMIC_RELAXED);
                uint64_t comm_priv = __atomic_load_n(
                    &t->address_space->vm.quota.committed_private_pages, __ATOMIC_RELAXED);
                e->rss_pages = res;
                e->vsize_pages = res + comm_priv;
            } else {
                e->rss_pages = 0;
                e->vsize_pages = 0;
            }
            e->cpu_time_ns = __atomic_load_n(&t->cpu_time_ns, __ATOMIC_RELAXED);
            e->start_time_ns = t->start_time_ns;
            for (size_t c = 0; c < sizeof(e->comm); c++) {
                e->comm[c] = t->comm[c];
            }
            batch_count++;
            total_count++;
            scheduler_thread_release(t);
            if (batch_count == 32) {
                uintptr_t dst = user_buf + (total_count - batch_count) * sizeof(NevaProcInfoExV1);
                if (system_copy_to_caller(msg, dst, entries,
                                          batch_count * sizeof(NevaProcInfoExV1)) < 0) {
                    return (uint64_t)-1;
                }
                batch_count = 0;
            }
        }
        if (batch_count > 0) {
            uintptr_t dst = user_buf + (total_count - batch_count) * sizeof(NevaProcInfoExV1);
            if (system_copy_to_caller(msg, dst, entries,
                                      batch_count * sizeof(NevaProcInfoExV1)) < 0) {
                return (uint64_t)-1;
            }
        }
        return (uint64_t)total_count;
    }

    if (msg->method == SYSTEM_RPC_PROC_INFO_SINGLE) {
        NevaThread* caller = msg->caller;
        if (!caller || msg->arg1 != sizeof(NevaProcInfoSingleV1)
            || msg->arg2 > UINT32_MAX) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        NevaThread* target = NULL;
        int release_target = 0;
        if (msg->arg2 == 0U || (uint32_t)msg->arg2 == caller->id) {
            target = caller;
        } else {
            target = scheduler_find_by_pid((uint32_t)msg->arg2);
            if (!target) {
                return (uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND;
            }
            release_target = 1;
        }
        if (!process_may_inspect(caller, target)) {
            if (release_target) scheduler_thread_release(target);
            return (uint64_t)(int64_t)NEVA_STATUS_ACCESS_DENIED;
        }
        NevaCredSnapshot cred = thread_cred_snapshot(target);
        NevaProcInfoSingleV1 info = {
            .magic = NEVA_PROC_INFO_SINGLE_MAGIC,
            .version = NEVA_PROC_INFO_SINGLE_VERSION,
            .size = sizeof(info),
            .pid = target->id,
            .tgid = target->tgid,
            .parent_pid = target->parent_pid,
            .state = (uint32_t)target->state,
            .uid = (uint32_t)cred.uid,
            .gid = (uint32_t)cred.gid,
            .euid = (uint32_t)cred.euid,
            .egid = (uint32_t)cred.egid,
            .start_time_ns = target->start_time_ns,
        };
        if (release_target) scheduler_thread_release(target);
        return system_copy_to_caller(msg, (uintptr_t)msg->arg0,
                                     &info, sizeof(info)) == 0
            ? NEVA_STATUS_OK : (uint64_t)(int64_t)NEVA_STATUS_FAULT;
    }

    if (msg->method == SYSTEM_RPC_SET_COMM) {
        NevaThread* caller = msg->caller;
        if (!caller || msg->arg1 == 0 || msg->arg1 > 15U || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        char buf[16] = { 0 };
        size_t len = (size_t)msg->arg1;
        if (copy_from_rpc(msg, buf, (uintptr_t)msg->arg0, len) < 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        }
        for (size_t i = 0; i < len; i++) {
            caller->comm[i] = (buf[i] >= 0x20 && buf[i] <= 0x7E) ? buf[i] : '?';
        }
        for (size_t i = len; i < sizeof(caller->comm); i++) {
            caller->comm[i] = '\0';
        }
        return NEVA_STATUS_OK;
    }
    if (msg->method == SYSTEM_RPC_POWEROFF || msg->method == SYSTEM_RPC_REBOOT) {
        if (msg->arg0 != 0 || msg->arg1 != 0 || msg->arg2 != 0) {
            return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        }
        uint32_t reset_method = __atomic_load_n(&g_system_reset_method, __ATOMIC_ACQUIRE);
        if (msg->method == SYSTEM_RPC_REBOOT) {
            LOG_NOTICE0("system: reboot\n");
            (void)platform_system_reset(reset_method);
        } else {
            LOG_NOTICE0("system: poweroff\n");
            (void)platform_system_off(reset_method);
        }
        return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
    }
    return (uint64_t)-1;
}

static const INevaObjectVTable system_vtable = {
    .rpc = system_rpc,
    .get_type = NULL, .destroy = NULL
};

static NevaObject global_system_obj;

void system_set_reset_method(uint32_t reset_method) {
    __atomic_store_n(&g_system_reset_method, reset_method, __ATOMIC_RELEASE);
}

NevaObject* system_init(void) {
    object_init_typed(&global_system_obj, &system_vtable,
                      NEVA_OBJECT_SYSTEM);
    return &global_system_obj;
}
