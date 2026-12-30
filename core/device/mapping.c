#include "device_internal.h"
#include "handle.h"
#include "mmu.h"
#include "thread.h"
#include "user_access.h"
#include "vm_object.h"

extern NevaThread* scheduler_get_thread(int idx);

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
    if (!device) return 0;
    uint8_t present = __atomic_load_n(&device->present, __ATOMIC_ACQUIRE);
    uint32_t current = __atomic_load_n(&device->reset_generation,
                                       __ATOMIC_ACQUIRE);
    return present && generation == current;
}

int device_track_owner_domain_locked(NevaDeviceObject* device,
                                     NevaObject* domain) {
    if (!device || !domain) return 0;
    int free_slot = -1;
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain) {
            if (device->owner_domain_refs[i] == UINT32_MAX) return -1;
            device->owner_domain_refs[i]++;
            device->owner_domain_retired[i] = 0;
            return 0;
        }
        if (!device->owner_domains[i] && free_slot < 0) free_slot = (int)i;
    }
    if (free_slot < 0) return -1;
    device->owner_domains[free_slot] = domain;
    device->owner_domain_refs[free_slot] = 1U;
    device->owner_domain_retired[free_slot] = 0;
    return 0;
}

void device_untrack_owner_domain(NevaDeviceObject* device,
                                 NevaObject* domain) {
    if (!device || !domain) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain) {
            if (device->owner_domain_refs[i] > 1U) {
                device->owner_domain_refs[i]--;
            } else {
                device->owner_domains[i] = NULL;
                device->owner_domain_refs[i] = 0;
                device->owner_domain_retired[i] = 0;
            }
            break;
        }
    }
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);
}

int device_owner_domain_active_locked(const NevaDeviceObject* device,
                                      const NevaObject* domain) {
    if (!device || !domain) return 0;
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain
            && device->owner_domain_refs[i] > 0U
            && !device->owner_domain_retired[i]) {
            return 1;
        }
    }
    return 0;
}

void device_owner_domain_mark_retired_locked(NevaDeviceObject* device,
                                             const NevaObject* domain) {
    if (!device || !domain) return;
    for (uint32_t i = 0; i < DEVICE_OWNER_DOMAIN_MAX; i++) {
        if (device->owner_domains[i] == domain) {
            device->owner_domain_retired[i] = 1U;
            break;
        }
    }
}

static int vmo_belongs_to_device(const VmObject* vmo,
                                 const NevaDeviceObject* device) {
    if (!vmo || !device) return 0;
    if ((vmo->flags & VM_OBJECT_FLAG_DEVICE_APERTURE) == 0) return 0;
    if (!vmo->device_owner
        || vmo->device_owner->type != NEVA_OBJECT_MMIO_REGION) {
        return 0;
    }
    const NevaMmioObject* region = (const NevaMmioObject*)vmo->device_owner;
    return region->device == device;
}

static void revoke_aperture_vmo(VmObject* vmo) {
    if (!vmo) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&vmo->lock);
    vmo->size_bytes = 0;
    spinlock_release(&vmo->lock);
    spinlock_irq_restore(irq_state);
}

void device_retire_mappings(NevaDeviceObject* device) {
    if (!device) return;

    // Pass 1: Neutralize every device-aperture VMO belonging to this device
    // (both handle-referenced and VMA-mapped) by zeroing size_bytes under
    // vmo->lock so no concurrent page fault or mmap can repopulate PTEs.
    for (int index = 0; index < NEVA_MAX_THREADS; index++) {
        NevaThread* thread = scheduler_get_thread(index);
        if (!thread) continue;

        NevaThread* leader = thread_process_leader(thread);
        if (leader == thread && thread->handles) {
            for (uint32_t slot = 1U; slot < PROCESS_MAX_HANDLES; slot++) {
                NevaObject* raw = __atomic_load_n(
                    &thread->handles[slot].obj, __ATOMIC_RELAXED);
                if (!raw) continue;
                uint32_t gen = __atomic_load_n(
                    &thread->handles[slot].generation, __ATOMIC_RELAXED);
                neva_handle_t token = (gen << 9U) | slot;
                NevaObject* pinned = process_handle_acquire_typed(
                    thread, token, 0U, NEVA_OBJECT_VM_OBJECT, NULL);
                if (!pinned) continue;
                VmObject* vmo = (VmObject*)pinned;
                if (vmo_belongs_to_device(vmo, device)) {
                    revoke_aperture_vmo(vmo);
                }
                object_release(pinned);
            }
        }

        AddressSpace* as = thread->address_space;
        if (as && vm_address_pin(&as->vm) == NEVA_STATUS_OK) {
            VmObject* matched[16];
            uint32_t matched_count = 0;
            uint64_t irq_state = vm_address_lock(&as->vm);
            for (const VmArea* area = as->vm.areas.head;
                 area; area = area->next) {
                if (area->kind != VM_AREA_VM_OBJECT || !area->object) continue;
                VmObject* vmo = (VmObject*)area->object;
                if (!vmo_belongs_to_device(vmo, device)) continue;
                if (matched_count < 16U) {
                    matched[matched_count++] =
                        (VmObject*)object_acquire(&vmo->base);
                }
            }
            vm_address_unlock(&as->vm, irq_state);
            for (uint32_t m = 0; m < matched_count; m++) {
                if (matched[m]) {
                    revoke_aperture_vmo(matched[m]);
                    object_release(&matched[m]->base);
                }
            }
            vm_address_unpin(&as->vm);
        }
        scheduler_thread_release(thread);
    }

    // Pass 2: Synchronously unmap every direct/trapped MMIO mapping and every
    // device-aperture VMO PTE across all address spaces, with TLB shootdown.
    for (int index = 0; index < NEVA_MAX_THREADS; index++) {
        NevaThread* thread = scheduler_get_thread(index);
        if (!thread) continue;

        for (;;) {
            NevaObject* target = NULL;
            for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
                NevaObject* obj = thread->device_mappings[i].object;
                if (!obj || obj->type != NEVA_OBJECT_MMIO_REGION) continue;
                const NevaMmioObject* region = (const NevaMmioObject*)obj;
                if (region->device == device) {
                    target = obj;
                    break;
                }
            }
            if (!target
                || device_unmap_resource(thread, target) != NEVA_STATUS_OK) {
                break;
            }
        }

        AddressSpace* as = thread->address_space;
        if (as && vm_address_pin(&as->vm) == NEVA_STATUS_OK) {
            int unmapped_any = 0;
            uint64_t irq_state = vm_address_lock(&as->vm);
            for (const VmArea* area = as->vm.areas.head;
                 area; area = area->next) {
                if (area->kind != VM_AREA_VM_OBJECT || !area->object) continue;
                const VmObject* vmo = (const VmObject*)area->object;
                if (!vmo_belongs_to_device(vmo, device)) continue;
                int area_unmapped = 0;
                for (uintptr_t va = area->start;
                     va < area->end; va += USER_PAGE_SIZE) {
                    if (mmu_get_physical(as, va) != 0) {
                        (void)mmu_unmap_page(as, va);
                        area_unmapped = 1;
                    }
                }
                if (area_unmapped) {
                    mmu_prune_empty_user_tables(as, area->start, area->end);
                    unmapped_any = 1;
                }
            }
            if (unmapped_any) {
                mmu_tlb_invalidate_address_space(as);
            }
            vm_address_unlock(&as->vm, irq_state);
            vm_address_unpin(&as->vm);
        }
        scheduler_thread_release(thread);
    }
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
        mmu_tlb_invalidate_address_space(address_space);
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
