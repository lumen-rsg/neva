#include "service/service_internal.h"

NevaProcessFactory g_root_factory;
uint32_t g_next_domain_id = 1;
uint32_t g_next_process_generation = 1;
uint32_t g_next_factory_id = 1;
uint32_t g_next_job_control_id = 1;
uint32_t g_next_job_control_generation = 1;
uint32_t g_next_process_group_id = 1;
uint32_t g_next_process_group_generation = 1;
uint64_t g_next_port_id = 1;
NevaProcessObject* g_bootstrap_init_process;
void (*g_init_recovery_handler)(void);
uint8_t g_runtime_ready;

// Cacheline-isolated hot synchronization globals (NV-H02). Placing each lock
// and atomic counter on its own 64-byte line with g_ports[64] (512B, exact
// multiple of 64) trailing prevents adjacent TU .bss symbols from colliding.
__attribute__((section(".bss.port_registry_lock"))) _Alignas(64) SpinLock g_port_registry_lock;
_Alignas(64) uint32_t g_service_payload_bytes;
_Alignas(64) SpinLock g_bootstrap_catalog_lock;
_Alignas(64) NevaObject* g_bootstrap_catalog;
uint32_t g_bootstrap_catalog_rights;
uint32_t g_bootstrap_catalog_owner;
_Alignas(64) NevaServicePort* g_ports[64];

// Retain symbols checked by tools/check_kernel_service_boundary.py under LTO.
__attribute__((used)) void service_runtime_init(void) {
    if (g_runtime_ready) return;
    object_init_typed(&g_root_factory.base, &g_factory_vtable,
                      NEVA_OBJECT_PROCESS_FACTORY);
    g_root_factory.ceiling = (NevaDomainLimitsV1){
        .magic = NEVA_DOMAIN_LIMITS_MAGIC,
        .version = NEVA_SERVICE_ABI_VERSION,
        .size = sizeof(NevaDomainLimitsV1),
        .flags = NEVA_DOMAIN_FLAGS_MASK,
        .max_processes = NEVA_DOMAIN_MAX_PROCESSES,
        .max_handles = NEVA_DOMAIN_MAX_HANDLES,
        .max_reserved_pages = VM_DOMAIN_LIMIT_RESERVED_PAGES,
        .max_committed_private_pages = VM_DOMAIN_LIMIT_COMMITTED_PRIVATE_PAGES,
        .max_resident_pages = VM_DOMAIN_LIMIT_RESIDENT_PAGES,
        .max_shared_mapped_pages = VM_DOMAIN_LIMIT_SHARED_MAPPED_PAGES,
        .max_pinned_pages = VM_DOMAIN_LIMIT_PINNED_PAGES,
    };
    g_root_factory.factory_id = service_next_nonzero(&g_next_factory_id);
    g_root_factory.max_domains = NEVA_DOMAIN_MAX_PROCESSES;
    g_root_factory.max_ports = 64;
    object_acquire(&g_root_factory.base);
    g_runtime_ready = 1;
}

void service_runtime_set_init_recovery(void (*handler)(void)) {
    g_init_recovery_handler = handler;
}

int service_runtime_is_bootstrap_init(const NevaThread* thread) {
    return thread && thread->service_process == g_bootstrap_init_process;
}

__attribute__((used)) NevaStatus service_bootstrap_catalog_publish(NevaThread* thread,
                                             NevaObject* object,
                                             uint32_t rights) {
    const uint32_t ceiling = HANDLE_RIGHT_WRITE | HANDLE_RIGHT_RPC;
    if (!service_runtime_is_bootstrap_init(thread) || !object
        || object->type != NEVA_OBJECT_REMOTE_OBJECT || rights == 0
        || (rights & ~ceiling) != 0) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    object_acquire(object);
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    if (g_bootstrap_catalog) {
        spinlock_release(&g_bootstrap_catalog_lock);
        spinlock_irq_restore(flags);
        object_release(object);
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    g_bootstrap_catalog = object;
    g_bootstrap_catalog_rights = rights;
    g_bootstrap_catalog_owner = thread->id;
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    return NEVA_STATUS_OK;
}

__attribute__((used)) NevaObject* service_bootstrap_catalog_lookup(uint32_t* rights) {
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    NevaObject* object = g_bootstrap_catalog
        ? object_acquire(g_bootstrap_catalog) : NULL;
    if (object && rights) *rights = g_bootstrap_catalog_rights;
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    return object;
}

void service_bootstrap_catalog_release_owner(uint32_t process_id) {
    if (process_id == 0) return;
    NevaObject* object = NULL;
    uint64_t flags = spinlock_acquire_irqsave(&g_bootstrap_catalog_lock);
    if (g_bootstrap_catalog_owner == process_id) {
        object = g_bootstrap_catalog;
        g_bootstrap_catalog = NULL;
        g_bootstrap_catalog_rights = 0;
        g_bootstrap_catalog_owner = 0;
    }
    spinlock_release(&g_bootstrap_catalog_lock);
    spinlock_irq_restore(flags);
    if (object) object_release(object);
}
