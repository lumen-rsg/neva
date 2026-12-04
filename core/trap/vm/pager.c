#include "../trap_internal.h"
#include "frame_grant.h"
#include "handle.h"
#include "neva_abi.h"
#include "pager_object.h"
#include "pager_request.h"
#include "service_runtime.h"
#include "user_access.h"
#include "vm_object.h"
#include "vm_writeback.h"

void trap_sys_vmo_create_anonymous(TrapFrame* frame) {
    if (frame->x[1] > UINT32_MAX || frame->x[2] > UINT32_MAX
        || frame->x[3] != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    VmProt max_prot = (VmProt)frame->x[1];
    uint32_t flags = (uint32_t)frame->x[2];
    NevaStatus status = vm_object_validate_anonymous(
        frame->x[0], max_prot, flags);
    if (status != NEVA_STATUS_OK) {
        frame->x[0] = (uint64_t)(int64_t)status;
        return;
    }
    VmObject* object = vm_object_create_anonymous(
        frame->x[0], max_prot, flags);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT;
    if ((max_prot & VM_PROT_WRITE) != 0) rights |= HANDLE_RIGHT_WRITE;
    neva_handle_t handle = process_handle_register(
        scheduler_current_thread(), &object->base, rights);
    if (handle == NEVA_INVALID_HANDLE) {
        object->base.vtable->destroy(&object->base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    frame->x[0] = handle;
}

void trap_sys_pager_create(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if (frame->x[2] > UINT32_MAX || frame->x[3] != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    uint64_t cache_limit_pages = frame->x[1];
    uint32_t flags = (uint32_t)frame->x[2];
    NevaStatus status = pager_object_validate_create(
        cache_limit_pages, flags);
    if (status != NEVA_STATUS_OK) {
        frame->x[0] = (uint64_t)(int64_t)status;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* port = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_SERVICE_PORT, NULL);
    if (!port) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    uint32_t port_generation = 0;
    status = service_port_validate_pager_owner(
        port, current, &port_generation);
    if (status != NEVA_STATUS_OK) {
        object_release(port);
        frame->x[0] = (uint64_t)(int64_t)status;
        return;
    }
    PagerObject* pager = pager_object_create(
        port, (NevaObject*)current->service_domain,
        port_generation, cache_limit_pages);
    object_release(port);
    if (!pager) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    uint32_t rights = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN;
    neva_handle_t handle = process_handle_register(
        current, &pager->base, rights);
    if (handle == NEVA_INVALID_HANDLE) {
        pager->base.vtable->destroy(&pager->base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    frame->x[0] = handle;
}

void trap_sys_vmo_create_pager(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if (frame->x[2] != sizeof(NevaPagerVmObjectCreateV1)
        || frame->x[3] != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* base = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PAGER, NULL);
    if (!base) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaPagerVmObjectCreateV1 request;
    if (copy_from_user(current->address_space, &request,
                       (uintptr_t)frame->x[1], sizeof(request)) < 0) {
        object_release(base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_FAULT;
        return;
    }
    NevaStatus status = NEVA_STATUS_OK;
    VmObject* object = vm_object_create_pager(
        (PagerObject*)base, &request, &status);
    object_release(base);
    if (!object) {
        frame->x[0] = (uint64_t)(int64_t)status;
        return;
    }
    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_RPC
        | HANDLE_RIGHT_TRANSFER | HANDLE_RIGHT_INSPECT
        | HANDLE_RIGHT_ADMIN;
    if ((object->max_prot & VM_PROT_WRITE) != 0) {
        rights |= HANDLE_RIGHT_WRITE;
    }
    if ((object->max_prot & VM_PROT_EXEC) != 0) {
        rights |= HANDLE_RIGHT_EXECUTE_MAP;
    }
    neva_handle_t handle = process_handle_register(
        current, &object->base, rights);
    if (handle == NEVA_INVALID_HANDLE) {
        object->base.vtable->destroy(&object->base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
        return;
    }
    frame->x[0] = handle;
}

void trap_sys_pager_supply(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX || frame->x[2] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if (frame->x[3] > USER_PAGE_SIZE) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* pager_base = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PAGER, NULL);
    NevaObject* grant_base = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[2], HANDLE_RIGHT_WRITE,
        NEVA_OBJECT_FRAME_GRANT, NULL);
    if (!pager_base || !grant_base) {
        object_release(grant_base);
        object_release(pager_base);
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    neva_handle_t grant_handle = (neva_handle_t)frame->x[2];
    NevaStatus status = pager_request_complete_supply(
        (PagerObject*)pager_base, frame->x[1],
        (FrameGrant*)grant_base, frame->x[3], current);
    object_release(grant_base);
    object_release(pager_base);
    if (status == NEVA_STATUS_OK) {
        (void)process_handle_release(current, grant_handle);
    }
    frame->x[0] = (uint64_t)(int64_t)status;
}

void trap_sys_pager_fail(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if (frame->x[3] != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* base = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PAGER, NULL);
    if (!base) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaStatus status = pager_request_complete_failure(
        (PagerObject*)base, frame->x[1],
        (NevaStatus)(int64_t)frame->x[2], current);
    object_release(base);
    frame->x[0] = (uint64_t)(int64_t)status;
}

void trap_sys_vmo_invalidate(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    if (frame->x[5] != PAGER_INVALIDATE_DISCARD_CLEAN
        && frame->x[5] != PAGER_INVALIDATE_TRUNCATE) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    if (frame->x[5] == PAGER_INVALIDATE_DISCARD_CLEAN
        && frame->x[3] != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaObject* base = process_handle_acquire_typed(
        scheduler_current_thread(), (neva_handle_t)frame->x[0],
        HANDLE_RIGHT_ADMIN, NEVA_OBJECT_VM_OBJECT, NULL);
    if (!base) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    uint64_t evicted_pages = 0;
    NevaStatus status = frame->x[5]
            == PAGER_INVALIDATE_DISCARD_CLEAN
        ? vm_object_invalidate_clean(
              (VmObject*)base, frame->x[1], frame->x[2], frame->x[4],
              &evicted_pages)
        : vm_object_truncate(
              (VmObject*)base, frame->x[1], frame->x[2], frame->x[3],
              frame->x[4], &evicted_pages);
    object_release(base);
    frame->x[0] = (uint64_t)(int64_t)status;
}

void trap_sys_pager_mark_clean(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaStatus completion = (NevaStatus)(int64_t)frame->x[4];
    if (completion != NEVA_STATUS_OK
        && completion != NEVA_STATUS_IO) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    NevaThread* current = scheduler_current_thread();
    NevaObject* base = process_handle_acquire_typed(
        current, (neva_handle_t)frame->x[0], HANDLE_RIGHT_ADMIN,
        NEVA_OBJECT_PAGER, NULL);
    if (!base) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE;
        return;
    }
    NevaStatus status = pager_writeback_complete(
        (PagerObject*)base, frame->x[1], frame->x[2], frame->x[3],
        frame->x[5], completion, current);
    object_release(base);
    frame->x[0] = (uint64_t)(int64_t)status;
}
