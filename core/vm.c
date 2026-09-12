#include "vm.h"

#include "spinlock.h"
#include "vm_failure.h"

static VmArea g_vm_area_nodes[VM_GLOBAL_AREA_NODES];
static VmArea* g_vm_area_free;
static size_t g_vm_area_free_count;
static SpinLock g_vm_area_pool_lock;
static VmRetainedPage g_vm_retained_nodes[VM_LIMIT_RESIDENT_PAGES * 2U];
static VmRetainedPage* g_vm_retained_free;
static size_t g_vm_retained_free_count;
static SpinLock g_vm_retained_pool_lock;
static VmAreaBacking* g_vm_backing_deferred;
static SpinLock g_vm_backing_deferred_lock;

static int vm_prot_valid(VmProt prot) {
    uint32_t value = (uint32_t)prot;
    if ((value & ~VM_PROT_MASK) != 0) return 0;
    if ((value & VM_PROT_WRITE) != 0 && (value & VM_PROT_READ) == 0) return 0;
    if ((value & VM_PROT_EXEC) != 0 && (value & VM_PROT_READ) == 0) return 0;
    return (value & (VM_PROT_WRITE | VM_PROT_EXEC))
        != (VM_PROT_WRITE | VM_PROT_EXEC);
}

static int vm_map_flags_valid(uint32_t flags) {
    if ((flags & ~VM_MAP_FLAGS_MASK) != 0) return 0;
    uint32_t sharing = flags & (VM_MAP_PRIVATE | VM_MAP_SHARED);
    uint32_t inheritance = flags & (VM_MAP_INHERIT | VM_MAP_DONTFORK);
    return (sharing == VM_MAP_PRIVATE || sharing == VM_MAP_SHARED)
        && (inheritance == VM_MAP_INHERIT || inheritance == VM_MAP_DONTFORK);
}

static int vm_kind_valid(VmAreaKind kind) {
    return kind >= VM_AREA_ANONYMOUS && kind <= VM_AREA_VM_OBJECT;
}

static VmAreaBacking* vm_area_backing(const VmArea* area) {
    return area && area->kind == VM_AREA_VM_OBJECT
        ? (VmAreaBacking*)area->accounting : NULL;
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

    irq_state = spinlock_acquire_irqsave(&g_vm_backing_deferred_lock);
    backing->deferred_next = g_vm_backing_deferred;
    g_vm_backing_deferred = backing;
    spinlock_release(&g_vm_backing_deferred_lock);
    spinlock_irq_restore(irq_state);
}

static void vm_area_release_backing(const VmArea* area) {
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
            &g_vm_backing_deferred_lock);
        VmAreaBacking* backing = g_vm_backing_deferred;
        if (backing) {
            g_vm_backing_deferred = backing->deferred_next;
            backing->deferred_next = NULL;
        }
        spinlock_release(&g_vm_backing_deferred_lock);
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

static void vm_area_copy_spec(VmArea* area, const VmAreaSpec* spec) {
    area->start = spec->start;
    area->end = spec->end;
    area->backing_offset = spec->backing_offset;
    area->prot = spec->prot;
    area->max_prot = spec->max_prot;
    area->map_flags = spec->map_flags;
    area->attributes = spec->attributes;
    area->kind = spec->kind;
    area->object = spec->object;
    area->accounting = spec->accounting;
    area->owner_id = spec->owner_id;
}

static void vm_area_copy(VmArea* destination, const VmArea* source) {
    destination->start = source->start;
    destination->end = source->end;
    destination->backing_offset = source->backing_offset;
    destination->prot = source->prot;
    destination->max_prot = source->max_prot;
    destination->map_flags = source->map_flags;
    destination->attributes = source->attributes;
    destination->kind = source->kind;
    destination->object = source->object;
    destination->accounting = source->accounting;
    destination->owner_id = source->owner_id;
}

static VmAreaSpec vm_area_spec_from_area(const VmArea* area) {
    return (VmAreaSpec) {
        .start = area->start,
        .end = area->end,
        .backing_offset = area->backing_offset,
        .prot = area->prot,
        .max_prot = area->max_prot,
        .map_flags = area->map_flags,
        .attributes = area->attributes,
        .kind = area->kind,
        .object = area->object,
        .accounting = area->accounting,
        .owner_id = area->owner_id,
    };
}

static VmArea* vm_area_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    VmArea* node = g_vm_area_free;
    if (node) {
        g_vm_area_free = node->next;
        g_vm_area_free_count--;
        node->next = NULL;
    }
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
    return node;
}

static void vm_area_node_release(VmArea* node) {
    if (!node) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    node->next = g_vm_area_free;
    g_vm_area_free = node;
    g_vm_area_free_count++;
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
}

static VmRetainedPage* vm_retained_node_acquire(void) {
    if (vm_failure_test_should_fail(VM_FAILURE_METADATA)) return NULL;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    VmRetainedPage* node = g_vm_retained_free;
    if (node) {
        g_vm_retained_free = node->next;
        g_vm_retained_free_count--;
        node->next = NULL;
    }
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
    return node;
}

static void vm_retained_node_release(VmRetainedPage* node) {
    if (!node) return;
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    node->next = g_vm_retained_free;
    g_vm_retained_free = node;
    g_vm_retained_free_count++;
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
}

void vm_area_pool_init(void) {
    spinlock_init(&g_vm_area_pool_lock);
    g_vm_area_free = NULL;
    g_vm_area_free_count = 0;
    for (size_t i = 0; i < VM_GLOBAL_AREA_NODES; i++) {
        g_vm_area_nodes[i].next = g_vm_area_free;
        g_vm_area_free = &g_vm_area_nodes[i];
        g_vm_area_free_count++;
    }
    spinlock_init(&g_vm_retained_pool_lock);
    spinlock_init(&g_vm_backing_deferred_lock);
    g_vm_backing_deferred = NULL;
    g_vm_retained_free = NULL;
    g_vm_retained_free_count = 0;
    for (size_t i = 0; i < VM_LIMIT_RESIDENT_PAGES * 2U; i++) {
        g_vm_retained_nodes[i].next = g_vm_retained_free;
        g_vm_retained_free = &g_vm_retained_nodes[i];
        g_vm_retained_free_count++;
    }
}

size_t vm_area_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_area_pool_lock);
    size_t count = g_vm_area_free_count;
    spinlock_release(&g_vm_area_pool_lock);
    spinlock_irq_restore(irq_state);
    return count;
}

size_t vm_retained_pool_available(void) {
    uint64_t irq_state = spinlock_acquire_irqsave(&g_vm_retained_pool_lock);
    size_t count = g_vm_retained_free_count;
    spinlock_release(&g_vm_retained_pool_lock);
    spinlock_irq_restore(irq_state);
    return count;
}

void vm_area_map_init(VmAreaMap* map) {
    if (!map) return;
    map->head = NULL;
    map->area_count = 0;
    map->quota = NULL;
}

void vm_area_map_destroy(VmAreaMap* map) {
    if (!map) return;
    VmArea* area = map->head;
    while (area) {
        VmArea* next = area->next;
        if (map->quota) {
            vm_quota_area_release(map->quota, area, area->start, area->end);
        }
        vm_area_release_backing(area);
        vm_area_node_release(area);
        area = next;
    }
    map->head = NULL;
    map->area_count = 0;
}

void vm_address_state_init(VmAddressState* state) {
    if (!state) return;
    vm_area_map_init(&state->areas);
    state->quota = (VmQuota){ 0 };
    state->areas.quota = &state->quota;
    state->retained_pages = NULL;
    spinlock_init(&state->lock);
    spinlock_init(&state->lifetime_lock);
    state->lifetime_state = 1U;
}

NevaStatus vm_address_pin(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    uint32_t refs = state->lifetime_state & VM_ADDRESS_REF_MASK;
    NevaStatus status = NEVA_STATUS_OK;
    if ((state->lifetime_state & VM_ADDRESS_DESTROYING) != 0 || refs == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else if (refs == VM_ADDRESS_REF_MASK) {
        status = NEVA_STATUS_OVERFLOW;
    } else {
        state->lifetime_state++;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

void vm_address_unpin(VmAddressState* state) {
    if (!state) return;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    if ((state->lifetime_state & VM_ADDRESS_REF_MASK) > 1) {
        state->lifetime_state--;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
}

NevaStatus vm_address_begin_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    uint32_t refs = state->lifetime_state & VM_ADDRESS_REF_MASK;
    NevaStatus status;
    if (refs == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else {
        state->lifetime_state |= VM_ADDRESS_DESTROYING;
        status = refs == 1 ? NEVA_STATUS_OK : NEVA_STATUS_BUSY;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    return status;
}

NevaStatus vm_address_finish_destroy(VmAddressState* state) {
    if (!state) return NEVA_STATUS_INVALID_ARGUMENT;

    uint64_t irq_state = spinlock_acquire_irqsave(&state->lifetime_lock);
    NevaStatus status = NEVA_STATUS_OK;
    if ((state->lifetime_state & VM_ADDRESS_REF_MASK) == 0) {
        status = NEVA_STATUS_NOT_FOUND;
    } else if (state->lifetime_state != (VM_ADDRESS_DESTROYING | 1U)) {
        status = NEVA_STATUS_BUSY;
    } else {
        state->lifetime_state = 0;
    }
    spinlock_release(&state->lifetime_lock);
    spinlock_irq_restore(irq_state);
    if (status != NEVA_STATUS_OK) return status;
    vm_area_map_destroy(&state->areas);
    vm_area_backing_reap_deferred();
    return NEVA_STATUS_OK;
}

uint64_t vm_address_lock(VmAddressState* state) {
    return spinlock_acquire_irqsave(&state->lock);
}

void vm_address_unlock(VmAddressState* state, uint64_t irq_state) {
    spinlock_release(&state->lock);
    spinlock_irq_restore(irq_state);
}

NevaStatus vm_range_from_length(uintptr_t start, size_t length,
                                uintptr_t* rounded_end) {
    if (!rounded_end || length == 0) return NEVA_STATUS_INVALID_ARGUMENT;
    if (length > UINTPTR_MAX - (USER_PAGE_SIZE - 1)) return NEVA_STATUS_OVERFLOW;
    uintptr_t rounded_length = ((uintptr_t)length + USER_PAGE_SIZE - 1)
        & ~((uintptr_t)USER_PAGE_SIZE - 1);
    if (start > UINTPTR_MAX - rounded_length) return NEVA_STATUS_OVERFLOW;
    *rounded_end = start + rounded_length;
    return NEVA_STATUS_OK;
}

NevaStatus vm_brk_adjust(uintptr_t current, uintptr_t floor, uintptr_t limit,
                         int64_t increment, uintptr_t* adjusted) {
    if (!adjusted || floor > current || current > limit) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (increment >= 0) {
        uintptr_t amount = (uintptr_t)increment;
        if (amount > limit - current) return NEVA_STATUS_NO_MEMORY;
        *adjusted = current + amount;
        return NEVA_STATUS_OK;
    }

    // Avoid negating INT64_MIN in signed arithmetic.
    uint64_t amount = (uint64_t)(-(increment + 1)) + 1U;
    if (amount > current - floor) return NEVA_STATUS_INVALID_ARGUMENT;
    *adjusted = current - (uintptr_t)amount;
    return NEVA_STATUS_OK;
}

VmLayoutClass vm_layout_classify(uintptr_t start, uintptr_t end) {
    if (start >= end) return VM_LAYOUT_INVALID;
    if (end <= USER_CODE_BASE) return VM_LAYOUT_LOW_GUARD;
    if (start >= USER_CODE_BASE && end <= USER_SHM_BASE) return VM_LAYOUT_IMAGE_HEAP;
    if (start >= USER_SHM_BASE && end <= USER_SHM_TOP) return VM_LAYOUT_SHM_ARENA;
    if (start >= USER_IPCBUF_BASE && end <= USER_MMAP_BASE) return VM_LAYOUT_TRANSPORT;
    if (start >= USER_MMAP_BASE && end <= USER_MMAP_TOP) return VM_LAYOUT_MMAP_ARENA;
    if (start >= USER_MMAP_TOP && end <= USER_STACK_GUARD_BASE) {
        return VM_LAYOUT_STACK_GAP;
    }
    if (start >= USER_STACK_GUARD_BASE && end <= USER_STACK_BASE) {
        return VM_LAYOUT_STACK_GUARD;
    }
    if (start >= USER_STACK_BASE && end <= USER_STACK_TOP) return VM_LAYOUT_STACK;
    if (start >= USER_STACK_TOP) return VM_LAYOUT_EXCLUDED;
    return VM_LAYOUT_INVALID;
}

NevaStatus vm_mmap_validate(size_t length, VmProt prot, uint32_t map_flags,
                            uint32_t object_handle, uint64_t offset,
                            uintptr_t* rounded_length) {
    if (!rounded_length) return NEVA_STATUS_INVALID_ARGUMENT;

    uintptr_t rounded_end = 0;
    NevaStatus status = vm_range_from_length(0, length, &rounded_end);
    if (status != NEVA_STATUS_OK) return status;

    uint32_t prot_value = (uint32_t)prot;
    if ((prot_value & ~VM_PROT_MASK) != 0
        || ((prot_value & VM_PROT_WRITE) != 0
            && (prot_value & VM_PROT_READ) == 0)
        || ((prot_value & VM_PROT_EXEC) != 0
            && (prot_value & VM_PROT_READ) == 0)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if ((prot_value & (VM_PROT_WRITE | VM_PROT_EXEC))
        == (VM_PROT_WRITE | VM_PROT_EXEC)) {
        return NEVA_STATUS_ACCESS_DENIED;
    }

    if ((map_flags & ~VM_MAP_FLAGS_MASK) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t sharing = map_flags & (VM_MAP_PRIVATE | VM_MAP_SHARED);
    uint32_t inheritance = map_flags & (VM_MAP_INHERIT | VM_MAP_DONTFORK);
    if ((sharing != VM_MAP_PRIVATE && sharing != VM_MAP_SHARED)
        || (inheritance != VM_MAP_INHERIT
            && inheritance != VM_MAP_DONTFORK)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    if ((map_flags & VM_MAP_ANONYMOUS) != 0) {
        if (object_handle != NEVA_INVALID_HANDLE || offset != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if ((prot_value & VM_PROT_EXEC) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (sharing == VM_MAP_SHARED) return NEVA_STATUS_NOT_SUPPORTED;
    } else {
        if (object_handle == NEVA_INVALID_HANDLE
            || (offset & (USER_PAGE_SIZE - 1)) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        if (rounded_end > UINT64_MAX - offset) return NEVA_STATUS_OVERFLOW;
    }

    *rounded_length = rounded_end;
    return NEVA_STATUS_OK;
}

static int vm_range_is_free(const VmAreaMap* map, uintptr_t start,
                            uintptr_t end) {
    if (!map || start >= end) return 0;
    for (const VmArea* area = map->head; area && area->start < end;
         area = area->next) {
        if (area->end > start) return 0;
    }
    return 1;
}

NevaStatus vm_area_select_free_range(const VmAreaMap* map,
                                     uintptr_t arena_start,
                                     uintptr_t arena_end,
                                     uintptr_t rounded_length,
                                     VmSearchDirection direction,
                                     uintptr_t* selected_start) {
    if (!map || !selected_start || arena_start >= arena_end
        || (arena_start & (USER_PAGE_SIZE - 1)) != 0
        || (arena_end & (USER_PAGE_SIZE - 1)) != 0
        || rounded_length == 0
        || (rounded_length & (USER_PAGE_SIZE - 1)) != 0
        || (direction != VM_SEARCH_BOTTOM_UP
            && direction != VM_SEARCH_TOP_DOWN)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (rounded_length > arena_end - arena_start) {
        return NEVA_STATUS_NO_MEMORY;
    }

    uintptr_t cursor = arena_start;
    uintptr_t highest = 0;
    int found = 0;
    for (const VmArea* area = map->head; area && cursor < arena_end;
         area = area->next) {
        if (area->end <= cursor) continue;
        if (area->start >= arena_end) break;

        uintptr_t gap_end = area->start < arena_end
            ? area->start : arena_end;
        if (gap_end > cursor && rounded_length <= gap_end - cursor) {
            if (direction == VM_SEARCH_BOTTOM_UP) {
                *selected_start = cursor;
                return NEVA_STATUS_OK;
            }
            highest = gap_end - rounded_length;
            found = 1;
        }
        if (area->end > cursor) cursor = area->end;
    }

    if (cursor < arena_end && rounded_length <= arena_end - cursor) {
        if (direction == VM_SEARCH_BOTTOM_UP) {
            *selected_start = cursor;
            return NEVA_STATUS_OK;
        }
        highest = arena_end - rounded_length;
        found = 1;
    }
    if (!found) return NEVA_STATUS_NO_MEMORY;
    *selected_start = highest;
    return NEVA_STATUS_OK;
}

NevaStatus vm_mmap_select_range(const VmAreaMap* map, uintptr_t hint,
                                uintptr_t rounded_length, uint32_t map_flags,
                                uintptr_t* selected_start) {
    if (!map || !selected_start || rounded_length == 0
        || (rounded_length & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    if (rounded_length > USER_MMAP_TOP - USER_MMAP_BASE) {
        return NEVA_STATUS_NO_MEMORY;
    }

    int fixed = (map_flags & VM_MAP_FIXED_NOREPLACE) != 0;
    if (fixed) {
        if (hint == 0 || (hint & (USER_PAGE_SIZE - 1)) != 0) {
            return NEVA_STATUS_INVALID_ARGUMENT;
        }
        uintptr_t end = 0;
        if (hint > UINTPTR_MAX - rounded_length) return NEVA_STATUS_OVERFLOW;
        end = hint + rounded_length;
        if (vm_layout_classify(hint, end) != VM_LAYOUT_MMAP_ARENA) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (!vm_range_is_free(map, hint, end)) {
            return NEVA_STATUS_ALREADY_EXISTS;
        }
        *selected_start = hint;
        return NEVA_STATUS_OK;
    }

    if (hint != 0) {
        uintptr_t aligned_hint = hint & ~((uintptr_t)USER_PAGE_SIZE - 1);
        if (aligned_hint <= UINTPTR_MAX - rounded_length) {
            uintptr_t end = aligned_hint + rounded_length;
            if (vm_layout_classify(aligned_hint, end) == VM_LAYOUT_MMAP_ARENA
                && vm_range_is_free(map, aligned_hint, end)) {
                *selected_start = aligned_hint;
                return NEVA_STATUS_OK;
            }
        }
    }

    return vm_area_select_free_range(map, USER_MMAP_BASE, USER_MMAP_TOP,
                                     rounded_length, VM_SEARCH_TOP_DOWN,
                                     selected_start);
}

NevaStatus vm_mmap_arena_range(uintptr_t address, size_t length,
                               uintptr_t* rounded_end) {
    if ((address & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    NevaStatus status = vm_range_from_length(address, length, rounded_end);
    if (status != NEVA_STATUS_OK) return status;
    return vm_layout_classify(address, *rounded_end) == VM_LAYOUT_MMAP_ARENA
        ? NEVA_STATUS_OK : NEVA_STATUS_ACCESS_DENIED;
}

static int vm_area_spec_valid(const VmAreaSpec* spec) {
    if (!spec || spec->start >= spec->end) return 0;
    if ((spec->start & (USER_PAGE_SIZE - 1)) != 0
        || (spec->end & (USER_PAGE_SIZE - 1)) != 0) {
        return 0;
    }
    if (spec->end > USER_STACK_TOP) return 0;
    if (!vm_prot_valid(spec->prot) || !vm_prot_valid(spec->max_prot)) return 0;
    if (((uint32_t)spec->prot & ~(uint32_t)spec->max_prot) != 0) return 0;
    if (!vm_map_flags_valid(spec->map_flags) || !vm_kind_valid(spec->kind)) return 0;
    if (spec->object
        && (((spec->backing_offset & (USER_PAGE_SIZE - 1)) != 0)
            || spec->end - spec->start > UINT64_MAX - spec->backing_offset)) {
        return 0;
    }
    if ((spec->prot & VM_PROT_EXEC) != 0
        && (spec->kind == VM_AREA_ANONYMOUS || spec->kind == VM_AREA_SHM
            || spec->kind == VM_AREA_IPC_WINDOW || spec->kind == VM_AREA_DEVICE)) {
        return 0;
    }
    if ((spec->attributes & ~(VM_AREA_GROW_DOWN | VM_AREA_LOCKED | VM_AREA_RESERVED)) != 0) {
        return 0;
    }

    VmLayoutClass layout = vm_layout_classify(spec->start, spec->end);
    if ((spec->attributes & VM_AREA_GROW_DOWN) != 0
        && spec->kind != VM_AREA_STACK) {
        return 0;
    }
    switch (spec->kind) {
        case VM_AREA_IMAGE:
            return layout == VM_LAYOUT_IMAGE_HEAP
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_HEAP:
            return layout == VM_LAYOUT_IMAGE_HEAP
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_STACK:
            return layout == VM_LAYOUT_STACK
                && (spec->attributes & (VM_AREA_GROW_DOWN | VM_AREA_RESERVED))
                    == (VM_AREA_GROW_DOWN | VM_AREA_RESERVED);
        case VM_AREA_GUARD:
            return (layout == VM_LAYOUT_IMAGE_HEAP
                    || layout == VM_LAYOUT_STACK_GUARD)
                && spec->prot == VM_PROT_NONE
                && spec->max_prot == VM_PROT_NONE
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_TRAMPOLINE:
            return layout == VM_LAYOUT_TRANSPORT
                && spec->prot == (VM_PROT_READ | VM_PROT_EXEC)
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_IPC_WINDOW:
            return layout == VM_LAYOUT_TRANSPORT
                && (spec->map_flags & VM_MAP_DONTFORK) != 0
                && (spec->attributes & (VM_AREA_LOCKED | VM_AREA_RESERVED))
                    == (VM_AREA_LOCKED | VM_AREA_RESERVED);
        case VM_AREA_SHM:
        case VM_AREA_DEVICE:
            return layout == VM_LAYOUT_SHM_ARENA && spec->object
                && (spec->map_flags & VM_MAP_DONTFORK) != 0
                && (spec->attributes & VM_AREA_RESERVED) != 0;
        case VM_AREA_ANONYMOUS:
            return layout == VM_LAYOUT_MMAP_ARENA
                || (layout == VM_LAYOUT_TRANSPORT
                    && (spec->attributes & VM_AREA_RESERVED) != 0);
        case VM_AREA_PAGER:
            return layout == VM_LAYOUT_MMAP_ARENA && spec->object;
        case VM_AREA_VM_OBJECT:
            return (layout == VM_LAYOUT_MMAP_ARENA
                    || (layout == VM_LAYOUT_IMAGE_HEAP
                        && (spec->attributes & VM_AREA_RESERVED) != 0))
                && spec->object && spec->accounting
                && (spec->map_flags & VM_MAP_ANONYMOUS) == 0;
    }
    return 1;
}

static int vm_area_semantics_match(const VmArea* area, const VmAreaSpec* spec) {
    return area->prot == spec->prot
        && area->max_prot == spec->max_prot
        && area->map_flags == spec->map_flags
        && area->attributes == spec->attributes
        && area->kind == spec->kind
        && area->object == spec->object
        && area->accounting == spec->accounting
        && area->owner_id == spec->owner_id;
}

static int vm_area_offset_contiguous(uint64_t offset, uintptr_t length,
                                     uint64_t next_offset, const void* object) {
    if (!object) return 1;
    return length <= UINT64_MAX - offset && offset + length == next_offset;
}

static int vm_area_merges_before(const VmArea* area, const VmAreaSpec* spec) {
    return area && area->end == spec->start
        && vm_area_semantics_match(area, spec)
        && vm_area_offset_contiguous(area->backing_offset,
                                     area->end - area->start,
                                     spec->backing_offset, area->object);
}

static int vm_area_merges_after(const VmAreaSpec* spec, const VmArea* area) {
    return area && spec->end == area->start
        && vm_area_semantics_match(area, spec)
        && vm_area_offset_contiguous(spec->backing_offset,
                                     spec->end - spec->start,
                                     area->backing_offset, area->object);
}

NevaStatus vm_area_insert(VmAreaMap* map, const VmAreaSpec* spec) {
    if (!map || !vm_area_spec_valid(spec)) return NEVA_STATUS_INVALID_ARGUMENT;

    VmArea* previous = NULL;
    VmArea* next = map->head;
    while (next && next->start < spec->start) {
        previous = next;
        next = next->next;
    }
    if ((previous && previous->end > spec->start)
        || (next && next->start < spec->end)) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }

    int merge_previous = vm_area_merges_before(previous, spec);
    int merge_next = vm_area_merges_after(spec, next);
    VmArea* inserted = NULL;
    if (!merge_previous && !merge_next) {
        if (map->area_count >= VM_MAX_AREAS_PER_PROCESS) {
            return NEVA_STATUS_NO_MEMORY;
        }
        inserted = vm_area_node_acquire();
        if (!inserted) return NEVA_STATUS_NO_MEMORY;
    }
    if (map->quota) {
        NevaStatus quota_status = vm_quota_area_charge(map->quota, spec);
        if (quota_status != NEVA_STATUS_OK) {
            vm_area_node_release(inserted);
            return quota_status;
        }
    }
    if (inserted && spec->kind == VM_AREA_VM_OBJECT) {
        NevaStatus backing_status = vm_area_backing_acquire(
            (VmAreaBacking*)spec->accounting);
        if (backing_status != NEVA_STATUS_OK) {
            if (map->quota) {
                VmArea charged = { 0 };
                vm_area_copy_spec(&charged, spec);
                vm_quota_area_release(map->quota, &charged,
                                      charged.start, charged.end);
            }
            vm_area_node_release(inserted);
            return backing_status;
        }
    }
    if (merge_previous) {
        previous->end = spec->end;
        if (merge_next) {
            previous->end = next->end;
            previous->next = next->next;
            map->area_count--;
            vm_area_release_backing(next);
            vm_area_node_release(next);
        }
        return NEVA_STATUS_OK;
    }
    if (merge_next) {
        next->start = spec->start;
        next->backing_offset = spec->backing_offset;
        return NEVA_STATUS_OK;
    }

    vm_area_copy_spec(inserted, spec);
    inserted->next = next;
    if (previous) previous->next = inserted;
    else map->head = inserted;
    map->area_count++;
    return NEVA_STATUS_OK;
}

static NevaStatus vm_area_remove_prepare_internal(
    VmAreaMap* map, uintptr_t start, uintptr_t end, int allow_reserved,
    VmAreaRemoval* removal) {
    if (!map || !removal || removal->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    int split_required = 0;
    for (VmArea* area = map->head; area && area->start < end; area = area->next) {
        if (area->end <= start) continue;
        if (!allow_reserved && (area->attributes & VM_AREA_RESERVED) != 0) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (start > area->start && end < area->end) split_required = 1;
    }

    VmArea* split_node = NULL;
    if (split_required) {
        if (map->area_count >= VM_MAX_AREAS_PER_PROCESS) return NEVA_STATUS_NO_MEMORY;
        split_node = vm_area_node_acquire();
        if (!split_node) return NEVA_STATUS_NO_MEMORY;
        for (VmArea* area = map->head; area && area->start < end;
             area = area->next) {
            if (start <= area->start || end >= area->end) continue;
            vm_area_copy(split_node, area);
            VmAreaBacking* backing = vm_area_backing(area);
            if (backing
                && vm_area_backing_acquire(backing) != NEVA_STATUS_OK) {
                vm_area_node_release(split_node);
                return NEVA_STATUS_LIMIT_REACHED;
            }
            break;
        }
    }

    removal->map = map;
    removal->start = start;
    removal->end = end;
    removal->split_node = split_node;
    return NEVA_STATUS_OK;
}

NevaStatus vm_area_remove_prepare(VmAreaMap* map, uintptr_t start,
                                  uintptr_t end, VmAreaRemoval* removal) {
    return vm_area_remove_prepare_internal(map, start, end, 0, removal);
}

NevaStatus vm_area_remove_owned_prepare(VmAreaMap* map, uintptr_t start,
                                        uintptr_t end, VmAreaKind kind,
                                        uint64_t owner_id,
                                        VmAreaRemoval* removal) {
    if (!map || !removal || removal->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uintptr_t covered_end = start;
    for (const VmArea* area = map->head; area && covered_end < end;
         area = area->next) {
        if (area->end <= covered_end) continue;
        if (area->start > covered_end) return NEVA_STATUS_NOT_FOUND;
        if (area->kind != kind || area->owner_id != owner_id) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        covered_end = area->end < end ? area->end : end;
    }
    if (covered_end != end) return NEVA_STATUS_NOT_FOUND;
    return vm_area_remove_prepare_internal(map, start, end, 1, removal);
}

void vm_area_remove_commit(VmAreaRemoval* removal) {
    if (!removal || !removal->map) return;

    VmAreaMap* map = removal->map;
    uintptr_t start = removal->start;
    uintptr_t end = removal->end;
    VmArea* split_node = removal->split_node;

    VmArea* previous = NULL;
    VmArea* area = map->head;
    while (area && area->start < end) {
        if (area->end <= start) {
            previous = area;
            area = area->next;
            continue;
        }

        uintptr_t release_start = area->start > start ? area->start : start;
        uintptr_t release_end = area->end < end ? area->end : end;
        if (map->quota) {
            vm_quota_area_release(map->quota, area,
                                  release_start, release_end);
        }

        if (start <= area->start && end >= area->end) {
            VmArea* removed = area;
            area = area->next;
            if (previous) previous->next = area;
            else map->head = area;
            map->area_count--;
            vm_area_release_backing(removed);
            vm_area_node_release(removed);
            continue;
        }
        if (start <= area->start) {
            uintptr_t removed = end - area->start;
            area->start = end;
            area->backing_offset += removed;
            break;
        }
        if (end >= area->end) {
            area->end = start;
            previous = area;
            area = area->next;
            continue;
        }

        split_node->start = end;
        split_node->backing_offset += end - area->start;
        split_node->next = area->next;
        area->end = start;
        area->next = split_node;
        map->area_count++;
        split_node = NULL;
        break;
    }

    vm_area_release_backing(split_node);
    vm_area_node_release(split_node);
    removal->map = NULL;
    removal->split_node = NULL;
}

void vm_area_remove_cancel(VmAreaRemoval* removal) {
    if (!removal || !removal->map) return;
    vm_area_release_backing(removal->split_node);
    vm_area_node_release(removal->split_node);
    removal->map = NULL;
    removal->split_node = NULL;
}

NevaStatus vm_area_remove(VmAreaMap* map, uintptr_t start, uintptr_t end) {
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_prepare(map, start, end, &removal);
    if (status == NEVA_STATUS_OK) vm_area_remove_commit(&removal);
    return status;
}

NevaStatus vm_area_remove_owned(VmAreaMap* map, uintptr_t start, uintptr_t end,
                                VmAreaKind kind, uint64_t owner_id) {
    VmAreaRemoval removal = { 0 };
    NevaStatus status = vm_area_remove_owned_prepare(
        map, start, end, kind, owner_id, &removal);
    if (status == NEVA_STATUS_OK) vm_area_remove_commit(&removal);
    return status;
}

static VmArea* vm_area_split_at(VmAreaMap* map, VmArea* area,
                                uintptr_t address, VmArea* right) {
    vm_area_copy(right, area);
    right->start = address;
    right->backing_offset += address - area->start;
    right->next = area->next;
    area->end = address;
    area->next = right;
    map->area_count++;
    return right;
}

NevaStatus vm_area_protect_prepare(VmAreaMap* map, uintptr_t start,
                                   uintptr_t end, VmProt prot,
                                   VmAreaProtection* protection) {
    if (!map || !protection || protection->map || start >= end
        || (start & (USER_PAGE_SIZE - 1)) != 0
        || (end & (USER_PAGE_SIZE - 1)) != 0
        || !vm_prot_valid(prot)) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    uintptr_t covered_end = start;
    size_t splits = 0;
    for (const VmArea* area = map->head; area && covered_end < end;
         area = area->next) {
        if (area->end <= covered_end) continue;
        if (area->start > covered_end) return NEVA_STATUS_NOT_FOUND;
        if ((area->attributes & VM_AREA_RESERVED) != 0
            || area->kind != VM_AREA_ANONYMOUS) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (((uint32_t)prot & ~(uint32_t)area->max_prot) != 0
            || ((prot & VM_PROT_EXEC) != 0
                && area->kind == VM_AREA_ANONYMOUS)) {
            return NEVA_STATUS_ACCESS_DENIED;
        }
        if (covered_end == start && start > area->start) splits++;
        if (end < area->end) splits++;
        covered_end = area->end < end ? area->end : end;
    }
    if (covered_end != end) return NEVA_STATUS_NOT_FOUND;
    if (splits > VM_MAX_AREAS_PER_PROCESS - map->area_count) {
        return NEVA_STATUS_NO_MEMORY;
    }

    VmArea* nodes = NULL;
    for (size_t i = 0; i < splits; i++) {
        VmArea* node = vm_area_node_acquire();
        if (!node) {
            while (nodes) {
                VmArea* next = nodes->next;
                vm_area_node_release(nodes);
                nodes = next;
            }
            return NEVA_STATUS_NO_MEMORY;
        }
        node->next = nodes;
        nodes = node;
    }

    protection->map = map;
    protection->start = start;
    protection->end = end;
    protection->prot = prot;
    protection->split_nodes = nodes;
    return NEVA_STATUS_OK;
}

void vm_area_protect_commit(VmAreaProtection* protection) {
    if (!protection || !protection->map) return;
    VmAreaMap* map = protection->map;
    VmArea* area = map->head;
    while (area && area->end <= protection->start) area = area->next;

    if (area && protection->start > area->start) {
        VmArea* node = protection->split_nodes;
        protection->split_nodes = node->next;
        area = vm_area_split_at(map, area, protection->start, node);
    }
    while (area && area->start < protection->end) {
        if (protection->end < area->end) {
            VmArea* node = protection->split_nodes;
            protection->split_nodes = node->next;
            (void)vm_area_split_at(map, area, protection->end, node);
        }
        area->prot = protection->prot;
        area = area->next;
    }

    // Coalesce only semantically identical neighbors. Distinct mmap calls keep
    // their owner identity and therefore remain separate.
    area = map->head;
    while (area && area->next) {
        VmAreaSpec next = vm_area_spec_from_area(area->next);
        if (vm_area_merges_before(area, &next)) {
            VmArea* merged = area->next;
            area->end = merged->end;
            area->next = merged->next;
            map->area_count--;
            vm_area_release_backing(merged);
            vm_area_node_release(merged);
        } else {
            area = area->next;
        }
    }

    while (protection->split_nodes) {
        VmArea* next = protection->split_nodes->next;
        vm_area_node_release(protection->split_nodes);
        protection->split_nodes = next;
    }

    protection->map = NULL;
}

void vm_area_protect_cancel(VmAreaProtection* protection) {
    if (!protection || !protection->map) return;
    while (protection->split_nodes) {
        VmArea* next = protection->split_nodes->next;
        vm_area_node_release(protection->split_nodes);
        protection->split_nodes = next;
    }
    protection->map = NULL;
}

NevaStatus vm_retained_reserve(size_t count,
                               VmRetainedReservation* reservation) {
    if (!reservation || reservation->nodes || reservation->count != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < count; i++) {
        VmRetainedPage* node = vm_retained_node_acquire();
        if (!node) {
            vm_retained_cancel(reservation);
            return NEVA_STATUS_NO_MEMORY;
        }
        node->next = reservation->nodes;
        reservation->nodes = node;
        reservation->count++;
    }
    return NEVA_STATUS_OK;
}

void vm_retained_cancel(VmRetainedReservation* reservation) {
    if (!reservation) return;
    while (reservation->nodes) {
        VmRetainedPage* next = reservation->nodes->next;
        vm_retained_node_release(reservation->nodes);
        reservation->nodes = next;
    }
    reservation->count = 0;
}

NevaStatus vm_retained_publish(VmAddressState* state,
                               VmRetainedReservation* reservation,
                               uintptr_t virtual_address,
                               uintptr_t physical_address) {
    if (!state || !reservation || !reservation->nodes
        || physical_address == 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (*link && (*link)->virtual_address == virtual_address) {
        return NEVA_STATUS_ALREADY_EXISTS;
    }
    VmRetainedPage* node = reservation->nodes;
    reservation->nodes = node->next;
    reservation->count--;
    node->virtual_address = virtual_address;
    node->physical_address = physical_address;
    node->state = VM_PAGE_RETAINED;
    node->next = *link;
    *link = node;
    return NEVA_STATUS_OK;
}

uintptr_t vm_retained_find(const VmAddressState* state,
                           uintptr_t virtual_address) {
    if (!state) return 0;
    for (const VmRetainedPage* page = state->retained_pages;
         page && page->virtual_address <= virtual_address; page = page->next) {
        if (page->virtual_address == virtual_address) {
            return page->state == VM_PAGE_RETAINED
                ? page->physical_address : 0;
        }
    }
    return 0;
}

uintptr_t vm_retained_take(VmAddressState* state, uintptr_t virtual_address) {
    if (!state) return 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (!*link || (*link)->virtual_address != virtual_address
        || (*link)->state != VM_PAGE_RETAINED) {
        return 0;
    }
    VmRetainedPage* page = *link;
    uintptr_t physical = page->physical_address;
    *link = page->next;
    vm_retained_node_release(page);
    return physical;
}

NevaStatus vm_fault_page_claim(VmAddressState* state,
                               uintptr_t virtual_address,
                               uint64_t* claim_id) {
    if (!state || !claim_id
        || (virtual_address & (USER_PAGE_SIZE - 1)) != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (*link && (*link)->virtual_address == virtual_address) {
        return NEVA_STATUS_BUSY;
    }
    VmRetainedPage* page = vm_retained_node_acquire();
    if (!page) return NEVA_STATUS_NO_MEMORY;
    page->virtual_address = virtual_address;
    page->physical_address = 0;
    page->claim_id++;
    if (page->claim_id == 0) page->claim_id++;
    page->state = VM_PAGE_FAULTING;
    page->next = *link;
    *link = page;
    *claim_id = page->claim_id;
    return NEVA_STATUS_OK;
}

int vm_fault_page_release(VmAddressState* state, uintptr_t virtual_address,
                          uint64_t claim_id) {
    if (!state) return 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link && (*link)->virtual_address < virtual_address) {
        link = &(*link)->next;
    }
    if (!*link || (*link)->virtual_address != virtual_address
        || (*link)->state != VM_PAGE_FAULTING
        || (*link)->claim_id != claim_id) {
        return 0;
    }
    VmRetainedPage* page = *link;
    *link = page->next;
    vm_retained_node_release(page);
    return 1;
}

size_t vm_fault_page_cancel_range(VmAddressState* state, uintptr_t start,
                                  uintptr_t end) {
    if (!state || start >= end) return 0;
    size_t cancelled = 0;
    VmRetainedPage** link = &state->retained_pages;
    while (*link) {
        VmRetainedPage* page = *link;
        if (page->virtual_address >= end) break;
        if (page->virtual_address < start || page->state != VM_PAGE_FAULTING) {
            link = &page->next;
            continue;
        }
        *link = page->next;
        vm_retained_node_release(page);
        cancelled++;
    }
    return cancelled;
}

NevaStatus vm_area_clone_inheritable(VmAreaMap* destination,
                                     const VmAreaMap* source) {
    if (!destination || !source || destination->head || destination->area_count != 0) {
        return NEVA_STATUS_INVALID_ARGUMENT;
    }

    for (const VmArea* area = source->head; area; area = area->next) {
        if ((area->map_flags & VM_MAP_DONTFORK) != 0) continue;
        VmAreaSpec spec = vm_area_spec_from_area(area);
        NevaStatus status = vm_area_insert(destination, &spec);
        if (status != NEVA_STATUS_OK) {
            vm_area_map_destroy(destination);
            return status;
        }
    }
    return NEVA_STATUS_OK;
}

const VmArea* vm_area_find(const VmAreaMap* map, uintptr_t address) {
    if (!map) return NULL;
    for (const VmArea* area = map->head; area; area = area->next) {
        if (address < area->start) return NULL;
        if (address < area->end) return area;
    }
    return NULL;
}

int vm_address_executable(VmAddressState* state, uintptr_t address) {
    if (!state || address >= USER_STACK_TOP || vm_address_pin(state) != NEVA_STATUS_OK) return 0;
    uint64_t flags = vm_address_lock(state);
    const VmArea* area = vm_area_find(&state->areas, address);
    int executable = area && area->kind != VM_AREA_GUARD && (area->prot & VM_PROT_EXEC) != 0;
    vm_address_unlock(state, flags);
    vm_address_unpin(state);
    return executable;
}

int vm_area_check_invariants(const VmAreaMap* map) {
    if (!map || map->area_count > VM_MAX_AREAS_PER_PROCESS) return -1;
    uint32_t count = 0;
    uintptr_t previous_end = 0;
    for (const VmArea* area = map->head; area; area = area->next) {
        VmAreaSpec spec = vm_area_spec_from_area(area);
        if (!vm_area_spec_valid(&spec) || (count != 0 && area->start < previous_end)) {
            return -1;
        }
        previous_end = area->end;
        count++;
    }
    return count == map->area_count ? 0 : -1;
}
