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
    __atomic_store_n(&device->active_owner_count,
                     device->active_owner_count + 1U, __ATOMIC_RELEASE);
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
                if (device->active_owner_count > 0U) {
                    __atomic_store_n(&device->active_owner_count,
                                     device->active_owner_count - 1U,
                                     __ATOMIC_RELEASE);
                }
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

static int mmio_should_retire(const NevaMmioObject* region,
                              const NevaDeviceObject* device) {
    if (!region || !device || region->device != device) return 0;
    return !device_generation_current(device, region->reset_generation);
}

static int vmo_should_retire(const VmObject* vmo,
                             const NevaDeviceObject* device) {
    if (!vmo || !device) return 0;
    if ((vmo->flags & VM_OBJECT_FLAG_DEVICE_APERTURE) == 0) return 0;
    if (!vmo->device_owner
        || vmo->device_owner->type != NEVA_OBJECT_MMIO_REGION) {
        return 0;
    }
    const NevaMmioObject* region = (const NevaMmioObject*)vmo->device_owner;
    return mmio_should_retire(region, device);
}

int device_track_mmio_mapper(NevaDeviceObject* device,
                             uint32_t expected_generation, uint32_t pid) {
    if (!device || pid == 0U) return -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    if (!device->present || device->reset_generation != expected_generation) {
        spinlock_release(&device->lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }
    int free_slot = -1;
    int tracked = 0;
    for (uint32_t i = 0; i < DEVICE_MMIO_MAPPER_MAX; i++) {
        if (device->mmio_map_pids[i] == pid) {
            if (device->mmio_map_refs[i] < UINT32_MAX) {
                device->mmio_map_refs[i]++;
            } else {
                device->mmio_map_overflow = 1U;
            }
            tracked = 1;
            break;
        }
        if (device->mmio_map_pids[i] == 0U && free_slot < 0) free_slot = (int)i;
    }
    if (!tracked) {
        if (free_slot >= 0) {
            device->mmio_map_pids[free_slot] = pid;
            device->mmio_map_refs[free_slot] = 1U;
        } else {
            device->mmio_map_overflow = 1U;
        }
    }
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);
    return 0;
}

void device_untrack_mmio_mapper(NevaDeviceObject* device, uint32_t pid) {
    if (!device || pid == 0U) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    for (uint32_t i = 0; i < DEVICE_MMIO_MAPPER_MAX; i++) {
        if (device->mmio_map_pids[i] == pid) {
            if (device->mmio_map_refs[i] > 1U) {
                device->mmio_map_refs[i]--;
            } else {
                device->mmio_map_pids[i] = 0U;
                device->mmio_map_refs[i] = 0U;
            }
            break;
        }
    }
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);
}

int device_mark_aperture_vmo(NevaDeviceObject* device,
                             uint32_t expected_generation) {
    if (!device) return -1;
    uint64_t irq_state = spinlock_acquire_irqsave(&device->lock);
    int ok = device->present && device->reset_generation == expected_generation;
    if (ok) {
        device->aperture_vmo_created = 1U;
    }
    spinlock_release(&device->lock);
    spinlock_irq_restore(irq_state);
    return ok ? 0 : -1;
}

static NevaStatus revoke_aperture_vmo(VmObject* vmo) {
    if (!vmo) return NEVA_STATUS_OK;
    // Synchronously zap all mapped PTEs + TLBI shootdown across address spaces
    // (NI-SEC-P04 / SYS-05), and zero size_bytes as a fail-closed fallback.
    NevaStatus status = vm_object_revoke(vmo);
    uint64_t irq_state = spinlock_acquire_irqsave(&vmo->lock);
    __atomic_store_n(&vmo->revoked, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&vmo->size_bytes, 0, __ATOMIC_RELEASE);
    spinlock_release(&vmo->lock);
    spinlock_irq_restore(irq_state);
    return status;
}

static int device_reserve_mapping_slot_locked(const NevaThread* thread) {
    if (!thread) return -1;
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (!thread->device_mappings[i].object) return (int)i;
    }
    return -1;
}

static NevaStatus device_unmap_slot_locked(NevaThread* thread,
                                           AddressSpace* address_space,
                                           uint32_t slot,
                                           NevaObject** released_out) {
    if (released_out) *released_out = NULL;
    NevaObject* retained = thread->device_mappings[slot].object;
    if (!retained) return NEVA_STATUS_NOT_FOUND;
    uintptr_t start = thread->device_mappings[slot].vaddr;
    uint32_t page_count = thread->device_mappings[slot].page_count;
    uintptr_t end = start + (uintptr_t)page_count * PAGE_SIZE;
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_owned_prepare(
        &address_space->vm.areas, start, end, VM_AREA_DEVICE,
        thread->device_mappings[slot].owner_id, &removal);
    if (status != NEVA_STATUS_OK) return status;
    mmu_unmap_range(address_space, start, end);
    mmu_prune_empty_user_tables(address_space, start, end);
    vm_area_remove_commit(&removal);
    thread->device_mappings[slot].object = NULL;
    thread->device_mappings[slot].vaddr = 0;
    thread->device_mappings[slot].page_count = 0;
    thread->device_mappings[slot].owner_id = 0;
    if (thread->device_mapping_count > 0U) thread->device_mapping_count--;
    if (released_out) *released_out = retained;
    return NEVA_STATUS_OK;
}

static void retire_thread_mmio_mappings(NevaThread* thread,
                                        NevaDeviceObject* device,
                                        int fallback_vmo_unmap) {
    if (!thread) return;
    AddressSpace* as = thread->address_space;
    if (!as || vm_address_pin(&as->vm) != NEVA_STATUS_OK) return;

    NevaObject* to_release[DEVICE_MAPPING_MAX];
    uint32_t release_count = 0;
    int unmapped_any = 0;
    uint64_t irq_state = vm_address_lock(&as->vm);
    if (thread->device_mapping_count > 0U) {
        for (uint32_t slot = 0; slot < DEVICE_MAPPING_MAX; slot++) {
            NevaObject* obj = thread->device_mappings[slot].object;
            if (!obj || obj->type != NEVA_OBJECT_MMIO_REGION) continue;
            const NevaMmioObject* region = (const NevaMmioObject*)obj;
            if (!mmio_should_retire(region, device)) continue;
            NevaObject* released = NULL;
            if (device_unmap_slot_locked(thread, as, slot, &released)
                == NEVA_STATUS_OK) {
                unmapped_any = 1;
                if (released) to_release[release_count++] = released;
            }
        }
    }
    if (fallback_vmo_unmap) {
        for (const VmArea* area = as->vm.areas.head;
             area; area = area->next) {
            if (area->kind != VM_AREA_VM_OBJECT || !area->object) continue;
            const VmObject* vmo = (const VmObject*)area->object;
            if (!vmo_should_retire(vmo, device)) continue;
            mmu_unmap_range(as, area->start, area->end);
            mmu_prune_empty_user_tables(as, area->start, area->end);
            unmapped_any = 1;
        }
    }
    if (unmapped_any) {
        mmu_tlb_invalidate_address_space(as);
    }
    vm_address_unlock(&as->vm, irq_state);
    vm_address_unpin(&as->vm);
    for (uint32_t r = 0; r < release_count; r++) {
        if (to_release[r]->type == NEVA_OBJECT_MMIO_REGION) {
            const NevaMmioObject* region =
                (const NevaMmioObject*)to_release[r];
            device_untrack_mmio_mapper(region->device, thread->id);
        }
        object_release(to_release[r]);
    }
}

void device_retire_mappings(NevaDeviceObject* device) {
    if (!device) return;

    uint32_t pids[DEVICE_MMIO_MAPPER_MAX];
    uint32_t pid_count = 0U;
    uint8_t overflow = 0U;
    uint8_t has_aperture_vmo = 0U;
    uint64_t dev_irq = spinlock_acquire_irqsave(&device->lock);
    overflow = device->mmio_map_overflow;
    has_aperture_vmo = device->aperture_vmo_created;
    for (uint32_t i = 0; i < DEVICE_MMIO_MAPPER_MAX; i++) {
        if (device->mmio_map_pids[i] != 0U) {
            pids[pid_count++] = device->mmio_map_pids[i];
        }
    }
    spinlock_release(&device->lock);
    spinlock_irq_restore(dev_irq);

    // Fast path: no aperture VMOs were ever created for this device and no
    // mapper table overflow occurred — only retire the exact tracked PIDs!
    if (!has_aperture_vmo && !overflow) {
        int missed_pid = 0;
        for (uint32_t i = 0; i < pid_count; i++) {
            NevaThread* thread = scheduler_find_by_pid(pids[i]);
            if (!thread) {
                missed_pid = 1;
                continue;
            }
            retire_thread_mmio_mappings(thread, device, 0);
            scheduler_thread_release(thread);
        }
        if (!missed_pid) return;
        // A tracked mapper may be in THREAD_DYING (between exit request and
        // device_resource_unmap_all). Fall back to thread scan to guarantee
        // synchronous unmap.
        for (int index = 0; index < NEVA_MAX_THREADS; index++) {
            NevaThread* thread = scheduler_get_thread(index);
            if (!thread) continue;
            if (thread->device_mapping_count > 0U) {
                retire_thread_mmio_mappings(thread, device, 0);
            }
            scheduler_thread_release(thread);
        }
        return;
    }

    // Pass 1 (only when aperture VMOs exist): Neutralize every stale
    // device-aperture VMO belonging to this device via vm_object_revoke().
    int any_revoke_failed = 0;
    if (has_aperture_vmo) {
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
                    if (vmo_should_retire(vmo, device)
                        && (__atomic_load_n(&vmo->revoked, __ATOMIC_ACQUIRE) == 0U
                            || __atomic_load_n(&vmo->size_bytes,
                                               __ATOMIC_ACQUIRE) != 0ULL)) {
                        if (revoke_aperture_vmo(vmo) != NEVA_STATUS_OK) {
                            any_revoke_failed = 1;
                        }
                    }
                    object_release(pinned);
                }
            }

            AddressSpace* as = thread->address_space;
            if (as && vm_address_pin(&as->vm) == NEVA_STATUS_OK) {
                for (;;) {
                    VmObject* matched[16];
                    uint32_t matched_count = 0;
                    int more = 0;
                    uint64_t irq_state = vm_address_lock(&as->vm);
                    for (const VmArea* area = as->vm.areas.head;
                         area; area = area->next) {
                        if (area->kind != VM_AREA_VM_OBJECT || !area->object) {
                            continue;
                        }
                        VmObject* vmo = (VmObject*)area->object;
                        if (!vmo_should_retire(vmo, device)) continue;
                        if (__atomic_load_n(&vmo->revoked, __ATOMIC_ACQUIRE) != 0U
                            && __atomic_load_n(&vmo->size_bytes,
                                               __ATOMIC_ACQUIRE) == 0ULL) {
                            continue;
                        }
                        if (matched_count < 16U) {
                            VmObject* pinned =
                                (VmObject*)object_acquire(&vmo->base);
                            if (pinned) matched[matched_count++] = pinned;
                        } else {
                            more = 1;
                            break;
                        }
                    }
                    vm_address_unlock(&as->vm, irq_state);
                    for (uint32_t m = 0; m < matched_count; m++) {
                        if (revoke_aperture_vmo(matched[m]) != NEVA_STATUS_OK) {
                            any_revoke_failed = 1;
                        }
                        object_release(&matched[m]->base);
                    }
                    if (!more || matched_count == 0U) break;
                }
                vm_address_unpin(&as->vm);
            }
            scheduler_thread_release(thread);
        }
    }

    // Pass 2: Unmap stale direct/trapped MMIO mappings (and any fallback VMO
    // PTEs only if vm_object_revoke() reported BUSY).
    if (!overflow && !any_revoke_failed) {
        int missed_pid = 0;
        for (uint32_t i = 0; i < pid_count; i++) {
            NevaThread* thread = scheduler_find_by_pid(pids[i]);
            if (!thread) {
                missed_pid = 1;
                continue;
            }
            retire_thread_mmio_mappings(thread, device, 0);
            scheduler_thread_release(thread);
        }
        if (!missed_pid) return;
    }

    for (int index = 0; index < NEVA_MAX_THREADS; index++) {
        NevaThread* thread = scheduler_get_thread(index);
        if (!thread) continue;
        retire_thread_mmio_mappings(thread, device, any_revoke_failed);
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

uintptr_t device_map_resource(NevaThread* thread, NevaObject* object,
                              uint64_t owner_id, uintptr_t physical_base,
                              uint32_t page_count, uint64_t pte_flags,
                              VmProt protection, NevaStatus* status_out) {
    if (status_out) *status_out = NEVA_STATUS_NO_MEMORY;
    if (!thread || !thread->address_space || !object || page_count == 0) {
        if (status_out) *status_out = NEVA_STATUS_INVALID_ARGUMENT;
        return 0;
    }
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) return 0;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    int slot = device_reserve_mapping_slot_locked(thread);
    if (slot < 0) {
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        if (status_out) *status_out = NEVA_STATUS_LIMIT_REACHED;
        return 0;
    }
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
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        object_release(retained);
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
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        object_release(retained);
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
        if (mapped > 0U) {
            mmu_unmap_range(address_space, virtual_address,
                            virtual_address + (uintptr_t)mapped * PAGE_SIZE);
        }
        mmu_prune_empty_user_tables(address_space, virtual_address,
                                    virtual_address + length);
        vm_area_remove_commit(&rollback);
        vm_address_unlock(&address_space->vm, irq_state);
        vm_address_unpin(&address_space->vm);
        object_release(retained);
        return 0;
    }
    vm_area_remove_cancel(&rollback);
    thread->device_mappings[slot].object = retained;
    thread->device_mappings[slot].vaddr = virtual_address;
    thread->device_mappings[slot].page_count = page_count;
    thread->device_mappings[slot].owner_id = owner_id;
    thread->device_mapping_count++;
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    if (status_out) *status_out = NEVA_STATUS_OK;
    return virtual_address;
}

NevaStatus device_unmap_resource(NevaThread* thread, NevaObject* object) {
    if (!thread || !thread->address_space || !object) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) {
        return NEVA_STATUS_BAD_STATE;
    }
    NevaObject* released = NULL;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    int slot = -1;
    for (uint32_t i = 0; i < DEVICE_MAPPING_MAX; i++) {
        if (thread->device_mappings[i].object == object) {
            slot = (int)i;
            break;
        }
    }
    NevaStatus status = slot < 0
        ? NEVA_STATUS_NOT_FOUND
        : device_unmap_slot_locked(thread, address_space, (uint32_t)slot,
                                   &released);
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    if (released) {
        if (released->type == NEVA_OBJECT_MMIO_REGION) {
            const NevaMmioObject* region = (const NevaMmioObject*)released;
            device_untrack_mmio_mapper(region->device, thread->id);
        }
        object_release(released);
    }
    return status;
}

void device_resource_unmap_all(NevaThread* thread) {
    if (!thread || !thread->address_space || thread->device_mapping_count == 0U) {
        return;
    }
    AddressSpace* address_space = thread->address_space;
    if (vm_address_pin(&address_space->vm) != NEVA_STATUS_OK) return;
    NevaObject* to_release[DEVICE_MAPPING_MAX];
    uint32_t release_count = 0;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    for (uint32_t slot = 0; slot < DEVICE_MAPPING_MAX; slot++) {
        if (!thread->device_mappings[slot].object) continue;
        NevaObject* released = NULL;
        if (device_unmap_slot_locked(thread, address_space, slot, &released)
            == NEVA_STATUS_OK) {
            if (released) to_release[release_count++] = released;
        }
    }
    vm_address_unlock(&address_space->vm, irq_state);
    vm_address_unpin(&address_space->vm);
    for (uint32_t r = 0; r < release_count; r++) {
        if (to_release[r]->type == NEVA_OBJECT_MMIO_REGION) {
            const NevaMmioObject* region =
                (const NevaMmioObject*)to_release[r];
            device_untrack_mmio_mapper(region->device, thread->id);
        }
        object_release(to_release[r]);
    }
}
