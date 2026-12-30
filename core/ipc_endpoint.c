#include "ipc_endpoint.h"

#include "thread.h"

#include <stdint.h>

typedef struct {
    NevaObject base;
    uint32_t target_pid;
    uint32_t target_generation;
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
#if defined(__STDC_HOSTED__) && __STDC_HOSTED__ == 0
    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target || target->state >= THREAD_DYING) {
        if (target) scheduler_thread_release(target);
        return NULL;
    }
    target_generation = target->service_process_generation;
    scheduler_thread_release(target);
#endif

    IpcEndpoint* endpoint = (IpcEndpoint*)kmalloc(sizeof(IpcEndpoint));
    if (!endpoint) return NULL;
    object_init_typed(&endpoint->base, &ipc_endpoint_vtable,
                      NEVA_OBJECT_IPC_ENDPOINT);
    endpoint->target_pid = target_pid;
    endpoint->target_generation = target_generation;
    return &endpoint->base;
}

NevaThread* ipc_endpoint_resolve(NevaThread* caller,
                                 neva_handle_t endpoint_handle) {
    NevaObject* obj = process_handle_acquire_typed(
        caller, endpoint_handle, HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_IPC_ENDPOINT, NULL);
    if (!obj) return NULL;

    uint32_t target_pid = ((IpcEndpoint*)obj)->target_pid;
    uint32_t target_generation = ((IpcEndpoint*)obj)->target_generation;
    object_release(obj);
    NevaThread* target = scheduler_find_by_pid(target_pid);
    if (!target) return NULL;
    if (target->service_process_generation != target_generation) {
        scheduler_thread_release(target);
        return NULL;
    }
    return target;
}
