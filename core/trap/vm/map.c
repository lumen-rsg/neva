#include "../trap_internal.h"
#include "handle.h"
#include "neva_abi.h"
#include "pager.h"
#include "shm.h"
#include "sys_vm.h"
#include "vm_writeback.h"

void trap_sys_sbrk(TrapFrame* frame) {
    frame->x[0] = sys_vm_sbrk(scheduler_current_thread(),
                              (int64_t)frame->x[0]);
}

void trap_sys_mmap(TrapFrame* frame) {
    if (frame->x[2] > UINT32_MAX || frame->x[3] > UINT32_MAX
        || frame->x[4] > UINT32_MAX) {
        frame->x[0] = frame->x[4] > UINT32_MAX
            ? (uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE
            : (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    int64_t result = sys_vm_mmap(
        scheduler_current_thread(), (uintptr_t)frame->x[0],
        (size_t)frame->x[1], (VmProt)frame->x[2],
        (uint32_t)frame->x[3], (uint32_t)frame->x[4], frame->x[5]);
    frame->x[0] = (uint64_t)result;
}

void trap_sys_munmap(TrapFrame* frame) {
    frame->x[0] = (uint64_t)(int64_t)sys_vm_munmap(
        scheduler_current_thread(), (uintptr_t)frame->x[0],
        (size_t)frame->x[1]);
}

void trap_sys_mprotect(TrapFrame* frame) {
    if (frame->x[2] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    frame->x[0] = (uint64_t)(int64_t)sys_vm_mprotect(
        scheduler_current_thread(), (uintptr_t)frame->x[0],
        (size_t)frame->x[1], (VmProt)frame->x[2]);
}

void trap_sys_madvise(TrapFrame* frame) {
    if (frame->x[2] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    frame->x[0] = (uint64_t)(int64_t)sys_vm_madvise(
        scheduler_current_thread(), (uintptr_t)frame->x[0],
        (size_t)frame->x[1], (uint32_t)frame->x[2]);
}

void trap_sys_mremap(TrapFrame* frame) {
    if (frame->x[3] > UINT32_MAX) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return;
    }
    int64_t result = sys_vm_mremap(
        scheduler_current_thread(), (uintptr_t)frame->x[0],
        (size_t)frame->x[1], (size_t)frame->x[2],
        (uint32_t)frame->x[3], (uintptr_t)frame->x[4]);
    frame->x[0] = (uint64_t)result;
}

TrapSyscallResult trap_sys_msync(TrapFrame* frame) {
    if (frame->x[2] > UINT32_MAX
        || ((uint32_t)frame->x[2] & ~NEVA_MSYNC_FLAGS_MASK) != 0) {
        frame->x[0] = (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
        return trap_syscall_continue();
    }
    uint32_t flags = (uint32_t)frame->x[2];
    NevaThread* current = scheduler_current_thread();
    NevaStatus status;
    int blocked = 0;
    if (flags == NEVA_MSYNC_ASYNC) {
        status = vm_writeback_async(
            current, (uintptr_t)frame->x[0], frame->x[1],
            flags, frame->x[3]);
    } else {
        status = vm_writeback_sync(
            current, (uintptr_t)frame->x[0], frame->x[1],
            flags, frame->x[3], frame, &blocked);
    }
    if (blocked) return trap_syscall_switch(scheduler_switch((uint64_t)frame));
    frame->x[0] = (uint64_t)(int64_t)status;
    return trap_syscall_continue();
}

void trap_sys_shm_create(TrapFrame* frame) {
    size_t size = (size_t)frame->x[0];
    (void)frame->x[1]; // flags (currently unused)
    NevaThread* current = scheduler_current_thread();

    ShmRegion* shm = shm_create(size);
    if (!shm) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    neva_handle_t h = process_handle_register(current, &shm->base,
                                              HANDLE_RIGHT_ALL);
    if (h == NEVA_INVALID_HANDLE) {
        if (shm->base.vtable->destroy)
            shm->base.vtable->destroy(&shm->base);
        frame->x[0] = (uint64_t)-1;
        return;
    }
    frame->x[0] = (uint64_t)h;
}

void trap_sys_shm_map(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t handle = (neva_handle_t)frame->x[0];
    (void)frame->x[1]; // vaddr_hint (currently unused, auto-assign)
    NevaThread* current = scheduler_current_thread();

    uint32_t rights = 0;
    NevaObject* obj = process_handle_acquire_typed(
        current, handle, HANDLE_RIGHT_READ, NEVA_OBJECT_SHM, &rights);
    if (!obj) {
        frame->x[0] = (uint64_t)-1;
        return;
    }

    ShmRegion* shm = (ShmRegion*)obj;
    uintptr_t vaddr = shm_map(current, shm, handle, rights);
    object_release(obj);
    frame->x[0] = (uint64_t)vaddr;
}

void trap_sys_shm_unmap(TrapFrame* frame) {
    if (frame->x[0] > UINT32_MAX) {
        frame->x[0] = (uint64_t)-1;
        return;
    }
    neva_handle_t handle = (neva_handle_t)frame->x[0];
    NevaThread* current = scheduler_current_thread();

    int rc = shm_unmap(current, handle);
    if (rc == 0) {
        rc = process_handle_release(current, handle);
    }
    frame->x[0] = (uint64_t)rc;
}
