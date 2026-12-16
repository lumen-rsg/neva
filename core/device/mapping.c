#include "device_internal.h"
#include "mmu.h"
#include "user_access.h"

uint64_t device_allocate_identity(uint64_t* next) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_device_identity_lock);
    uint64_t identity = (*next)++;
    if (identity == 0) identity = (*next)++;
    spinlock_release(&g_device_identity_lock);
    spinlock_irq_restore(irq_state);
    return identity;
}

int device_generation_current(const NevaDeviceObject* device,
                              uint32_t generation) {
    return device && device->present
        && generation == device->reset_generation;
}

int device_reset_transport(NevaDeviceObject* device) {
    return (device && device->quiesce)
        ? device->quiesce(device->transport_context) : -1;
}

static int exact_message(const NevaMessage* message, size_t size) {
    return message && message->arg1 == size;
}

NevaStatus device_copy_request(const NevaMessage* message, void* request,
                               size_t size) {
    return exact_message(message, size)
            && copy_from_rpc(message, request, (uintptr_t)message->arg0, size) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_INVALID_ARGUMENT;
}

NevaStatus device_copy_result(const NevaMessage* message, const void* result,
                              size_t size) {
    if (!exact_message(message, size)) return NEVA_STATUS_INVALID_ARGUMENT;
    return copy_to_rpc(message, (uintptr_t)message->arg0, result, size) == 0
        ? NEVA_STATUS_OK : NEVA_STATUS_FAULT;
}

int device_reserve_mapping_slot(NevaThread* thread) {
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (!thread->device_mappings[i].object) return (int)i;
    }
    return -1;
}

uintptr_t device_map_resource(NevaThread* thread, NevaObject* object,
                              uint64_t owner_id, uintptr_t physical_base,
                              uint32_t page_count, uint64_t pte_flags,
                              VmProt protection) {
    if (!thread || !thread->address_space || !object || page_count == 0) return 0;
    int slot = device_reserve_mapping_slot(thread);
    if (slot < 0) return 0;
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) return 0;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    uintptr_t length = (uintptr_t)page_count * PAGE_SIZE;
    uintptr_t virtual_address = 0;
    if (vm_area_select_free_range(&address_space->vm.areas,
                                  USER_SHM_BASE, USER_SHM_TOP, length,
                                  VM_SEARCH_BOTTOM_UP, &virtual_address)
            != NEVA_STATUS_OK
        && vm_area_select_free_range(&address_space->vm.areas,
                                     USER_MMAP_BASE, USER_MMAP_TOP, length,
                                     VM_SEARCH_BOTTOM_UP, &virtual_address)
            != NEVA_STATUS_OK) {
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    NevaObject* retained = object_acquire(object);
    VmAreaSpec specification = {
        .start = virtual_address,
        .end = virtual_address + length,
        .prot = protection,
        .max_prot = protection,
        .map_flags = VM_MAP_SHARED | VM_MAP_DONTFORK,
        .attributes = VM_AREA_RESERVED,
        .kind = VM_AREA_DEVICE,
        .object = retained,
        .owner_id = owner_id,
    };
    if (!retained
        || vm_area_insert(&address_space->vm.areas, &specification)
               != NEVA_STATUS_OK) {
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    VmAreaRemoval rollback = { 0 };
    if (vm_area_remove_owned_prepare(
            &address_space->vm.areas, virtual_address,
            virtual_address + length, VM_AREA_DEVICE, owner_id,
            &rollback) != NEVA_STATUS_OK) {
        (void)vm_area_remove_owned(&address_space->vm.areas, virtual_address,
                                   virtual_address + length, VM_AREA_DEVICE,
                                   owner_id);
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    uint32_t mapped = 0;
    for (; mapped < page_count; mapped++) {
        if (mmu_map_page(address_space,
                         virtual_address + (uintptr_t)mapped * PAGE_SIZE,
                         physical_base + (uintptr_t)mapped * PAGE_SIZE,
                         pte_flags) != 0) {
            break;
        }
    }
    if (mapped != page_count) {
        for (uint32_t i = 0; i < mapped; i++) {
            (void)mmu_unmap_page(address_space,
                                 virtual_address + (uintptr_t)i * PAGE_SIZE);
        }
        mmu_prune_empty_user_tables(address_space, virtual_address,
                                    virtual_address + length);
        vm_area_remove_commit(&rollback);
        object_release(retained);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        return 0;
    }
    vm_area_remove_cancel(&rollback);
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    thread->device_mappings[slot].object = retained;
    thread->device_mappings[slot].vaddr = virtual_address;
    thread->device_mappings[slot].page_count = page_count;
    thread->device_mappings[slot].owner_id = owner_id;
    thread->device_mapping_count++;
    return virtual_address;
}

NevaStatus device_unmap_resource(NevaThread* thread, NevaObject* object) {
    if (!thread || !thread->address_space || !object) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    int slot = -1;
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (thread->device_mappings[i].object == object) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) return NEVA_STATUS_NOT_FOUND;
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) {
        return NEVA_STATUS_BAD_STATE;
    }
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    uintptr_t start = thread->device_mappings[slot].vaddr;
    uintptr_t end = start
        + (uintptr_t)thread->device_mappings[slot].page_count * PAGE_SIZE;
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_owned_prepare(
        &address_space->vm.areas, start, end, VM_AREA_DEVICE,
        thread->device_mappings[slot].owner_id, &removal);
    if (status == NEVA_STATUS_OK) {
        for (uint32_t i = 0; i < thread->device_mappings[slot].page_count; i++) {
            (void)mmu_unmap_page(address_space,
                                 start + (uintptr_t)i * PAGE_SIZE);
        }
        mmu_prune_empty_user_tables(address_space, start, end);
        vm_area_remove_commit(&removal);
    }
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    if (status != NEVA_STATUS_OK) return status;
    NevaObject* retained = thread->device_mappings[slot].object;
    thread->device_mappings[slot].object = NULL;
    thread->device_mappings[slot].vaddr = 0;
    thread->device_mappings[slot].page_count = 0;
    thread->device_mappings[slot].owner_id = 0;
    if (thread->device_mapping_count > 0U) thread->device_mapping_count--;
    object_release(retained);
    return NEVA_STATUS_OK;
}

void device_resource_unmap_all(NevaThread* thread) {
    if (!thread) return;
    for (;;) {
        NevaObject* object = NULL;
        for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
            if (thread->device_mappings[i].object) {
                object = thread->device_mappings[i].object;
                break;
            }
        }
        if (!object || device_unmap_resource(thread, object) != NEVA_STATUS_OK) break;
    }
}
