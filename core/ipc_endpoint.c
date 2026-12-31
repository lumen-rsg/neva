#include "ipc_endpoint.h"

#include "thread.h"

#include <stdint.h>

typedef struct {
    NevaObject base;
    uint32_t target_pid;
    uint32_t target_generation;
    int32_t target_sched_index;
} IpcEndpoint;

extern void* kmalloc(size_t size);
extern void kfree(void* ptr);

static void ipc_endpoint_destroy(NevaObject* obj) {
    kfree(obj);
}

static const char* ipc_endpoint_get_type(NevaObject* obj) {
    (void)obj;
    return "ipc_endpoint";
}

static uint64_t ipc_endpoint_rpc(NevaObject* obj, const NevaMessage* msg) {
    (void)obj;
    (void)msg;
    return (uint64_t)-1;
}

static const INevaObjectVTable ipc_endpoint_vtable = {
    .destroy = ipc_endpoint_destroy,
    .get_type = ipc_endpoint_get_type,
    .rpc = ipc_endpoint_rpc,
};

NevaObject* ipc_endpoint_create(uint32_t target_pid) {
    if (target_pid == 0) return NULL;

    uint32_t target_generation = 0;
    int32_t target_sched_index = -1;
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target || target->state >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        return NULL;
    }
    target_generation = target->service_process_generation;
    target_sched_index = target->sched_index;
    scheduler_thread_release(target);
#endif

    IpcEndpoint* endpoint = (IpcEndpoint*)kmalloc(sizeof(IpcEndpoint));
    if (!endpoint) return NULL;
    object_init_typed(&endpoint->base, &ipc_endpoint_vtable,
                      NEVA_OBJECT_IPC_ENDPOINT);
    endpoint->target_pid = target_pid;
    endpoint->target_generation = target_generation;
    endpoint->target_sched_index = target_sched_index;
    return &endpoint->base;
}

NevaThread* ipc_endpoint_resolve(NevaThread* caller,
                                 neva_handle_t endpoint_handle) {
    NevaObject* obj = process_handle_acquire_typed(
        caller, endpoint_handle, HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_IPC_ENDPOINT, NULL);
    if (!obj) return NULL;

    IpcEndpoint* ep = (IpcEndpoint*)obj;
    uint32_t target_pid = ep->target_pid;
    uint32_t target_generation = ep->target_generation;
    int32_t sched_idx = ep->target_sched_index;
    object_release(obj);

    // O(1) direct index lookup via cached scheduler slot before O(T) fallback.
    if (sched_idx >= 0 && sched_idx < NEVA_MAX_THREADS) {
        NevaThread* target = scheduler_get_thread(sched_idx);
        if (target) {
            if (target->id == target_pid
                && target->service_process_generation == target_generation
                && target->state < THREAD_DYING) {
                return target;
            }
            scheduler_thread_release(target);
        }
    }

    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target) return NULL;
    if (target->service_process_generation != target_generation) {
        scheduler_thread_release(target);
        return NULL;
    }
    return target;
}
