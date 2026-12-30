#include "service/service_internal.h"

static uint64_t domain_rpc(NevaObject* object, const NevaMessage* message);

static void domain_destroy(NevaObject* object) {
    NevaServiceDomain* domain = (NevaServiceDomain*)object;
    object_release(&domain->empty_event->base);
    if (domain->factory) {
        uint64_t flags = spinlock_acquire_irqsave(&domain->factory->lock);
        if (domain->factory->domain_count > 0) domain->factory->domain_count--;
        spinlock_release(&domain->factory->lock);
        spinlock_irq_restore(flags);
        object_release(&domain->factory->base);
    }
    kfree(domain);
}

const INevaObjectVTable g_domain_vtable = {
    .destroy = domain_destroy,
    .get_type = NULL,
    .rpc = domain_rpc,
};

int proc_domain_limits_valid(const NevaDomainLimitsV1* limits,
                             const NevaDomainLimitsV1* ceiling) {
    if (!limits || !ceiling || limits->magic != NEVA_DOMAIN_LIMITS_MAGIC
        || limits->version != NEVA_SERVICE_ABI_VERSION
        || limits->size != sizeof(*limits)
        || (limits->flags & ~NEVA_DOMAIN_FLAGS_MASK) != 0
        || (limits->flags & ~ceiling->flags) != 0
        || limits->reserved != 0 || limits->max_processes == 0
        || limits->max_processes > ceiling->max_processes
        || limits->max_handles == 0
        || limits->max_handles > ceiling->max_handles
        || limits->max_reserved_pages == 0
        || limits->max_reserved_pages > ceiling->max_reserved_pages
        || limits->max_committed_private_pages == 0
        || limits->max_committed_private_pages
               > ceiling->max_committed_private_pages
        || limits->max_resident_pages == 0
        || limits->max_resident_pages > ceiling->max_resident_pages
        || limits->max_shared_mapped_pages
               > ceiling->max_shared_mapped_pages
        || limits->max_pinned_pages > ceiling->max_pinned_pages) {
        return 0;
    }
    return 1;
}

NevaServiceDomain* proc_domain_create(NevaProcessFactory* factory,
                                      const NevaDomainLimitsV1* limits) {
    if (!factory) return NULL;
    uint64_t factory_flags = spinlock_acquire_irqsave(&factory->lock);
    if (factory->domain_count >= factory->max_domains) {
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);
        return NULL;
    }
    factory->domain_count++;
    spinlock_release(&factory->lock);
    spinlock_irq_restore(factory_flags);

    NevaServiceDomain* domain = (NevaServiceDomain*)kmalloc(sizeof(*domain));
    NevaEvent* empty = event_create(1, 1);
    if (!domain || !empty) {
        if (empty) empty->base.vtable->destroy(&empty->base);
        if (domain) kfree(domain);
        factory_flags = spinlock_acquire_irqsave(&factory->lock);
        factory->domain_count--;
        spinlock_release(&factory->lock);
        spinlock_irq_restore(factory_flags);
        return NULL;
    }
    object_init_typed(&domain->base, &g_domain_vtable,
                      NEVA_OBJECT_SERVICE_DOMAIN);
    domain->limits = *limits;
    domain->domain_id = service_next_nonzero(&g_next_domain_id);
    domain->generation = 1;
    domain->state = NEVA_DOMAIN_OPEN;
    domain->empty_event = empty;
    domain->factory = (NevaProcessFactory*)object_acquire(&factory->base);
    object_acquire(&empty->base);
    return domain;
}

NevaStatus proc_domain_reserve_process(NevaServiceDomain* domain,
                                       const VmQuota* quota,
                                       uint32_t handles) {
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (domain->process_count >= domain->limits.max_processes
               || handles > domain->limits.max_handles - domain->handle_count
               || quota->reserved_pages
                      > domain->limits.max_reserved_pages
                            - domain->quota.reserved_pages
               || quota->committed_private_pages
                      > domain->limits.max_committed_private_pages
                            - domain->quota.committed_private_pages
               || quota->resident_pages
                      > domain->limits.max_resident_pages
                            - domain->quota.resident_pages
               || quota->shared_mapped_pages
                      > domain->limits.max_shared_mapped_pages
                            - domain->quota.shared_mapped_pages
               || quota->pinned_pages
                      > domain->limits.max_pinned_pages
                            - domain->quota.pinned_pages) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->process_count++;
        domain->handle_count += handles;
        domain->quota.reserved_pages += quota->reserved_pages;
        domain->quota.committed_private_pages += quota->committed_private_pages;
        domain->quota.resident_pages += quota->resident_pages;
        domain->quota.shared_mapped_pages += quota->shared_mapped_pages;
        domain->quota.pinned_pages += quota->pinned_pages;
        (void)event_state_consume(domain->empty_event);
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

NevaStatus proc_domain_quota_charge(void* context, const VmQuota* delta) {
    NevaServiceDomain* domain = (NevaServiceDomain*)context;
    if (!domain || !delta) return NEVA_STATUS_INVALID_ARGUMENT;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (delta->reserved_pages
                       > domain->limits.max_reserved_pages
                             - domain->quota.reserved_pages
               || delta->committed_private_pages
                      > domain->limits.max_committed_private_pages
                            - domain->quota.committed_private_pages
               || delta->resident_pages
                      > domain->limits.max_resident_pages
                            - domain->quota.resident_pages
               || delta->shared_mapped_pages
                      > domain->limits.max_shared_mapped_pages
                            - domain->quota.shared_mapped_pages
               || delta->pinned_pages
                      > domain->limits.max_pinned_pages
                            - domain->quota.pinned_pages) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->quota.reserved_pages += delta->reserved_pages;
        domain->quota.committed_private_pages +=
            delta->committed_private_pages;
        domain->quota.resident_pages += delta->resident_pages;
        domain->quota.shared_mapped_pages += delta->shared_mapped_pages;
        domain->quota.pinned_pages += delta->pinned_pages;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

void proc_domain_quota_release(void* context, const VmQuota* delta) {
    NevaServiceDomain* domain = (NevaServiceDomain*)context;
    if (!domain || !delta) return;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    if (delta->reserved_pages <= domain->quota.reserved_pages) {
        domain->quota.reserved_pages -= delta->reserved_pages;
    }
    if (delta->committed_private_pages
        <= domain->quota.committed_private_pages) {
        domain->quota.committed_private_pages -=
            delta->committed_private_pages;
    }
    if (delta->resident_pages <= domain->quota.resident_pages) {
        domain->quota.resident_pages -= delta->resident_pages;
    }
    if (delta->shared_mapped_pages <= domain->quota.shared_mapped_pages) {
        domain->quota.shared_mapped_pages -= delta->shared_mapped_pages;
    }
    if (delta->pinned_pages <= domain->quota.pinned_pages) {
        domain->quota.pinned_pages -= delta->pinned_pages;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
}

NevaStatus service_domain_reserve_handles(NevaThread* thread, uint32_t count) {
    if (!thread || !thread->service_domain || count == 0) {
        return NEVA_STATUS_OK;
    }
    NevaServiceDomain* domain = thread->service_domain;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (domain->state != NEVA_DOMAIN_OPEN) {
        status = NEVA_STATUS_BAD_STATE;
    } else if (count > domain->limits.max_handles - domain->handle_count) {
        status = NEVA_STATUS_QUOTA_EXCEEDED;
        audit_metric_add(AUDIT_METRIC_QUOTA_REJECT, 1);
    } else {
        domain->handle_count += count;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return status;
}

void service_domain_release_handles(NevaThread* thread, uint32_t count) {
    if (!thread || !thread->service_domain || count == 0) return;
    NevaServiceDomain* domain = thread->service_domain;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    if (count <= domain->handle_count) domain->handle_count -= count;
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
}

void service_domain_release_handles_object(NevaObject* domain_obj,
                                           uint32_t count) {
    if (!domain_obj || domain_obj->type != NEVA_OBJECT_SERVICE_DOMAIN
        || count == 0) {
        return;
    }
    NevaServiceDomain* domain = (NevaServiceDomain*)domain_obj;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    if (count <= domain->handle_count) domain->handle_count -= count;
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
}

void proc_domain_release_reservation(NevaServiceDomain* domain,
                                     const VmQuota* quota,
                                     uint32_t handles, uint32_t pid) {
    int became_empty = 0;
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
        if (domain->member_pids[i] == pid) domain->member_pids[i] = 0;
    }
    if (domain->process_count > 0) domain->process_count--;
    if (handles <= domain->handle_count) domain->handle_count -= handles;
    if (quota->reserved_pages <= domain->quota.reserved_pages) {
        domain->quota.reserved_pages -= quota->reserved_pages;
    }
    if (quota->committed_private_pages
        <= domain->quota.committed_private_pages) {
        domain->quota.committed_private_pages -= quota->committed_private_pages;
    }
    if (quota->resident_pages <= domain->quota.resident_pages) {
        domain->quota.resident_pages -= quota->resident_pages;
    }
    if (quota->shared_mapped_pages <= domain->quota.shared_mapped_pages) {
        domain->quota.shared_mapped_pages -= quota->shared_mapped_pages;
    }
    if (quota->pinned_pages <= domain->quota.pinned_pages) {
        domain->quota.pinned_pages -= quota->pinned_pages;
    }
    if (domain->process_count == 0) {
        if (domain->state == NEVA_DOMAIN_TERMINATING) {
            domain->state = NEVA_DOMAIN_EMPTY;
        }
        became_empty = 1;
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    if (became_empty) (void)event_signal(domain->empty_event, 1);
}

int proc_domain_publish_member(NevaServiceDomain* domain, uint32_t pid) {
    uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
    int result = -1;
    for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
        if (domain->member_pids[i] == 0) {
            domain->member_pids[i] = pid;
            result = 0;
            break;
        }
    }
    spinlock_release(&domain->lock);
    spinlock_irq_restore(flags);
    return result;
}

static uint64_t domain_rpc(NevaObject* object, const NevaMessage* message) {
    NevaServiceDomain* domain = (NevaServiceDomain*)object;
    if (!message || !message->caller) return (uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT;
    if (message->method == SERVICE_DOMAIN_RPC_QUERY) {
        NevaDomainInfoV1 info;
        uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
        info = (NevaDomainInfoV1){
            .magic = NEVA_DOMAIN_INFO_MAGIC,
            .version = NEVA_SERVICE_ABI_VERSION,
            .size = sizeof(info),
            .domain_id = domain->domain_id,
            .flags = domain->limits.flags,
            .generation = domain->generation,
            .state = domain->state,
            .process_count = domain->process_count,
            .max_processes = domain->limits.max_processes,
            .reserved_pages = domain->quota.reserved_pages,
            .committed_private_pages = domain->quota.committed_private_pages,
            .resident_pages = domain->quota.resident_pages,
            .pinned_pages = domain->quota.pinned_pages,
        };
        spinlock_release(&domain->lock);
        spinlock_irq_restore(flags);
        return copy_to_rpc(message, (uintptr_t)message->arg0, &info,
                           sizeof(info)) < 0
            ? (uint64_t)(int64_t)NEVA_STATUS_FAULT : NEVA_STATUS_OK;
    }
    if (message->method == SERVICE_DOMAIN_RPC_DUP_EMPTY_EVENT) {
        neva_handle_t handle = process_handle_register(
            message->caller, &domain->empty_event->base, HANDLE_RIGHT_READ);
        return handle != NEVA_INVALID_HANDLE
            ? handle : (uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY;
    }
    if (message->method == SERVICE_DOMAIN_RPC_TERMINATE) {
        uint32_t pids[NEVA_DOMAIN_MAX_PROCESSES] = { 0 };
        uint64_t flags = spinlock_acquire_irqsave(&domain->lock);
        if (domain->state == NEVA_DOMAIN_EMPTY) {
            spinlock_release(&domain->lock);
            spinlock_irq_restore(flags);
            return NEVA_STATUS_OK;
        }
        int already_empty = domain->process_count == 0;
        domain->state = already_empty ? NEVA_DOMAIN_EMPTY
                                      : NEVA_DOMAIN_TERMINATING;
        for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
            pids[i] = domain->member_pids[i];
        }
        spinlock_release(&domain->lock);
        spinlock_irq_restore(flags);
        if (already_empty) (void)event_signal(domain->empty_event, 1);
        for (uint32_t i = 0; i < domain->limits.max_processes; i++) {
            if (pids[i]) (void)scheduler_request_kill(pids[i], (int)message->arg0);
        }
        return NEVA_STATUS_OK;
    }
    return (uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED;
}
