#include "vm_internal.h"

#include "spinlock.h"

static struct {
    _Alignas(64) SpinLock lock;
    VmAreaBacking* head;
} g_vm_backing_deferred_state;
static VmAreaRmapHook g_vm_rmap_link;
static VmAreaRmapHook g_vm_rmap_unlink;

void vm_area_register_rmap_hooks(VmAreaRmapHook link, VmAreaRmapHook unlink) {
    __atomic_store_n(&g_vm_rmap_link, link, __ATOMIC_RELEASE);
    __atomic_store_n(&g_vm_rmap_unlink, unlink, __ATOMIC_RELEASE);
}

void vm_area_rmap_link(const VmAreaMap* map, VmArea* area) {
    if (!area || area->kind != VM_AREA_VM_OBJECT || !area->object
        || area->rmap_linked) {
        return;
    }
    VmAreaRmapHook hook = __atomic_load_n(&g_vm_rmap_link, __ATOMIC_ACQUIRE);
    if (hook) {
        hook(area->object, area, map ? map->owner_state : NULL);
    }
}

void vm_area_rmap_unlink(VmArea* area) {
    if (!area || !area->rmap_linked) return;
    VmAreaRmapHook hook = __atomic_load_n(&g_vm_rmap_unlink, __ATOMIC_ACQUIRE);
    if (hook && area->object) {
        hook(area->object, area, area->rmap_owner);
    } else {
        area->rmap_owner = NULL;
        area->rmap_prev = NULL;
        area->rmap_next = NULL;
        area->rmap_linked = 0;
    }
}

void vm_backing_pool_init(void) {
    spinlock_init(&g_vm_backing_deferred_state.lock);
    g_vm_backing_deferred_state.head = NULL;
}

VmAreaBacking* vm_area_backing(const VmArea* area) {
    return area && area->kind == VM_AREA_VM_OBJECT
        ? (VmAreaBacking*)area->accounting : NULL;
}

void vm_area_release_backing(const VmArea* area) {
    vm_area_backing_release(vm_area_backing(area));
}

void vm_area_backing_init(VmAreaBacking* backing, void* object,
                          VmAreaBackingDestroy destroy) {
    if (!backing) return;
    backing->object = object;
    backing->destroy = destroy;
    spinlock_init(&backing->lock);
    backing->references = 0;
    backing->terminal = 0;
    backing->deferred_next = NULL;
}

NevaStatus vm_area_backing_acquire(VmAreaBacking* backing) {
    if (!backing || !backing->object || !backing->destroy) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint64_t irq_state = spinlock_acquire_irqsave(&backing->lock);
    NevaStatus status = NEVA_STATUS_OK;
    if (backing->terminal) {
        status = NEVA_STATUS_STALE;
    } else if (backing->references == UINT64_MAX) {
        status = NEVA_STATUS_LIMIT_REACHED;
    } else {
        backing->references++;
    }
    spinlock_release(&backing->lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void vm_area_backing_release(VmAreaBacking* backing) {
    if (!backing) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&backing->lock);
    int defer = 0;
    if (backing->references > 0) {
        backing->references--;
        if (backing->references == 0 && !backing->terminal) {
            backing->terminal = 1;
            defer = 1;
        }
    }
    spinlock_release(&backing->lock);
    spinlock_irq_restore(irq_state);
    if (!defer) return;

    irq_state = spinlock_acquire_irqsave(&g_vm_backing_deferred_state.lock);
    backing->deferred_next = g_vm_backing_deferred_state.head;
    g_vm_backing_deferred_state.head = backing;
    spinlock_release(&g_vm_backing_deferred_state.lock);
    spinlock_irq_restore(irq_state);
}

void vm_area_backing_discard(VmAreaBacking* backing) {
    if (!backing) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&backing->lock);
    int destroy = backing->references == 0 && !backing->terminal;
    if (destroy) backing->terminal = 1;
    spinlock_release(&backing->lock);
    spinlock_irq_restore(irq_state);
    if (destroy && backing->destroy) backing->destroy(backing);
}

void vm_area_backing_reap_deferred(void) {
    for (;;) {
        uint64_t irq_state = spinlock_acquire_irqsave(
            &g_vm_backing_deferred_state.lock);
        VmAreaBacking* backing = g_vm_backing_deferred_state.head;
        if (backing) {
            g_vm_backing_deferred_state.head = backing->deferred_next;
            backing->deferred_next = NULL;
        }
        spinlock_release(&g_vm_backing_deferred_state.lock);
        spinlock_irq_restore(irq_state);
        if (!backing) return;
        if (backing->destroy) backing->destroy(backing);
    }
}

uint64_t vm_area_backing_reference_count(VmAreaBacking* backing) {
    if (!backing) return 0;
    uint64_t irq_state = spinlock_acquire_irqsave(&backing->lock);
    uint64_t references = backing->references;
    spinlock_release(&backing->lock);
    spinlock_irq_restore(irq_state);
    return references;
}
