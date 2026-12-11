#include "ipc_buffer.h"
#include "mmu.h"
#include "pmm.h"
#include "thread.h"
#include "spinlock.h"

static SpinLock g_ipc_rendezvous_lock = { 0 };

uint64_t ipc_rendezvous_lock(void) {
    return spinlock_acquire_irqsave(&g_ipc_rendezvous_lock);
}

void ipc_rendezvous_release(void) {
    spinlock_release(&g_ipc_rendezvous_lock);
}

void ipc_rendezvous_unlock(uint64_t irq_state) {
    ipc_rendezvous_release();
    spinlock_irq_restore(irq_state);
}

uintptr_t ipc_buffer_allocate(void) {
    uintptr_t paddr = pmm_alloc_user_page();
    if (paddr != 0) (void)pmm_frame_set_kind(paddr, PMM_FRAME_IPC);
    return paddr;
}

void ipc_buffer_release(uintptr_t paddr) {
    if (paddr != 0) (void)pmm_frame_release(paddr);
}

void ipc_window_unmap(NevaThread* receiver) {
    if (!receiver || receiver->ipc_window_paddr == 0) return;
    if (receiver->address_space) {
        AddressSpace* as = receiver->address_space;
        if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return;
        uint64_t irq_state = vm_address_lock(&as->vm);
        const VmArea* area = vm_area_find(&as->vm.areas, USER_IPCBUF_BASE);
        if (!area || area->kind != VM_AREA_IPC_WINDOW
            || area->owner_id != VM_OWNER_IPC_WINDOW) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return;
        }
        (void)mmu_unmap_page(as, USER_IPCBUF_BASE);
        vm_quota_pin_release(&as->vm, 1);
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
    }
    receiver->ipc_window_paddr = 0;
    receiver->ipc_window_len = 0;
}

int ipc_window_map(NevaThread* receiver, uintptr_t paddr, uint32_t length) {
    if (!receiver || !receiver->address_space || paddr == 0
        || length > MMU_PAGE_SIZE) {
        return -1;
    }

    AddressSpace* as = receiver->address_space;
    if (vm_address_pin(&as->vm) != NEVA_STATUS_OK) return -1;
    uint64_t irq_state = vm_address_lock(&as->vm);

    const VmArea* area = vm_area_find(&as->vm.areas, USER_IPCBUF_BASE);
    if (receiver->ipc_window_paddr != 0) {
        if (!area || area->kind != VM_AREA_IPC_WINDOW
            || area->owner_id != VM_OWNER_IPC_WINDOW) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return -1;
        }
        (void)mmu_unmap_page(as, USER_IPCBUF_BASE);
        vm_quota_pin_release(&as->vm, 1);
        receiver->ipc_window_paddr = 0;
        receiver->ipc_window_len = 0;
    }

    int inserted = 0;
    if (!area) {
        VmAreaSpec spec = {
            .start = USER_IPCBUF_BASE,
            .end = USER_IPCBUF_BASE + USER_PAGE_SIZE,
            .prot = VM_PROT_READ | VM_PROT_WRITE,
            .max_prot = VM_PROT_READ | VM_PROT_WRITE,
            .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
            .attributes = VM_AREA_LOCKED | VM_AREA_RESERVED,
            .kind = VM_AREA_IPC_WINDOW,
            .owner_id = VM_OWNER_IPC_WINDOW,
        };
        if (vm_area_insert(&as->vm.areas, &spec) != NEVA_STATUS_OK) {
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
            return -1;
        }
        inserted = 1;
    } else if (area->kind != VM_AREA_IPC_WINDOW
               || area->owner_id != VM_OWNER_IPC_WINDOW) {
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }

    NevaStatus pin_status = vm_quota_pin_acquire(&as->vm, 1);
    if (pin_status != NEVA_STATUS_OK
        || mmu_map_page(as, USER_IPCBUF_BASE, paddr, PTE_USER_IPC_RW) < 0) {
        if (pin_status == NEVA_STATUS_OK) vm_quota_pin_release(&as->vm, 1);
        if (inserted != 0) {
            (void)vm_area_remove_owned(
                &as->vm.areas, USER_IPCBUF_BASE,
                USER_IPCBUF_BASE + USER_PAGE_SIZE, VM_AREA_IPC_WINDOW,
                VM_OWNER_IPC_WINDOW);
        }
        vm_address_unlock(&as->vm, irq_state);
        vm_address_unpin(&as->vm);
        return -1;
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    receiver->ipc_window_paddr = paddr;
    receiver->ipc_window_len = length;
    return 0;
}

void ipc_buffer_cleanup_thread(NevaThread* thread) {
    if (!thread) return;
    ipc_window_unmap(thread);
    if (thread->ipc_buf_paddr != 0) {
        ipc_buffer_release(thread->ipc_buf_paddr);
        thread->ipc_buf_paddr = 0;
    }
    thread->ipc_buf_len = 0;
    thread->ipc_buf_caller_va = 0;
    for (int slot = 0; slot < IPC_ASYNC_SLOTS; slot++) {
        if (thread->async_slots[slot].buf_paddr != 0) {
            ipc_buffer_release(thread->async_slots[slot].buf_paddr);
            thread->async_slots[slot].buf_paddr = 0;
        }
        thread->async_slots[slot].buf_len = 0;
    }
}
