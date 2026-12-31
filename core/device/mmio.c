#include "device_internal.h"
#include "arch_mmio.h"
#include "arch_trap.h"
#include "handle.h"
#include "mmu.h"
#include "user_access.h"
#include "vm_object.h"

void device_mmio_destroy(NevaObject* object) {
    NevaMmioObject* region = (NevaMmioObject*)object;
    device_untrack_owner_domain(region->device, region->owner_domain);
    object_release(region->owner_domain);
    object_release(&region->device->base);
    kfree(region);
}

static int mmio_caller_has_rights(NevaThread* caller, NevaObject* object,
                                  uint32_t required_rights) {
    if (!caller || !object) return 0;
    NevaThread* owner = thread_process_leader(caller);
    if (!owner || !owner->handles) return 1;
    uint32_t needed = required_rights | HANDLE_RIGHT_RPC;
    for (uint32_t slot = 1U; slot < PROCESS_MAX_HANDLES; slot++) {
        NevaObject* raw = __atomic_load_n(&owner->handles[slot].obj,
                                          __ATOMIC_RELAXED);
        if (raw != object) continue;
        uint32_t gen = __atomic_load_n(&owner->handles[slot].generation,
                                       __ATOMIC_RELAXED);
        neva_handle_t token = (gen << 9U) | slot;
        NevaObject* pinned = process_handle_acquire_typed(
            caller, token, needed, NEVA_OBJECT_MMIO_REGION, NULL);
        if (pinned) {
            int match = (pinned == object);
            object_release(pinned);
            if (match) return 1;
        }
    }
    return 0;
}

static uint64_t mmio_rpc_query(NevaMmioObject* region,
                               const NevaMessage* message) {
    uint64_t irq_state = spinlock_acquire_irqsave(&region->lock);
    uint32_t mapping_generation = region->mapping_generation;
    spinlock_release(&region->lock);
    spinlock_irq_restore(irq_state);
    NevaMmioInfoV1 info = {
        .magic = NEVA_MMIO_INFO_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .resource_id = region->resource_id,
        .byte_length = region->byte_length,
        .page_offset = region->page_offset,
        .flags = region->flags,
        .mapping_generation = mapping_generation,
    };
    return device_copy_result(message, &info, sizeof(info));
}

static uint64_t mmio_rpc_map(NevaObject* object, const NevaMmioObject* region,
                             const NevaMessage* message) {
    NevaMmioMapV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_MMIO_MAP_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.reserved != 0
        || request.flags == 0
        || (request.flags & ~NEVA_MMIO_FLAGS_MASK) != 0
        || (request.flags & ~region->flags) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t required_rights = 0;
    if ((request.flags & NEVA_MMIO_FLAG_READ) != 0) {
        required_rights |= HANDLE_RIGHT_READ;
    }
    if ((request.flags & NEVA_MMIO_FLAG_WRITE) != 0) {
        required_rights |= HANDLE_RIGHT_WRITE;
    }
    if (!mmio_caller_has_rights(message->caller, object, required_rights)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if ((region->flags & NEVA_MMIO_FLAG_DIRECT) != 0) {
        if ((region->physical_base & (PAGE_SIZE - 1)) != 0
            || (request.offset & (PAGE_SIZE - 1)) != 0
            || (request.length & (PAGE_SIZE - 1)) != 0
            || request.length == 0
            || request.offset > region->byte_length
            || request.length > region->byte_length - request.offset
            || (request.length / PAGE_SIZE) > UINT32_MAX) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (device_track_mmio_mapper(region->device, region->reset_generation,
                                     message->caller->id) < 0) {
            return NEVA_STATUS_STALE;
        }
        uint64_t attr = (region->flags & NEVA_MMIO_FLAG_PREFETCHABLE) != 0
            ? PTE_ATTR_NORMAL_NC : PTE_ATTR_DEVICE;
        uint64_t pte_flags = PTE_VALID | PTE_AF | PTE_NG | PTE_USER
            | PTE_INNER_SH | attr | PTE_PXN | PTE_UXN | PTE_BACKING_DEVICE;
        if ((request.flags & NEVA_MMIO_FLAG_WRITE) == 0) {
            pte_flags |= PTE_RO;
        }
        NevaStatus map_status = NEVA_STATUS_NO_MEMORY;
        uintptr_t mapped = device_map_resource(
            message->caller, object, region->resource_id,
            region->physical_base + (uintptr_t)request.offset,
            (uint32_t)(request.length / PAGE_SIZE), pte_flags,
            (request.flags & NEVA_MMIO_FLAG_WRITE)
                ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ,
            &map_status);
        if (!mapped) {
            device_untrack_mmio_mapper(region->device, message->caller->id);
            return (uint64_t)(int64_t)map_status;
        }
        if (!device_generation_current(region->device,
                                       region->reset_generation)) {
            (void)device_unmap_resource(message->caller, object);
            return NEVA_STATUS_STALE;
        }
        return mapped;
    }
    if (request.offset != 0 || request.length != region->byte_length) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (device_track_mmio_mapper(region->device, region->reset_generation,
                                 message->caller->id) < 0) {
        return NEVA_STATUS_STALE;
    }
    // Supervisor-only leaf: EL0 accesses trap and are confined to the
    // exact sub-page resource by device_resource_handle_mmio_fault().
    NevaStatus map_status = NEVA_STATUS_NO_MEMORY;
    uintptr_t mapped = device_map_resource(
        message->caller, object, region->resource_id,
        region->physical_base & ~(uintptr_t)(PAGE_SIZE - 1), 1,
        PTE_DEVICE | PTE_NG | PTE_BACKING_DEVICE,
        (request.flags & NEVA_MMIO_FLAG_WRITE)
            ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ,
        &map_status);
    if (!mapped) {
        device_untrack_mmio_mapper(region->device, message->caller->id);
        return (uint64_t)(int64_t)map_status;
    }
    if (!device_generation_current(region->device, region->reset_generation)) {
        (void)device_unmap_resource(message->caller, object);
        return NEVA_STATUS_STALE;
    }
    return mapped + region->page_offset;
}

static uint64_t mmio_rpc_unmap(NevaObject* object, NevaMmioObject* region,
                               const NevaMessage* message) {
    NevaResourceGenerationV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_RESOURCE_GENERATION_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.flags != 0
        || request.reserved[0] != 0 || request.reserved[1] != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&region->lock);
    int matches = (request.expected_generation == region->mapping_generation);
    spinlock_release(&region->lock);
    spinlock_irq_restore(irq_state);
    if (!matches) {
        return NEVA_STATUS_STALE;
    }
    status = device_unmap_resource(message->caller, object);
    if (status == NEVA_STATUS_OK) {
        irq_state = spinlock_acquire_irqsave(&region->lock);
        if (region->mapping_generation == request.expected_generation) {
            region->mapping_generation++;
            if (region->mapping_generation == 0U) region->mapping_generation = 1U;
        }
        spinlock_release(&region->lock);
        spinlock_irq_restore(irq_state);
    }
    return status;
}

static uint64_t mmio_rpc_create_vmo(NevaObject* object,
                                    const NevaMmioObject* region,
                                    const NevaMessage* message) {
    if ((region->flags & NEVA_MMIO_FLAG_DIRECT) == 0) {
        return NEVA_STATUS_NOT_SUPPORTED;
    }
    NevaMmioMapV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_MMIO_MAP_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request) || request.reserved != 0
        || (region->physical_base & (PAGE_SIZE - 1)) != 0
        || (request.offset & (PAGE_SIZE - 1)) != 0
        || (request.length & (PAGE_SIZE - 1)) != 0
        || request.length == 0
        || request.offset > region->byte_length
        || request.length > region->byte_length - request.offset
        || request.flags == 0
        || (request.flags & ~NEVA_MMIO_FLAGS_MASK) != 0
        || (request.flags & ~region->flags) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t required_rights = 0;
    if ((request.flags & NEVA_MMIO_FLAG_READ) != 0) {
        required_rights |= HANDLE_RIGHT_READ;
    }
    if ((request.flags & NEVA_MMIO_FLAG_WRITE) != 0) {
        required_rights |= HANDLE_RIGHT_WRITE;
    }
    if (!mmio_caller_has_rights(message->caller, object, required_rights)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }
    if (device_mark_aperture_vmo(region->device, region->reset_generation) < 0) {
        return NEVA_STATUS_STALE;
    }

    VmProt max_prot = (request.flags & NEVA_MMIO_FLAG_WRITE) != 0
        ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
    VmObject* vmo = vm_object_create_device_aperture(
        object, region->physical_base + (uintptr_t)request.offset,
        request.length, max_prot, region->flags);
    if (!vmo) return NEVA_STATUS_NO_MEMORY;

    uint32_t rights = HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER
        | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_RPC;
    if ((request.flags & NEVA_MMIO_FLAG_WRITE) != 0) {
        rights |= HANDLE_RIGHT_WRITE;
    }
    neva_handle_t handle = process_handle_register(
        message->caller, &vmo->base, rights);
    if (handle == NEVA_INVALID_HANDLE) {
        vmo->base.vtable->destroy(&vmo->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t mmio_rpc(NevaObject* object, const NevaMessage* message) {
    NevaMmioObject* region = (NevaMmioObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (!device_generation_current(region->device,
                                   region->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    switch (message->method) {
    case MMIO_RPC_QUERY:
        return mmio_rpc_query(region, message);
    case MMIO_RPC_MAP:
        return mmio_rpc_map(object, region, message);
    case MMIO_RPC_UNMAP:
        return mmio_rpc_unmap(object, region, message);
    case MMIO_RPC_CREATE_VMO:
        return mmio_rpc_create_vmo(object, region, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

const INevaObjectVTable g_device_mmio_vtable = {
    .destroy = device_mmio_destroy,
    .get_type = NULL,
    .rpc = mmio_rpc,
};

int device_resource_handle_mmio_fault(NevaThread* thread, TrapFrame* frame,
                                      uintptr_t fault_address, uint64_t esr) {
    if (!thread || !thread->address_space || !frame) return 0;
    AddressSpace* address_space = thread->address_space;
    uint64_t irq_state = vm_address_lock(&address_space->vm);
    const VmArea* area = vm_area_find(
        &address_space->vm.areas, fault_address);
    if (!area || area->kind != VM_AREA_DEVICE || !area->object) {
        vm_address_unlock(&address_space->vm, irq_state);
        return 0;
    }
    NevaObject* object = (NevaObject*)area->object;
    if (object->type != NEVA_OBJECT_MMIO_REGION) {
        vm_address_unlock(&address_space->vm, irq_state);
        return 0;
    }
    NevaMmioObject* region = (NevaMmioObject*)object_acquire(object);
    if (!region) {
        vm_address_unlock(&address_space->vm, irq_state);
        return 0;
    }
    uintptr_t resource_start = area->start + region->page_offset;
    VmProt area_prot = area->prot;
    vm_address_unlock(&address_space->vm, irq_state);

    if (!device_generation_current(region->device, region->reset_generation)
        || !region->device->access) {
        object_release(&region->base);
        return 0;
    }
    if (fault_address < resource_start
        || fault_address >= resource_start + region->byte_length) {
        object_release(&region->base);
        return 0;
    }
    uint32_t instruction = 0;
    if (copy_from_user(address_space, &instruction,
                       arch_trap_frame_pc(frame), sizeof(instruction)) < 0) {
        object_release(&region->base);
        return 0;
    }

    ArchMmioFaultAccess access;
    if (arch_mmio_decode_access(frame, instruction, esr, &access) < 0) {
        object_release(&region->base);
        return 0;
    }
    if (access.effective_address != fault_address
        || access.effective_address > resource_start + region->byte_length - 4U) {
        object_release(&region->base);
        return 0;
    }

    uint32_t offset = (uint32_t)(access.effective_address - resource_start);
    if (access.is_write) {
        if ((area_prot & VM_PROT_WRITE) == 0
            || (region->flags & NEVA_MMIO_FLAG_WRITE) == 0) {
            object_release(&region->base);
            return 0;
        }
        uint32_t value = arch_mmio_read_reg(frame, access.target_register);
        if (region->device->access(region->device->transport_context, offset, 1, &value) < 0) {
            object_release(&region->base);
            return 0;
        }
        arch_mmio_complete_write(frame, access.instruction_size);
        object_release(&region->base);
        return 1;
    }

    if ((area_prot & VM_PROT_READ) == 0
        || (region->flags & NEVA_MMIO_FLAG_READ) == 0) {
        object_release(&region->base);
        return 0;
    }
    uint32_t value = 0;
    if (region->device->access(region->device->transport_context, offset, 0, &value) < 0) {
        object_release(&region->base);
        return 0;
    }
    arch_mmio_complete_read(frame, access.target_register, value, access.instruction_size);
    object_release(&region->base);
    return 1;
}
