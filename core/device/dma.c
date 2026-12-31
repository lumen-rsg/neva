#include "device_internal.h"
#include "arch_cpu.h"
#include "arch_mmu.h"
#include "debug.h"
#include "handle.h"
#include "iommu.h"
#include "kernel_platform.h"
#include "mmu.h"
#include "physical_access.h"
#include "pmm.h"
#include "vm_failure.h"

static inline uint64_t dma_cpu_mapping_flags(VmProt prot) {
    // Use architecture-neutral user mapping templates (Normal Write-Back
    // matching the direct map) tagged with external device backing ownership.
    return ((prot & VM_PROT_WRITE) != 0 ? PTE_USER_RW : PTE_USER_RO)
        | PTE_BACKING_DEVICE;
}

static uint32_t dma_flags_to_iommu_prot(uint32_t dma_flags) {
    uint32_t prot = 0U;
    if ((dma_flags & NEVA_DMA_FLAG_DEVICE_READ) != 0U) {
        prot |= IOMMU_PROT_READ;
    }
    if ((dma_flags & NEVA_DMA_FLAG_DEVICE_WRITE) != 0U) {
        prot |= IOMMU_PROT_WRITE;
    }
    return prot;
}

static int dma_domain_alloc_iova(NevaDmaDomainObject* domain,
                                 uint64_t allocated_bytes,
                                 uint32_t alignment,
                                 uint64_t* iova_out) {
    uint64_t align = alignment > PAGE_SIZE ? (uint64_t)alignment : PAGE_SIZE;
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    uint64_t cur = domain->next_iova;
    if (cur < DEVICE_DMA_IOMMU_IOVA_BASE) cur = DEVICE_DMA_IOMMU_IOVA_BASE;
    uint64_t rem = cur & (align - 1ULL);
    if (rem != 0ULL) {
        if (cur > DEVICE_DMA_IOMMU_IOVA_LIMIT - (align - rem)) {
            spinlock_release(&domain->lock);
            spinlock_irq_restore(irq_state);
            return -1;
        }
        cur += (align - rem);
    }
    // Leave one unmapped guard page after each DMA allocation to catch overruns.
    if (allocated_bytes > DEVICE_DMA_IOMMU_IOVA_LIMIT - PAGE_SIZE
        || cur > DEVICE_DMA_IOMMU_IOVA_LIMIT - PAGE_SIZE - allocated_bytes) {
        spinlock_release(&domain->lock);
        spinlock_irq_restore(irq_state);
        return -1;
    }
    domain->next_iova = cur + allocated_bytes + PAGE_SIZE;
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    *iova_out = cur;
    return 0;
}

void device_dma_domain_destroy(NevaObject* object) {
    NevaDmaDomainObject* domain = (NevaDmaDomainObject*)object;
    if (domain->iommu && domain->iommu_domain_id != 0U) {
        const IIommuVTable* vt = iommu_vtable(domain->iommu);
        if (domain->iommu_attached && vt && vt->detach_device) {
            (void)vt->detach_device(domain->iommu, domain->iommu_domain_id,
                                    domain->device->iommu_stream_id);
        }
        if (vt && vt->destroy_domain) {
            (void)vt->destroy_domain(domain->iommu, domain->iommu_domain_id);
        }
    }
    device_untrack_owner_domain(domain->device, domain->owner_domain);
    object_release(domain->owner_domain);
    object_release(&domain->device->base);
    kfree(domain);
}

static void dma_buffer_destroy(NevaObject* object) {
    NevaDmaBufferObject* buffer = (NevaDmaBufferObject*)object;
    NevaDmaDomainObject* domain = buffer->domain;
    NevaStatus unmap_status = NEVA_STATUS_NOT_SUPPORTED;
    if (buffer->iommu_mapped && domain->iommu && domain->iommu_domain_id != 0U) {
        const IIommuVTable* vt = iommu_vtable(domain->iommu);
        if (vt && vt->unmap) {
            unmap_status = vt->unmap(domain->iommu, domain->iommu_domain_id,
                                     buffer->device_address,
                                     (size_t)buffer->allocated_bytes);
        }
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    if (domain->buffer_count > 0) domain->buffer_count--;
    if (buffer->allocated_bytes <= domain->charged_bytes) {
        domain->charged_bytes -= buffer->allocated_bytes;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    device_untrack_owner_domain(domain->device, buffer->owner_domain);
    // If the owning device failed to quiesce and hardware IOMMU isolation did
    // not revoke access, quarantine the physical pages rather than returning
    // them to PMM where an unquiesced device could corrupt reused RAM.
    int hw_isolated_unmap = domain->iommu_attached && buffer->iommu_mapped
        && unmap_status == NEVA_STATUS_OK;
    if (!device_is_quarantined(domain->device) || hw_isolated_unmap) {
        pmm_free_pages(buffer->physical_base, buffer->allocation_order);
    } else {
        LOG_WARN_U("security: quarantined unquiesced DMA buffer pages=",
                   buffer->allocated_bytes / PAGE_SIZE);
    }
    object_release(buffer->owner_domain);
    object_release(&domain->base);
    kfree(buffer);
}

static uint64_t dma_buffer_rpc_query(NevaDmaBufferObject* buffer,
                                     const NevaMessage* message) {
    uint64_t irq_state = spinlock_acquire_irqsave(&buffer->lock);
    uint32_t sync_generation = buffer->sync_generation;
    spinlock_release(&buffer->lock);
    spinlock_irq_restore(irq_state);
    uint32_t flags = buffer->flags;
    if (!kernel_platform()->dma_noncoherent) {
        flags |= NEVA_DMA_FLAG_COHERENT;
    }
    NevaDmaBufferInfoV1 info = {
        .magic = NEVA_DMA_BUFFER_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .buffer_id = buffer->buffer_id,
        .byte_length = buffer->byte_length,
        .device_address = buffer->device_address,
        .flags = flags,
        .sync_generation = sync_generation,
    };
    return device_copy_result(message, &info, sizeof(info));
}

static uint64_t dma_buffer_rpc_map_cpu(NevaObject* object,
                                       const NevaDmaBufferObject* buffer,
                                       const NevaMessage* message) {
    if (message->arg0 != 0 || message->arg1 != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t page_count = (uint32_t)(buffer->allocated_bytes / PAGE_SIZE);
    VmProt prot = (buffer->flags & NEVA_DMA_FLAG_CPU_WRITE)
        ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
    uint64_t flags = dma_cpu_mapping_flags(prot);
    NevaStatus map_status = NEVA_STATUS_NO_MEMORY;
    uintptr_t mapped = device_map_resource(
        message->caller, object, buffer->buffer_id,
        buffer->physical_base, page_count, flags, prot, &map_status);
    return mapped ? mapped : (uint64_t)(int64_t)map_status;
}

static uint64_t dma_buffer_rpc_unmap_cpu(NevaObject* object,
                                         NevaDmaBufferObject* buffer,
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
    uint64_t irq_state = spinlock_acquire_irqsave(&buffer->lock);
    int matches = (request.expected_generation == buffer->sync_generation);
    spinlock_release(&buffer->lock);
    spinlock_irq_restore(irq_state);
    if (!matches) {
        return NEVA_STATUS_STALE;
    }
    return device_unmap_resource(message->caller, object);
}

static uint64_t dma_buffer_rpc_sync(NevaDmaBufferObject* buffer,
                                    const NevaMessage* message) {
    NevaDmaSyncV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    if (request.magic != NEVA_DMA_SYNC_MAGIC
        || request.version != NEVA_DEVICE_ABI_VERSION
        || request.size != sizeof(request)
        || request.flags != 0 || request.offset > buffer->byte_length
        || request.length > buffer->byte_length - request.offset) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&buffer->lock);
    if (request.expected_generation != buffer->sync_generation) {
        spinlock_release(&buffer->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_STALE;
    }
    buffer->sync_generation++;
    if (buffer->sync_generation == 0U) buffer->sync_generation = 1U;
    spinlock_release(&buffer->lock);
    spinlock_irq_restore(irq_state);
    if (kernel_platform()->dma_noncoherent && request.length > 0U) {
        uintptr_t va = (uintptr_t)physical_to_kernel(buffer->physical_base)
            + (uintptr_t)request.offset;
        if (message->method == DMA_BUFFER_RPC_SYNC_FOR_DEVICE) {
            arch_dma_clean_range(va, (size_t)request.length);
        } else {
            arch_dma_invalidate_range(va, (size_t)request.length);
        }
    } else {
        arch_memory_barrier_system();
    }
    return NEVA_STATUS_OK;
}

static uint64_t dma_buffer_rpc(NevaObject* object,
                               const NevaMessage* message) {
    NevaDmaBufferObject* buffer = (NevaDmaBufferObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (device_is_quarantined(buffer->domain->device)) {
        return NEVA_STATUS_BAD_STATE;
    }
    if (!device_generation_current(buffer->domain->device,
                                   buffer->domain->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    switch (message->method) {
    case DMA_BUFFER_RPC_QUERY:
        return dma_buffer_rpc_query(buffer, message);
    case DMA_BUFFER_RPC_MAP_CPU:
        return dma_buffer_rpc_map_cpu(object, buffer, message);
    case DMA_BUFFER_RPC_UNMAP_CPU:
        return dma_buffer_rpc_unmap_cpu(object, buffer, message);
    case DMA_BUFFER_RPC_SYNC_FOR_DEVICE:
    case DMA_BUFFER_RPC_SYNC_FOR_CPU:
        return dma_buffer_rpc_sync(buffer, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

static const INevaObjectVTable dma_buffer_vtable = {
    .destroy = dma_buffer_destroy,
    .get_type = NULL,
    .rpc = dma_buffer_rpc,
};

static uint64_t dma_domain_rpc_query(NevaDmaDomainObject* domain,
                                     const NevaMessage* message) {
    uint32_t domain_flags = NEVA_DMA_FLAGS_MASK;
    if (!kernel_platform()->dma_noncoherent) {
        domain_flags |= NEVA_DMA_FLAG_COHERENT;
    }
    NevaDmaDomainInfoV1 info;
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    info = (NevaDmaDomainInfoV1){
        .magic = NEVA_DMA_DOMAIN_MAGIC,
        .version = NEVA_DEVICE_ABI_VERSION,
        .size = sizeof(info),
        .domain_id = domain->domain_id,
        .mode = domain->dma_mode,
        .flags = domain_flags,
        .buffer_count = domain->buffer_count,
        .maximum_buffers = domain->maximum_buffers,
        .charged_bytes = domain->charged_bytes,
        .maximum_bytes = domain->maximum_bytes,
    };
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    return device_copy_result(message, &info, sizeof(info));
}

static NevaStatus dma_validate_allocate_request(const NevaDmaAllocateV1* req,
                                                int* order_out) {
    if (req->magic != NEVA_DMA_ALLOC_MAGIC
        || req->version != NEVA_DEVICE_ABI_VERSION
        || req->size != sizeof(*req) || req->reserved != 0
        || req->byte_length == 0
        || req->byte_length > NEVA_DMA_BUFFER_MAX_BYTES
        || req->alignment == 0
        || (req->alignment & (req->alignment - 1U)) != 0
        || req->alignment > req->byte_length
        || req->flags == 0
        || (req->flags & ~NEVA_DMA_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t pages = (req->byte_length + PAGE_SIZE - 1U) / PAGE_SIZE;
    int order = 0;
    while ((1ULL << order) < pages) order++;
    if (order > BUDDY_MAX_ORDER) return NEVA_STATUS_LIMIT_REACHED;
    *order_out = order;
    return NEVA_STATUS_OK;
}

static NevaDmaBufferObject* dma_buffer_create(NevaDmaDomainObject* domain,
                                              NevaObject* owner_domain,
                                              const NevaDmaAllocateV1* request,
                                              int order, uint64_t allocated_bytes) {
    uintptr_t physical = pmm_alloc_pages(order);
    NevaDmaBufferObject* buffer = physical
        && !vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? (NevaDmaBufferObject*)kmalloc(sizeof(*buffer)) : NULL;
    if (!physical || !buffer) {
        if (physical) pmm_free_pages(physical, order);
        return NULL;
    }
    uint64_t dev_state = spinlock_acquire_irqsave(&domain->device->lock);
    int tracked = !device_is_quarantined(domain->device)
        && device_generation_current(domain->device,
                                     domain->reset_generation)
        && device_track_owner_domain_locked(domain->device, owner_domain) == 0;
    spinlock_release(&domain->device->lock);
    spinlock_irq_restore(dev_state);
    if (!tracked) {
        pmm_free_pages(physical, order);
        kfree(buffer);
        return NULL;
    }
    uint64_t* words = (uint64_t*)physical_to_kernel(physical);
    for (uint64_t i = 0; i < allocated_bytes / sizeof(uint64_t); i++) {
        words[i] = 0;
    }
    if (kernel_platform()->dma_noncoherent) {
        arch_dma_clean_range((uintptr_t)words, (size_t)allocated_bytes);
    }

    uint64_t device_address = (uint64_t)physical;
    uint8_t iommu_mapped = 0U;
    if (domain->iommu && domain->iommu_domain_id != 0U) {
        const IIommuVTable* vt = iommu_vtable(domain->iommu);
        uint32_t iommu_prot = dma_flags_to_iommu_prot(request->flags);
        if (iommu_prot != 0U) {
            if (domain->iommu_attached) {
                if (dma_domain_alloc_iova(domain, allocated_bytes,
                                          request->alignment,
                                          &device_address) < 0) {
                    device_untrack_owner_domain(domain->device, owner_domain);
                    pmm_free_pages(physical, order);
                    kfree(buffer);
                    return NULL;
                }
            }
            if (!vt || !vt->map
                || vt->map(domain->iommu, domain->iommu_domain_id,
                           device_address, physical, (size_t)allocated_bytes,
                           iommu_prot) != NEVA_STATUS_OK) {
                device_untrack_owner_domain(domain->device, owner_domain);
                pmm_free_pages(physical, order);
                kfree(buffer);
                return NULL;
            }
            iommu_mapped = 1U;
        } else if (domain->iommu_attached) {
            // Buffer grants no device access; keep unmapped in the IOMMU.
            device_address = 0ULL;
        }
    }

    object_init_typed(&buffer->base, &dma_buffer_vtable,
                      NEVA_OBJECT_DMA_BUFFER);
    spinlock_init(&buffer->lock);
    buffer->domain = (NevaDmaDomainObject*)object_acquire(&domain->base);
    buffer->owner_domain = owner_domain ? object_acquire(owner_domain) : NULL;
    buffer->physical_base = physical;
    buffer->device_address = device_address;
    buffer->buffer_id = device_allocate_identity(&g_device_next_buffer_id);
    buffer->byte_length = request->byte_length;
    buffer->allocated_bytes = allocated_bytes;
    buffer->flags = request->flags;
    buffer->sync_generation = 1;
    buffer->allocation_order = order;
    buffer->iommu_mapped = iommu_mapped;
    return buffer;
}

static uint64_t dma_domain_rpc_allocate(NevaDmaDomainObject* domain,
                                        const NevaMessage* message) {
    NevaDmaAllocateV1 request;
    NevaStatus status = device_copy_request(message, &request, sizeof(request));
    if (status != NEVA_STATUS_OK) return status;
    int order = 0;
    status = dma_validate_allocate_request(&request, &order);
    if (status != NEVA_STATUS_OK) return status;

    uint64_t allocated_bytes = (1ULL << order) * PAGE_SIZE;
    uint64_t irq_state = spinlock_acquire_irqsave(&domain->lock);
    if (domain->reset_generation != domain->device->reset_generation) {
        status = NEVA_STATUS_STALE;
    } else if (domain->buffer_count >= domain->maximum_buffers
               || allocated_bytes > domain->maximum_bytes
                                      - domain->charged_bytes) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        domain->buffer_count++;
        domain->charged_bytes += allocated_bytes;
        status = NEVA_STATUS_OK;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(irq_state);
    if (status != NEVA_STATUS_OK) return status;

    NevaObject* owner_domain = message->caller->service_domain
        ? (NevaObject*)message->caller->service_domain
        : domain->owner_domain;
    NevaDmaBufferObject* buffer = dma_buffer_create(
        domain, owner_domain, &request, order, allocated_bytes);
    if (!buffer) {
        irq_state = spinlock_acquire_irqsave(&domain->lock);
        domain->buffer_count--;
        domain->charged_bytes -= allocated_bytes;
        spinlock_release(&domain->lock);
        spinlock_irq_restore(irq_state);
        return NEVA_STATUS_NO_MEMORY;
    }
    neva_handle_t handle = vm_failure_test_should_fail(VM_FAILURE_RESOURCE)
        ? NEVA_INVALID_HANDLE : process_handle_register(
              message->caller, &buffer->base,
              HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC
                  | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_TRANSFER);
    if (!handle) {
        dma_buffer_destroy(&buffer->base);
        return (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    return handle;
}

static uint64_t dma_domain_rpc(NevaObject* object,
                               const NevaMessage* message) {
    NevaDmaDomainObject* domain = (NevaDmaDomainObject*)object;
    if (!message || !message->caller) return NEVA_STATUS_INVALID_ARGUMENT;
    if (device_is_quarantined(domain->device)) {
        return NEVA_STATUS_BAD_STATE;
    }
    if (!device_generation_current(domain->device,
                                   domain->reset_generation)) {
        return NEVA_STATUS_STALE;
    }
    switch (message->method) {
    case DMA_DOMAIN_RPC_QUERY:
        return dma_domain_rpc_query(domain, message);
    case DMA_DOMAIN_RPC_ALLOCATE:
        return dma_domain_rpc_allocate(domain, message);
    default:
        return NEVA_STATUS_NOT_SUPPORTED;
    }
}

const INevaObjectVTable g_device_dma_domain_vtable = {
    .destroy = device_dma_domain_destroy,
    .get_type = NULL,
    .rpc = dma_domain_rpc,
};
